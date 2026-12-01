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

    bool ok = exec_sql("CREATE TABLE IF NOT EXISTS scans ("
                       " id         INTEGER PRIMARY KEY AUTOINCREMENT,"
                       " code       TEXT    NOT NULL,"
                       " scanned_at TEXT    NOT NULL,"
                       " unix_ms    INTEGER NOT NULL,"
                       " action     TEXT);") &&
              exec_sql("CREATE INDEX IF NOT EXISTS scans_by_time ON scans(unix_ms);") &&
              exec_sql("CREATE TABLE IF NOT EXISTS checkins ("
                       " id           INTEGER PRIMARY KEY AUTOINCREMENT,"
                       " code         TEXT    NOT NULL,"
                       " check_in     TEXT    NOT NULL,"
                       " check_in_ms  INTEGER NOT NULL,"
                       " check_out    TEXT,"
                       " check_out_ms INTEGER,"
                       " duration_s   INTEGER);") &&
              /* fast lookup of the open visit for a code */
              exec_sql("CREATE INDEX IF NOT EXISTS checkins_open ON checkins(code) WHERE check_out_ms IS NULL;");
    /* Databases from the previous version have no scans.action column */
    if (ok && !has_column("scans", "action")) ok = exec_sql("ALTER TABLE scans ADD COLUMN action TEXT;");

    ok = ok &&
         prepare(&s_find_open, "SELECT id, check_in_ms FROM checkins WHERE code = ? AND check_out_ms IS NULL"
                               " ORDER BY id DESC LIMIT 1;") &&
         prepare(&s_check_in, "INSERT INTO checkins (code, check_in, check_in_ms) VALUES (?, ?, ?);") &&
         prepare(&s_check_out, "UPDATE checkins SET check_out = ?, check_out_ms = ?, duration_s = ? WHERE id = ?;") &&
         prepare(&s_scan, "INSERT INTO scans (code, scanned_at, unix_ms, action) VALUES (?, ?, ?, ?);");
    if (!ok) {
        scan_log_close();
        return false;
    }
    return true;
}

/* Current time as ms since 1970 and as local text "YYYY-MM-DD HH:MM:SS.mmm" */
static long long now_ms(char *stamp, size_t n) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm lt;
    localtime_r(&tv.tv_sec, &lt);
    char when[24];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &lt);
    snprintf(stamp, n, "%s.%03d", when, (int)(tv.tv_usec / 1000));
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static const char *action_text(scan_action_t a) {
    return a == SCAN_ACTION_CHECK_IN ? "IN" : a == SCAN_ACTION_CHECK_OUT ? "OUT" : "REPEAT";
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

static bool record_in_db(const char *code, const char *stamp, long long ms, scan_result_t *r) {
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
        sqlite3_bind_text(s_check_out, 1, stamp, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_check_out, 2, ms);
        sqlite3_bind_int64(s_check_out, 3, (ms - r->in_ms) / 1000);
        sqlite3_bind_int64(s_check_out, 4, id);
        ok = sqlite3_step(s_check_out) == SQLITE_DONE;
    } else if (rc == SQLITE_DONE) { /* not checked in: check in */
        r->action = SCAN_ACTION_CHECK_IN;
        r->in_ms = ms;
        sqlite3_reset(s_check_in);
        sqlite3_bind_text(s_check_in, 1, code, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s_check_in, 2, stamp, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_check_in, 3, ms);
        ok = sqlite3_step(s_check_in) == SQLITE_DONE;
    } else {
        ok = false;
    }

    if (ok) {
        sqlite3_reset(s_scan);
        sqlite3_bind_text(s_scan, 1, code, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s_scan, 2, stamp, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_scan, 3, ms);
        sqlite3_bind_text(s_scan, 4, action_text(r->action), -1, SQLITE_STATIC);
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
    char stamp[48];
    long long ms = now_ms(stamp, sizeof(stamp));

    /* Same code again within a few seconds: a double read, don't toggle */
    if (strcmp(code, s_last_code) == 0 && ms - s_last_ms < SCAN_REPEAT_GUARD_MS) {
        r.action = SCAN_ACTION_REPEAT;
        r.repeat_of = s_last_action;
        r.saved = (s_db != NULL);
        if (s_db) {
            sqlite3_reset(s_scan);
            sqlite3_bind_text(s_scan, 1, code, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(s_scan, 2, stamp, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(s_scan, 3, ms);
            sqlite3_bind_text(s_scan, 4, "REPEAT", -1, SQLITE_STATIC);
            sqlite3_step(s_scan);
        }
        if (result) *result = r;
        return true;
    }

    if (s_db && record_in_db(code, stamp, ms, &r)) {
        r.saved = true;
    } else {
        record_in_memory(code, ms, &r);
        r.saved = false;
    }
    if (r.action == SCAN_ACTION_CHECK_OUT) r.duration_ms = r.out_ms - r.in_ms;

    snprintf(s_last_code, sizeof(s_last_code), "%s", code);
    s_last_ms = ms;
    s_last_action = r.action;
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
