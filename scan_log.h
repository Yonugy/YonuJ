#ifndef SCAN_LOG_H
#define SCAN_LOG_H

/*
 * Saves every scanned code to an SQLite database.
 *
 * Table "scans":
 *   id          INTEGER  row number, counts up
 *   code        TEXT     the scanned code
 *   scanned_at  TEXT     local time, "YYYY-MM-DD HH:MM:SS.mmm"
 *   unix_ms     INTEGER  same moment, milliseconds since 1970 (UTC), for sorting/filtering
 *
 * Read it with any SQLite tool, e.g.:
 *   sqlite3 /var/lib/yonukiosk/scans.db "SELECT scanned_at, code FROM scans ORDER BY id DESC LIMIT 20;"
 *
 * Build: sudo apt install libsqlite3-dev, then link with -lsqlite3
 * (CMake: add sqlite3 to target_link_libraries).
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where the database is stored. Override with -DSCAN_LOG_FILE=... */
#ifndef SCAN_LOG_FILE
#define SCAN_LOG_FILE "/var/lib/yonukiosk/scans.db"
#endif

/* Open (or create) the database. Returns false if it can't; the kiosk keeps
 * working, scans just aren't saved. */
bool scan_log_open(const char *path);

/* Save one scan with the current time. Returns false if it couldn't be saved. */
bool scan_log_add(const char *code);

void scan_log_close(void);

#ifdef __cplusplus
}
#endif

#endif /* SCAN_LOG_H */
