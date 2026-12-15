/*
 * scan_log.c - inventory check-in / check-out in SQLite (see scan_log.h)
 */
#include "scan_log.h"
#include "scanner_config.h" /* SCANNER_LOG */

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
static scan_action_t s_last_action = SCAN_ACTION_CHECK_OUT;
static scan_result_t s_last_result;       /* times of the last counted scan, shown again on a repeat */

/* Used only when the database can't be opened: open visits kept in memory */
#define MEM_MAX 256
static struct { char code[64]; long long out_ms; } s_mem[MEM_MAX]; /* items checked out */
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
        SCANNER_LOG("[scan_log] %s: %s\n", sql, err ? err : "error");
        sqlite3_free(err);
        return false;
    }
    return true;
}

static bool prepare(sqlite3_stmt **st, const char *sql) {
    if (sqlite3_prepare_v2(s_db, sql, -1, st, NULL) != SQLITE_OK) {
        SCANNER_LOG("[scan_log] prepare failed: %s\n", sqlite3_errmsg(s_db));
        return false;
    }
    return true;
}

/* A database made by an older version lacks newer columns: add them, old rows keep NULL */
static bool add_column_if_missing(const char *table, const char *column, const char *type) {
    char sql[160];
    snprintf(sql, sizeof(sql), "SELECT 1 FROM pragma_table_info('%s') WHERE name = '%s';", table, column);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(s_db, sql, -1, &st, NULL) != SQLITE_OK) {
        SCANNER_LOG("[scan_log] can't read columns of %s: %s\n", table, sqlite3_errmsg(s_db));
        return false;
    }
    bool have = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (have) return true;
    snprintf(sql, sizeof(sql), "ALTER TABLE \"%s\" ADD COLUMN %s %s;", table, column, type);
    if (!exec_sql(sql)) return false;
    SCANNER_LOG("[scan_log] added column %s.%s\n", table, column);
    return true;
}

