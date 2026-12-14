#ifndef SCANNER_CONFIG_H
#define SCANNER_CONFIG_H

/*
 * Settings screen for the GM69 barcode scanner and the YonuKiosk display.
 * Needs LVGL v9.x (tested with 9.2 and 9.6).
 *
 * Required lv_conf.h options:
 *   LV_USE_TABVIEW, LV_USE_BUTTONMATRIX, LV_USE_SWITCH, LV_USE_SLIDER,
 *   LV_USE_MSGBOX, LV_USE_LED, LV_USE_LABEL
 *   At least LV_FONT_MONTSERRAT_12 and LV_FONT_MONTSERRAT_14.
 *   Any other Montserrat size you enable (16, 20, 24, 28...) is found
 *   automatically and used when the screen is big.
 *   IMPORTANT for big screens: text can only be as big as the largest font you
 *   enable. Enable these so text grows with the screen:
 *     12 14 16 18 20 22 24 28 32 36 40 48
 *   (System tab shows a warning when a bigger font is needed than is enabled.)
 *
 * Screen sizes:
 *   The UI grows with the screen resolution on a gentle curve, so a big screen,
 *   which people view from further away, gets bigger buttons and text:
 *     480x320 = x1.0   800x480 = x1.3   1024x600 = x1.55
 *     1280x800 = x1.9  1920x1080 = x2.3
 *   Wide screens also show cards side by side.
 *   The user can make everything smaller or bigger (S / M / L / XL / XXL) on the
 *   System tab. To force a scale yourself, set ctx->ui_scale (e.g. 2.0f).
 */

#include "lvgl/lvgl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where settings are saved between reboots, as JSON (needs json-c:
 * apt install libjson-c-dev, link with json-c). Override with -DSCANNER_CONFIG_FILE=... */
#ifndef SCANNER_CONFIG_FILE
#define SCANNER_CONFIG_FILE "/storage/pi/settings.json"
#endif

/* All scanner commands come from the GM69 manual, Appendix 6 ("Serial Port
 * Instruction"), and are built by scanner_ssi_build_param(). */

typedef enum {
    SCANNER_MODE_TRIGGER = 0,   /* manual: button trigger */
    SCANNER_MODE_HOLD,          /* manual: button holding */
    SCANNER_MODE_CONTINUOUS,    /* factory default */
    SCANNER_MODE_INDUCTION,     /* automatic induction ("auto-sense") */
    SCANNER_MODE_HOST,          /* "Touch screen": the kiosk starts/stops decoding (host mode) */
    SCANNER_MODE_COUNT
} scanner_read_mode_t;

typedef enum {
    SCANNER_INTERVAL_OFF = 0,
    SCANNER_INTERVAL_0_5S,      /* factory default */
    SCANNER_INTERVAL_1S,
    SCANNER_INTERVAL_3S,
    SCANNER_INTERVAL_5S,
    SCANNER_INTERVAL_7S,
    SCANNER_INTERVAL_INF,       /* same code never read twice in a row */
    SCANNER_INTERVAL_COUNT
} scanner_same_code_interval_t;

typedef enum {
    SCANNER_BAUD_9600 = 0,      /* factory default */
    SCANNER_BAUD_19200,
    SCANNER_BAUD_38400,
    SCANNER_BAUD_57600,
    SCANNER_BAUD_115200,
    SCANNER_BAUD_COUNT
} scanner_baud_rate_t;

/* Illumination and aimer: */
typedef enum {
    SCANNER_LIGHT_AUTO = 0,     /* on only while reading (factory default) */
    SCANNER_LIGHT_ON,           /* always on */
    SCANNER_LIGHT_OFF,          /* always off */
    SCANNER_LIGHT_COUNT
} scanner_light_mode_t;

typedef struct {
    uint32_t bg_color_hex;      /* screen background          */
    uint32_t surface_color_hex; /* result card background     */
    uint32_t accent_color_hex;  /* card border / highlights   */
    uint32_t text_color_hex;    /* text                       */
    uint8_t  text_size_px;      /* size of the scanned code in dp (same physical size on every
                                   screen; 1 dp = 1 px on a 3.5" 480x320). 0 = Auto: as big as the
                                   card allows. Long codes always shrink to fit. */
} scanner_ui_style_t;

struct scanner_config_ctx_s;
typedef void (*scanner_config_cb_t)(struct scanner_config_ctx_s *ctx);

