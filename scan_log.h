#ifndef SCAN_LOG_H
#define SCAN_LOG_H

/*
 * Inventory check-in / check-out, stored in SQLite.
 *
 * Each scan of a code toggles it: the first scan checks it IN, the next scan
 * of the same code checks it OUT (with the time it was in), the next checks it
 * IN again, and so on.
 *
 * Times are stored as milliseconds since 1970 (UTC), like JavaScript Date.now().
 *
 * Table "checkins": one row per visit
 *   id            INTEGER  row number
 *   code          TEXT     the item's code
 *   check_in_ms   INTEGER  check-in time
 *   check_out_ms  INTEGER  check-out time, NULL while the item is still checked in
 *   duration_s    INTEGER  seconds between check-in and check-out, NULL while checked in
 *
 * Table "scans": every counted scan
 *   id, code
 *   unix_ms       INTEGER  time of the scan
 *   action        TEXT     'IN' or 'OUT'
 * A code scanned again too soon (SCAN_REPEAT_GUARD_MS) is only shown on screen,
 * not saved.
 *
 * Examples (datetime() turns the ms into readable local time):
 *   -- items checked in right now
 *   SELECT code, datetime(check_in_ms / 1000, 'unixepoch', 'localtime') FROM checkins
 *    WHERE check_out_ms IS NULL;
 *   -- finished visits, newest first
 *   SELECT code, check_in_ms, check_out_ms, duration_s FROM checkins
 *    WHERE check_out_ms IS NOT NULL ORDER BY id DESC;
 *
 * Build: sudo apt install libsqlite3-dev, then link with sqlite3.
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where the database is stored. Override with -DSCAN_LOG_FILE=... */
#ifndef SCAN_LOG_FILE
#define SCAN_LOG_FILE "/storage/pi/scans.db"
#endif

/* The same code scanned again within this time is not counted (the scanner can
 * read a code twice in a row): it is shown on screen but not saved.
 * Override with -DSCAN_REPEAT_GUARD_MS=... */
#ifndef SCAN_REPEAT_GUARD_MS
#define SCAN_REPEAT_GUARD_MS 5000
#endif

typedef enum {
    SCAN_ACTION_CHECK_IN = 0,
    SCAN_ACTION_CHECK_OUT,
    SCAN_ACTION_REPEAT          /* scanned again too soon: nothing changed or saved */
} scan_action_t;

typedef struct {
    scan_action_t action;
    scan_action_t repeat_of;    /* for SCAN_ACTION_REPEAT: what the previous scan did;
                                   the times below are then those of that scan */
    long long     in_ms;        /* check-in time, ms since 1970 */
    long long     out_ms;       /* check-out time, 0 while checked in */
    long long     duration_ms;  /* out - in, 0 while checked in */
    bool          saved;        /* false if the database isn't available */
} scan_result_t;

/* Open (or create) the database. Returns false if it can't; check-in/out still
 * works while the app runs, but nothing is saved. */
bool scan_log_open(const char *path);

/* Record a scan: checks the code in or out and fills *result. */
bool scan_log_record(const char *code, scan_result_t *result);

void scan_log_close(void);

#ifdef __cplusplus
}
#endif

#endif /* SCAN_LOG_H */
