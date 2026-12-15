#ifndef SCAN_LOG_H
#define SCAN_LOG_H

/*
 * Inventory check-out / check-in, stored in SQLite.
 *
 * Items start in stock. The first scan of a code checks it OUT, the next scan
 * checks it back IN (with how long it was out), the next checks it OUT again,
 * and so on.
 *
 * Times are stored as milliseconds since 1970 (UTC), like JavaScript Date.now().
 *
 * Table "transaction": one row per time an item was taken out
 *   (TRANSACTION is a reserved word in SQL: always write the name in double quotes)
 *   id            INTEGER  row number
 *   code          TEXT     the item's code
 *   check_out_ms  INTEGER  when it was checked out
 *   check_in_ms   INTEGER  when it came back, NULL while it is still out
 *   duration_s    INTEGER  seconds it was out, NULL while it is still out
 *   card_out      TEXT     card that checked it out (NULL without the card reader)
 *   card_in       TEXT     card that checked it in (any card can return an item)
 *   card_out_error TEXT    why card_out was not authorized (e.g. 'invalid card'), NULL if it was
 *   card_in_error  TEXT    the same for card_in
 *
 * Table "scan": every counted scan
 *   id, code
 *   unix_ms       INTEGER  time of the scan
 *   action        TEXT     'OUT' or 'IN'
 *   card          TEXT     card tapped for this scan (NULL without the card reader)
 *   card_ok       INTEGER  1 = card authorized, 0 = not (scan still counted), NULL = no card
 *   card_error    TEXT     why it was not authorized, NULL if it was
 * A code scanned again too soon (SCAN_REPEAT_GUARD_MS) is only shown on screen,
 * not saved.
 *
 * Examples (datetime() turns the ms into readable local time):
 *   -- items out right now
 *   SELECT code, datetime(check_out_ms / 1000, 'unixepoch', 'localtime') FROM "transaction"
 *    WHERE check_in_ms IS NULL;
 *   -- finished loans, newest first
 *   SELECT code, check_out_ms, check_in_ms, duration_s FROM "transaction"
 *    WHERE check_in_ms IS NOT NULL ORDER BY id DESC;
 *   -- what one card has out right now
 *   SELECT code FROM "transaction" WHERE card_out = '0012345678' AND check_in_ms IS NULL;
 *   -- check-outs by a card that was not authorized
 *   SELECT code, card_out, card_out_error FROM "transaction" WHERE card_out_error IS NOT NULL;
 *
 * A scans.db made before the card reader is kept: the card columns are added
 * when it is opened, and older rows have no card (NULL).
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
    SCAN_ACTION_CHECK_OUT = 0,  /* first scan: the item leaves */
    SCAN_ACTION_CHECK_IN,       /* next scan: it's back */
    SCAN_ACTION_REPEAT          /* scanned again too soon: nothing changed or saved */
} scan_action_t;

typedef struct {
    scan_action_t action;
    scan_action_t repeat_of;    /* for SCAN_ACTION_REPEAT: what the previous scan did;
                                   the times below are then those of that scan */
    long long     out_ms;       /* check-out time, ms since 1970 */
    long long     in_ms;        /* check-in time, 0 while the item is out */
    long long     duration_ms;  /* in - out (how long it was out), 0 while it is out */
    bool          saved;        /* false if the database isn't available */
} scan_result_t;

/* Open (or create) the database. Returns false if it can't; check-in/out still
 * works while the app runs, but nothing is saved. */
bool scan_log_open(const char *path);

/* Record a scan: checks the code in or out and fills *result.
 * card: the card tapped for it, or NULL/"" without the card reader.
 * card_error: NULL/"" if the card is authorized, else why not (the scan is
 * still counted and saved). Ignored without a card. */
bool scan_log_record(const char *code, const char *card, const char *card_error, scan_result_t *result);

void scan_log_close(void);

#ifdef __cplusplus
}
#endif

#endif /* SCAN_LOG_H */