typedef struct scanner_config_ctx_s {
    int serial_fd;

    /* Scanner settings (Scan tab) */
    scanner_read_mode_t          read_mode;
    scanner_same_code_interval_t same_code_interval;
    uint8_t                      scan_timeout_idx;   /* 3 s, 5 s, 10 s, 20 s, never */
    uint8_t                      break_time_ds;      /* continuous: pause between reads, 0.1 s units */
    uint8_t                      sensitivity;        /* auto-sense: 1 high, 2 medium, 3 low */
    uint8_t                      stable_time_idx;    /* auto-sense: 0.3 s, 0.5 s, 1 s */
    bool                         codes_1d;           /* barcode types */
    bool                         codes_qr;
    bool                         codes_datamatrix;
    bool                         codes_pdf417;

    /* Lights tab */
    scanner_light_mode_t         lighting_mode;      /* illumination */
    scanner_light_mode_t         aimer_mode;         /* aiming light (collimation) */
    bool                         aimer_blink;
    bool                         good_read_led;

    /* Sound tab */
    uint8_t                      buzzer_level;       /* 1 = low, 2 = medium, 3 = high */
    bool                         good_read_prompt_enabled; /* beep on good read */
    bool                         startup_beep;
    bool                         muted;              /* silent mode: all scanner sounds off,
                                                        other sound settings are kept */

    /* System tab */
    scanner_baud_rate_t          baud_rate;
    bool                         setup_codes_enabled; /* scanner accepts setup barcodes */
    /* Settings the automatic check must not send (the scanner dropped off right
     * after one was sent, twice), as (prefix << 8) | param. Saved in settings.json. */
    uint16_t                     auto_skip[8];
    uint8_t                      auto_skip_n;
    /* Settings that made it drop off once (could also have been someone unplugging
     * it): skipped until the app restarts; a second time makes them auto_skip. */
    uint16_t                     auto_suspect[8];
    uint8_t                      auto_suspect_n;

    /* PIN for opening Settings: SHA-256 hex of the 6-digit PIN, "" = default 000000 */
    char                         pin_hash[65];

    /* Kiosk settings */
    scanner_ui_style_t ui_style;
    uint32_t           result_hold_ms;            /* 0 = keep the result until the next scan */
    bool               screensaver_enabled;       /* show a drifting clock after a while idle */
    uint32_t           screensaver_ms;            /* idle time before it starts */

    /* Card reader (an RFID reader that acts as a USB keyboard): tap a card, then
     * scan the items you take or return */
    bool               card_reader_enabled;       /* on: a card must be tapped before items are scanned */
    uint8_t            visit_s;                   /* a visit ends after this long without a scan */
    /* Filled in by the kiosk, shown in Settings */
    bool               card_reader_found;
    char               card_reader_name[64];
    char               last_card[40];

    /* Settings screen sizing */
    float   ui_scale;             /* 0 = automatic from resolution; or a fixed scale, e.g. 2.0f */
    uint8_t settings_scale_pct;   /* user size choice for both screens: 85 (S), 100 (M),
                                     120 (L), 140 (XL), 170 (XXL) */

    /* Called when a display setting changes (live) and when the settings screen closes. */
    scanner_config_cb_t on_style_changed;
    void               *user_data;
} scanner_config_ctx_t;

/* The card reader is found by this text in its input device name (any case).
 * Override with -DCARD_READER_NAME=... */
#ifndef CARD_READER_NAME
#define CARD_READER_NAME "RFIDeas"
#endif

/* Fill ctx with defaults, then load SCANNER_CONFIG_FILE if it exists. */
void scanner_config_init(scanner_config_ctx_t *ctx, int serial_fd);
/* Tell the settings module the port was closed (-1) or (re)opened. On a new port
 * it applies the saved baud rate to the host side and reads the scanner's settings. */
void scanner_config_set_serial_fd(scanner_config_ctx_t *ctx, int serial_fd);

/* Open the settings screen. Back returns to parent_scr. */
void scanner_config_open(scanner_config_ctx_t *ctx, lv_obj_t *parent_scr);
bool scanner_config_is_open(void);

/* Call from your scan handler. While settings are open, the code is shown as a
 * toast, so changes can be tested without leaving the screen. */
void scanner_config_notify_scan(const char *barcode);
/* Call when a card is read (shown in Settings while open) and when the card
 * reader is found or lost (ctx->card_reader_found / card_reader_name changed). */
void scanner_config_notify_card(const char *card);
void scanner_config_card_reader_changed(void);

/* Largest enabled Montserrat font that is <= px (or the smallest one enabled). */
const lv_font_t *scanner_config_get_font(uint8_t px);

/* px per dp for this display, including the user's size choice (see "Screen sizes" above).
 * Use it to size your own screens: px = dp * scanner_config_screen_scale(ctx). */
float scanner_config_screen_scale(const scanner_config_ctx_t *ctx);

/* Largest enabled font, up to want_px, that fits text inside max_w x max_h
 * (wrapping onto several lines if needed). Good for long barcodes. */
const lv_font_t *scanner_config_fit_font(const char *text, int32_t want_px, int32_t max_w, int32_t max_h);

