/*
 * scan_log.c - inventory check-in / check-out in SQLite (see scan_log.h)
 */
#include "scan_log.h"

#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

static sqlite3 *s_db = NULL;
static sqlite3_stmt *s_find_open = NULL;   /* open visit for a code */
static sqlite3_stmt *s_check_in = NULL;
static sqlite3_stmt *s_check_out = NULL;
static sqlite3_stmt *s_scan = NULL;        /* raw scan log */

/* Last scan, for the repeat guard */
static char s_last_code[128];
static long long s_last_ms = 0;
static scan_action_t s_last_action = SCAN_ACTION_CHECK_IN;
static scan_result_t s_last_result;       /* times of the last counted scan, shown again on a repeat */

/* Used only when the database can't be opened: open visits kept in memory */
#define MEM_MAX 256
static struct { char code[64]; long long in_ms; } s_mem[MEM_MAX];
static int s_mem_n = 0;

/* Create the folder the database goes in (like mkdir -p) */
static void make_parent_dirs(const char *path) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return;
    *slash = '\0';
    for (char *p = dir + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(dir, 0755);
            *p = '/';
        }
    }
    mkdir(dir, 0755);
}

static bool exec_sql(const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(s_db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "[scan_log] %s: %s\n", sql, err ? err : "error");
        sqlite3_free(err);
        return false;
    }
    return true;
}

static bool prepare(sqlite3_stmt **st, const char *sql) {
    if (sqlite3_prepare_v2(s_db, sql, -1, st, NULL) != SQLITE_OK) {
        fprintf(stderr, "[scan_log] prepare failed: %s\n", sqlite3_errmsg(s_db));
        return false;
    }
    return true;
}

/* Does table.column exist? (to upgrade databases made by the older version) */
static bool has_column(const char *table, const char *column) {
    char sql[96];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s);", table);
    sqlite3_stmt *st = NULL;
    bool found = false;
    if (sqlite3_prepare_v2(s_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *name = sqlite3_column_text(st, 1);
            if (name && strcmp((const char *)name, column) == 0) found = true;
        }
    }
    sqlite3_finalize(st);
    return found;
}

