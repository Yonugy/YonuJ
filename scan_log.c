/*
 * scan_log.c - saves every scanned code to SQLite (see scan_log.h)
 */
#include "scan_log.h"

#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

static sqlite3 *s_db = NULL;
static sqlite3_stmt *s_insert = NULL;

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

bool scan_log_open(const char *path) {
    if (s_db) return true;
    if (!path) path = SCAN_LOG_FILE;
    make_parent_dirs(path);

    if (sqlite3_open(path, &s_db) != SQLITE_OK) {
        fprintf(stderr, "[scan_log] can't open %s: %s (scans won't be saved)\n", path,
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

    if (!exec_sql("CREATE TABLE IF NOT EXISTS scans ("
                  " id         INTEGER PRIMARY KEY AUTOINCREMENT,"
                  " code       TEXT    NOT NULL,"
                  " scanned_at TEXT    NOT NULL,"
                  " unix_ms    INTEGER NOT NULL);") ||
        !exec_sql("CREATE INDEX IF NOT EXISTS scans_by_time ON scans(unix_ms);")) {
        scan_log_close();
        return false;
    }

    if (sqlite3_prepare_v2(s_db, "INSERT INTO scans (code, scanned_at, unix_ms) VALUES (?, ?, ?);",
                           -1, &s_insert, NULL) != SQLITE_OK) {
        fprintf(stderr, "[scan_log] prepare failed: %s\n", sqlite3_errmsg(s_db));
        scan_log_close();
        return false;
    }
    return true;
}

bool scan_log_add(const char *code) {
    if (!s_db || !s_insert || !code || !code[0]) return false;

    struct timeval tv;
    gettimeofday(&tv, NULL);
    long long unix_ms = (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    struct tm lt;
    localtime_r(&tv.tv_sec, &lt);
    char when[24], stamp[48];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &lt);
    snprintf(stamp, sizeof(stamp), "%s.%03d", when, (int)(tv.tv_usec / 1000));

    sqlite3_reset(s_insert);
    sqlite3_bind_text(s_insert, 1, code, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s_insert, 2, stamp, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s_insert, 3, unix_ms);
    if (sqlite3_step(s_insert) != SQLITE_DONE) {
        fprintf(stderr, "[scan_log] couldn't save \"%s\": %s\n", code, sqlite3_errmsg(s_db));
        return false;
    }
    return true;
}

void scan_log_close(void) {
    if (s_insert) sqlite3_finalize(s_insert);
    s_insert = NULL;
    if (s_db) sqlite3_close(s_db);
    s_db = NULL;
}