/* True when the theme's card colour is light, so status colours should be darker */
bool scanner_config_is_light_theme(const scanner_config_ctx_t *ctx);

/* Kept for older code: applies only the background and text colours to a screen. */
void scanner_config_apply_ui_style(scanner_config_ctx_t *ctx, lv_obj_t *target_scr);

bool scanner_config_save(const scanner_config_ctx_t *ctx, const char *path);
bool scanner_config_load(scanner_config_ctx_t *ctx, const char *path);

/* ---- Reading the scanner's current settings ----
 * The scanner answers a PARAM_REQUEST with its current values. Call
 * scanner_config_rx_filter() on every chunk read from the serial port (even an
 * empty one, so timeouts are handled): it takes out the scanner's binary replies
 * (ACK/NAK and parameter values), applies the values to ctx, and leaves only the
 * barcode bytes in buf. Returns how many barcode bytes are left.
 * buf must have room for cap bytes (a few bytes may be held back between calls).
 * Note: the GM69 manual names PARAM_REQUEST but doesn't print its format; the
 * standard SSI format is used ([len] C7 04 00 [params] [checksum]). */
size_t scanner_config_rx_filter(scanner_config_ctx_t *ctx, uint8_t *buf, size_t len, size_t cap);

/* ---- Detecting a disconnected or silent scanner ----
 * Call scanner_config_link_check() about once a second. It returns:
 *   SCANNER_LINK_DISCONNECTED  no serial port (ctx->serial_fd < 0)
 *   SCANNER_LINK_NO_RESPONSE   port is open but the scanner stopped answering
 *                              (wired UART unplugged, scanner without power)
 *   SCANNER_LINK_OK            otherwise
 * After 5 s without any data from the scanner it sends a small parameter
 * request and expects an answer within ~2 s. This check only starts once the
 * scanner has answered at least once, so a scanner that never answers
 * requests is not reported as silent. */
typedef enum {
    SCANNER_LINK_OK = 0,
    SCANNER_LINK_NO_RESPONSE,
    SCANNER_LINK_DISCONNECTED
} scanner_link_t;
scanner_link_t scanner_config_link_check(scanner_config_ctx_t *ctx);

/* ---- Touch screen mode (scanner in host mode) ----
 * START_DECODE / STOP_DECODE from the manual (Table 6-1). Only work while the
 * scanner is in host mode (read_mode == SCANNER_MODE_HOST). The scanner stops by
 * itself after a successful read or when the scan timeout runs out. */
bool scanner_config_start_decode(scanner_config_ctx_t *ctx);
bool scanner_config_stop_decode(scanner_config_ctx_t *ctx);

/* Scan timeout in ms for the current setting (0 = never) */
uint32_t scanner_config_scan_timeout_ms(const scanner_config_ctx_t *ctx);

/* State of the last check, e.g. to show a spinner while checking */
typedef enum {
    SCANNER_SYNC_IDLE = 0,
    SCANNER_SYNC_WAITING,       /* request sent, waiting for the answer (up to 2 s) */
    SCANNER_SYNC_DONE,          /* the scanner answered */
    SCANNER_SYNC_FAILED         /* no answer */
} scanner_sync_t;
scanner_sync_t scanner_config_sync_state(void);

/* Check that the scanner uses this app's settings, and send back any that differ
 * (e.g. changed with another device or a setup barcode). Also done when the
 * scanner connects and when Settings opens. The app's settings always win. */
bool scanner_config_check_scanner(scanner_config_ctx_t *ctx);

/* All log lines of the app ([scanner], [scanner_config], [scan_log], serial
 * port and TTY errors) go to stderr through SCANNER_LOG(). Set to 0 (here or
 * with -DSCANNER_CONFIG_LOG_SYNC=0) to turn every one of them off. */
#ifndef SCANNER_CONFIG_LOG_SYNC
#define SCANNER_CONFIG_LOG_SYNC 1
#endif
#if SCANNER_CONFIG_LOG_SYNC
#include <stdio.h>
#define SCANNER_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define SCANNER_LOG(...) ((void)0)
#endif

/* Send raw bytes to the scanner. */
bool scanner_send_raw_cmd(scanner_config_ctx_t *ctx, const uint8_t *cmd, size_t len, const char *desc);

/* Build a PARAM_SEND frame as listed in the GM69 manual, Appendix 6:
 *   [len] C6 04 08 00 [prefix] [param] [value] [chk_hi] [chk_lo]
 * prefix: 0 for none, or 0xF0..0xF3 for extended parameters.
 * The checksum is the two's complement of the byte sum.
 * Returns the frame length (9 or 10), or 0 if out_size is too small. */
size_t scanner_ssi_build_param(uint8_t prefix, uint8_t param, uint8_t value,
                               uint8_t *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* SCANNER_CONFIG_H */