static bool table_exists(const char *table) {
    sqlite3_stmt *st = NULL;
    bool found = false;
    if (sqlite3_prepare_v2(s_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
        found = (sqlite3_step(st) == SQLITE_ROW);
    }
    sqlite3_finalize(st);
    return found;
}

/* Earlier versions stored each time twice (text + ms) and the first version had
 * no scans.action. Rebuild such tables with only the ms columns, keeping every
 * row. Works on any SQLite version (no ALTER TABLE DROP COLUMN needed). */
static bool upgrade_old_tables(void) {
    bool ok = true;
    if (table_exists("scans") && has_column("scans", "scanned_at")) {
        const char *action = has_column("scans", "action") ? "action" : "NULL";
        char copy[256];
        snprintf(copy, sizeof(copy), "INSERT INTO scans_new (id, code, unix_ms, action)"
                                     " SELECT id, code, unix_ms, %s FROM scans;", action);
        ok = exec_sql("BEGIN;") &&
             exec_sql("CREATE TABLE scans_new (id INTEGER PRIMARY KEY AUTOINCREMENT, code TEXT NOT NULL,"
                      " unix_ms INTEGER NOT NULL, action TEXT);") &&
             exec_sql(copy) &&
             exec_sql("DROP TABLE scans;") &&
             exec_sql("ALTER TABLE scans_new RENAME TO scans;") &&
             exec_sql("COMMIT;");
        if (!ok) exec_sql("ROLLBACK;");
        else fprintf(stderr, "[scan_log] upgraded table scans (times now only in unix_ms)\n");
    }
    if (ok && table_exists("checkins") && has_column("checkins", "check_in")) {
        ok = exec_sql("BEGIN;") &&
             exec_sql("CREATE TABLE checkins_new (id INTEGER PRIMARY KEY AUTOINCREMENT, code TEXT NOT NULL,"
                      " check_in_ms INTEGER NOT NULL, check_out_ms INTEGER, duration_s INTEGER);") &&
             exec_sql("INSERT INTO checkins_new (id, code, check_in_ms, check_out_ms, duration_s)"
                      " SELECT id, code, check_in_ms, check_out_ms, duration_s FROM checkins;") &&
             exec_sql("DROP TABLE checkins;") &&
             exec_sql("ALTER TABLE checkins_new RENAME TO checkins;") &&
             exec_sql("COMMIT;");
        if (!ok) exec_sql("ROLLBACK;");
        else fprintf(stderr, "[scan_log] upgraded table checkins (times now only in *_ms)\n");
    }
    return ok;
}

bool scan_log_open(const char *path) {
    if (s_db) return true;
    if (!path) path = SCAN_LOG_FILE;
    make_parent_dirs(path);

    if (sqlite3_open(path, &s_db) != SQLITE_OK) {
        fprintf(stderr, "[scan_log] can't open %s: %s (check-ins won't be saved)\n", path,
                s_db ? sqlite3_errmsg(s_db) : "out of memory");
        sqlite3_close(s_db);
        s_db = NULL;
        return false;
    }
    sqlite3_busy_timeout(s_db, 2000);

    /* WAL + NORMAL: a power cut can't corrupt the database, and the SD card is
     * written less than with the default journal */
    exec_sql("PRAGMA journal_mode=WAL;");
    exec_sql("PRAGMA synchronous=NORMAL;");

    /* Times are stored only as ms since 1970 (UTC). Databases from earlier
     * versions also had text copies of the times; those columns are removed. */
    bool ok = upgrade_old_tables() &&
              exec_sql("CREATE TABLE IF NOT EXISTS scans ("
                       " id         INTEGER PRIMARY KEY AUTOINCREMENT,"
                       " code       TEXT    NOT NULL,"
                       " unix_ms    INTEGER NOT NULL,"
                       " action     TEXT);") &&
              exec_sql("CREATE INDEX IF NOT EXISTS scans_by_time ON scans(unix_ms);") &&
              exec_sql("CREATE TABLE IF NOT EXISTS checkins ("
                       " id           INTEGER PRIMARY KEY AUTOINCREMENT,"
                       " code         TEXT    NOT NULL,"
                       " check_in_ms  INTEGER NOT NULL,"
                       " check_out_ms INTEGER,"
                       " duration_s   INTEGER);") &&
              /* fast lookup of the open visit for a code */
              exec_sql("CREATE INDEX IF NOT EXISTS checkins_open ON checkins(code) WHERE check_out_ms IS NULL;");

    ok = ok &&
         prepare(&s_find_open, "SELECT id, check_in_ms FROM checkins WHERE code = ? AND check_out_ms IS NULL"
                               " ORDER BY id DESC LIMIT 1;") &&
         prepare(&s_check_in, "INSERT INTO checkins (code, check_in_ms) VALUES (?, ?);") &&
         prepare(&s_check_out, "UPDATE checkins SET check_out_ms = ?, duration_s = ? WHERE id = ?;") &&
         prepare(&s_scan, "INSERT INTO scans (code, unix_ms, action) VALUES (?, ?, ?);");
    if (!ok) {
        scan_log_close();
        return false;
    }
    return true;
}

/* Current time as ms since 1970 (UTC) */
static long long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static const char *action_text(scan_action_t a) {
    return a == SCAN_ACTION_CHECK_IN ? "IN" : "OUT";
}

/* No database: keep open visits in memory so check-in/out still works */
static void record_in_memory(const char *code, long long ms, scan_result_t *r) {
    for (int i = 0; i < s_mem_n; i++) {
        if (strcmp(s_mem[i].code, code) != 0) continue;
        r->action = SCAN_ACTION_CHECK_OUT;
        r->in_ms = s_mem[i].in_ms;
        r->out_ms = ms;
        s_mem[i] = s_mem[--s_mem_n];
        return;
    }
    if (s_mem_n == MEM_MAX) s_mem_n--; /* full: drop the newest to make room */
    snprintf(s_mem[s_mem_n].code, sizeof(s_mem[s_mem_n].code), "%s", code);
    s_mem[s_mem_n++].in_ms = ms;
    r->action = SCAN_ACTION_CHECK_IN;
    r->in_ms = ms;
}

static bool record_in_db(const char *code, long long ms, scan_result_t *r) {
    if (!exec_sql("BEGIN IMMEDIATE;")) return false;
    bool ok = true;

    sqlite3_reset(s_find_open);
    sqlite3_bind_text(s_find_open, 1, code, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(s_find_open);
    if (rc == SQLITE_ROW) { /* checked in: check out */
        long long id = sqlite3_column_int64(s_find_open, 0);
        r->action = SCAN_ACTION_CHECK_OUT;
        r->in_ms = sqlite3_column_int64(s_find_open, 1);
        r->out_ms = ms;
        sqlite3_reset(s_check_out);
        sqlite3_bind_int64(s_check_out, 1, ms);
        sqlite3_bind_int64(s_check_out, 2, (ms - r->in_ms) / 1000);
        sqlite3_bind_int64(s_check_out, 3, id);
        ok = sqlite3_step(s_check_out) == SQLITE_DONE;
    } else if (rc == SQLITE_DONE) { /* not checked in: check in */
        r->action = SCAN_ACTION_CHECK_IN;
        r->in_ms = ms;
        sqlite3_reset(s_check_in);
        sqlite3_bind_text(s_check_in, 1, code, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_check_in, 2, ms);
        ok = sqlite3_step(s_check_in) == SQLITE_DONE;
    } else {
        ok = false;
    }

    if (ok) {
        sqlite3_reset(s_scan);
        sqlite3_bind_text(s_scan, 1, code, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_scan, 2, ms);
        sqlite3_bind_text(s_scan, 3, action_text(r->action), -1, SQLITE_STATIC);
        ok = sqlite3_step(s_scan) == SQLITE_DONE;
    }
    if (ok) ok = exec_sql("COMMIT;");
    if (!ok) {
        fprintf(stderr, "[scan_log] couldn't save \"%s\": %s\n", code, sqlite3_errmsg(s_db));
        exec_sql("ROLLBACK;");
    }
    return ok;
}

bool scan_log_record(const char *code, scan_result_t *result) {
    scan_result_t r;
    memset(&r, 0, sizeof(r));
    if (!code || !code[0]) return false;
    long long ms = now_ms();

    /* Same code again within a few seconds: a double read. Only shown on screen,
     * nothing is toggled or saved. */
    if (strcmp(code, s_last_code) == 0 && ms - s_last_ms < SCAN_REPEAT_GUARD_MS) {
        r = s_last_result;                  /* same times and duration as last time */
        r.action = SCAN_ACTION_REPEAT;
        r.repeat_of = s_last_action;
        if (result) *result = r;
        return true;
    }

    if (s_db && record_in_db(code, ms, &r)) {
        r.saved = true;
    } else {
        record_in_memory(code, ms, &r);
        r.saved = false;
    }
    if (r.action == SCAN_ACTION_CHECK_OUT) r.duration_ms = r.out_ms - r.in_ms;

    snprintf(s_last_code, sizeof(s_last_code), "%s", code);
    s_last_ms = ms;
    s_last_action = r.action;
    s_last_result = r;
    if (result) *result = r;
    return true;
}

void scan_log_close(void) {
    sqlite3_stmt **all[] = { &s_find_open, &s_check_in, &s_check_out, &s_scan };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (*all[i]) sqlite3_finalize(*all[i]);
        *all[i] = NULL;
    }
    if (s_db) sqlite3_close(s_db);
    s_db = NULL;
}