bool scan_log_open(const char *path) {
    if (s_db) return true;
    if (!path) path = SCAN_LOG_FILE;
    make_parent_dirs(path);

    if (sqlite3_open(path, &s_db) != SQLITE_OK) {
        SCANNER_LOG("[scan_log] can't open %s: %s (check-ins won't be saved)\n", path,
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

    /* Times are stored only as ms since 1970 (UTC) */
    /* "transaction" is a reserved word in SQL, so the table name is always quoted */
    bool ok = exec_sql("CREATE TABLE IF NOT EXISTS scan ("
                       " id         INTEGER PRIMARY KEY AUTOINCREMENT,"
                       " code       TEXT    NOT NULL,"
                       " unix_ms    INTEGER NOT NULL,"
                       " action     TEXT,"
                       " card       TEXT,"
                       " card_ok    INTEGER,"
                       " card_error TEXT);") &&
              exec_sql("CREATE INDEX IF NOT EXISTS scan_by_time ON scan(unix_ms);") &&
              exec_sql("CREATE TABLE IF NOT EXISTS \"transaction\" ("
                       " id           INTEGER PRIMARY KEY AUTOINCREMENT,"
                       " code         TEXT    NOT NULL,"
                       " check_out_ms INTEGER NOT NULL,"
                       " check_in_ms  INTEGER,"
                       " duration_s   INTEGER,"
                       " card_out     TEXT,"
                       " card_in      TEXT,"
                       " card_out_error TEXT,"
                       " card_in_error  TEXT);") &&
              /* fast lookup of the item that is out for a code */
              exec_sql("CREATE INDEX IF NOT EXISTS transaction_open ON \"transaction\"(code) WHERE check_in_ms IS NULL;") &&
              /* card columns came with the card reader */
              add_column_if_missing("scan", "card", "TEXT") &&
              add_column_if_missing("transaction", "card_out", "TEXT") &&
              add_column_if_missing("transaction", "card_in", "TEXT") &&
              /* card check (authorized or not) came after */
              add_column_if_missing("scan", "card_ok", "INTEGER") &&
              add_column_if_missing("scan", "card_error", "TEXT") &&
              add_column_if_missing("transaction", "card_out_error", "TEXT") &&
              add_column_if_missing("transaction", "card_in_error", "TEXT");

    ok = ok &&
         prepare(&s_find_open, "SELECT id, check_out_ms FROM \"transaction\" WHERE code = ? AND check_in_ms IS NULL"
                               " ORDER BY id DESC LIMIT 1;") &&
         prepare(&s_check_out, "INSERT INTO \"transaction\" (code, check_out_ms, card_out, card_out_error) VALUES (?, ?, ?, ?);") &&
         prepare(&s_check_in, "UPDATE \"transaction\" SET check_in_ms = ?, duration_s = ?, card_in = ?, card_in_error = ? WHERE id = ?;") &&
         prepare(&s_scan, "INSERT INTO scan (code, unix_ms, action, card, card_ok, card_error) VALUES (?, ?, ?, ?, ?, ?);");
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

/* No database: keep checked-out items in memory so check-out/in still works */
static void record_in_memory(const char *code, long long ms, scan_result_t *r) {
    for (int i = 0; i < s_mem_n; i++) {
        if (strcmp(s_mem[i].code, code) != 0) continue;
        r->action = SCAN_ACTION_CHECK_IN;   /* it was out: it's back */
        r->out_ms = s_mem[i].out_ms;
        r->in_ms = ms;
        s_mem[i] = s_mem[--s_mem_n];
        return;
    }
    if (s_mem_n == MEM_MAX) s_mem_n--; /* full: drop the newest to make room */
    snprintf(s_mem[s_mem_n].code, sizeof(s_mem[s_mem_n].code), "%s", code);
    s_mem[s_mem_n++].out_ms = ms;
    r->action = SCAN_ACTION_CHECK_OUT;
    r->out_ms = ms;
}

/* NULL or "" (no card reader in use, no error) is stored as NULL */
static void bind_card(sqlite3_stmt *st, int col, const char *card) {
    if (card && card[0]) sqlite3_bind_text(st, col, card, -1, SQLITE_TRANSIENT);
    else sqlite3_bind_null(st, col);
}

static bool record_in_db(const char *code, const char *card, const char *card_err, long long ms, scan_result_t *r) {
    bool has_card = card && card[0];
    if (!has_card) card_err = NULL;           /* no card: nothing to authorize */
    if (!exec_sql("BEGIN IMMEDIATE;")) return false;
    bool ok = true;

    sqlite3_reset(s_find_open);
    sqlite3_bind_text(s_find_open, 1, code, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(s_find_open);
    if (rc == SQLITE_ROW) { /* it's out: check it back in */
        long long id = sqlite3_column_int64(s_find_open, 0);
        r->action = SCAN_ACTION_CHECK_IN;
        r->out_ms = sqlite3_column_int64(s_find_open, 1);
        r->in_ms = ms;
        sqlite3_reset(s_check_in);
        sqlite3_bind_int64(s_check_in, 1, ms);
        sqlite3_bind_int64(s_check_in, 2, (ms - r->out_ms) / 1000);
        bind_card(s_check_in, 3, card);
        bind_card(s_check_in, 4, card_err);
        sqlite3_bind_int64(s_check_in, 5, id);
        ok = sqlite3_step(s_check_in) == SQLITE_DONE;
    } else if (rc == SQLITE_DONE) { /* in stock: check it out */
        r->action = SCAN_ACTION_CHECK_OUT;
        r->out_ms = ms;
        sqlite3_reset(s_check_out);
        sqlite3_bind_text(s_check_out, 1, code, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_check_out, 2, ms);
        bind_card(s_check_out, 3, card);
        bind_card(s_check_out, 4, card_err);
        ok = sqlite3_step(s_check_out) == SQLITE_DONE;
    } else {
        ok = false;
    }

    if (ok) {
        sqlite3_reset(s_scan);
        sqlite3_bind_text(s_scan, 1, code, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(s_scan, 2, ms);
        sqlite3_bind_text(s_scan, 3, action_text(r->action), -1, SQLITE_STATIC);
        bind_card(s_scan, 4, card);
        if (has_card) sqlite3_bind_int(s_scan, 5, (card_err && card_err[0]) ? 0 : 1);
        else sqlite3_bind_null(s_scan, 5);
        bind_card(s_scan, 6, card_err);
        ok = sqlite3_step(s_scan) == SQLITE_DONE;
    }
    if (ok) ok = exec_sql("COMMIT;");
    if (!ok) {
        SCANNER_LOG("[scan_log] couldn't save \"%s\": %s\n", code, sqlite3_errmsg(s_db));
        exec_sql("ROLLBACK;");
    }
    return ok;
}

bool scan_log_record(const char *code, const char *card, const char *card_error, scan_result_t *result) {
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

    if (s_db && record_in_db(code, card, card_error, ms, &r)) {
        r.saved = true;
    } else {
        record_in_memory(code, ms, &r);
        r.saved = false;
    }
    if (r.action == SCAN_ACTION_CHECK_IN) r.duration_ms = r.in_ms - r.out_ms; /* how long it was out */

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
