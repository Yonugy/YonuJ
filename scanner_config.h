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
 *   automatically: it is offered as a kiosk text size and used by the settings
 *   screen on large or high-density displays. Recommended: 12 14 16 20 24 28,
 *   plus 36 and 48 for 7" and 10" screens, so the scanned code can be shown large.
 *
 * Screen sizes (3.5" to 10"):
 *   Sizes are based on the physical size of the screen, not its resolution, so a
 *   button is about the same size under your finger on every display
 *   (touch targets are at least ~7.5 mm). Wide screens show cards side by side
 *   instead of stretching them. The physical size is found from, in order:
 *     1. ctx->screen_diag_in, if you set it (e.g. 3.5f, 7.0f, 10.1f)
 *     2. lv_display_set_dpi(), if you set it to something other than LV_DPI_DEF
 *     3. a guess from the resolution (480x320 = 3.5", 800x480 and 1024x600 = 7",
 *        bigger = 10.1")
 *   The user can also pick S / M / L / XL on the System tab.
 */

#include "lvgl/lvgl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where settings are saved between reboots. Override with -DSCANNER_CONFIG_FILE=... */
#ifndef SCANNER_CONFIG_FILE
#define SCANNER_CONFIG_FILE "/etc/yonukiosk/settings.conf"
#endif

/* Commands whose bytes have not been checked on the real scanner are not sent:
 * their controls are greyed out and marked "Not set up".
 * Build with -DSCANNER_ALLOW_UNVERIFIED_CMDS=1 to send them anyway. */
#ifndef SCANNER_ALLOW_UNVERIFIED_CMDS
#define SCANNER_ALLOW_UNVERIFIED_CMDS 0
#endif

typedef enum {
    SCANNER_MODE_TRIGGER = 0,
    SCANNER_MODE_HOLD,
    SCANNER_MODE_CONTINUOUS,
    SCANNER_MODE_INDUCTION,
    SCANNER_MODE_COUNT
} scanner_read_mode_t;

typedef enum {
    SCANNER_INTERVAL_OFF = 0,
    SCANNER_INTERVAL_1S,
    SCANNER_INTERVAL_3S,
    SCANNER_INTERVAL_5S,
    SCANNER_INTERVAL_7S,
    SCANNER_INTERVAL_INF,
    SCANNER_INTERVAL_COUNT
} scanner_same_code_interval_t;

typedef enum {
    SCANNER_BAUD_9600 = 0,
    SCANNER_BAUD_115200,
    SCANNER_BAUD_COUNT
} scanner_baud_rate_t;

typedef enum {
    SCANNER_TERM_NONE = 0,
    SCANNER_TERM_CR,
    SCANNER_TERM_LF,
    SCANNER_TERM_CRLF
} scanner_terminator_t;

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

    /* Scanner settings */
    scanner_read_mode_t          read_mode;
    scanner_same_code_interval_t same_code_interval;
    uint8_t                      buzzer_level;   /* 0 = mute, 1 = low, 2 = medium, 3 = high */
    bool                         lighting_enabled;
    bool                         collimation_enabled;
    bool                         good_read_prompt_enabled;
    scanner_baud_rate_t          baud_rate;
    scanner_terminator_t         terminator;
    bool                         prefix_suffix_enabled;
    bool                         code_id_enabled;

    /* Kiosk settings */
    scanner_ui_style_t ui_style;
    uint32_t           result_hold_ms;            /* 0 = keep the result until the next scan */

    /* Settings screen sizing */
    float   screen_diag_in;       /* physical diagonal in inches, 0 = detect automatically */
    uint8_t settings_scale_pct;   /* user size choice: 85 (S), 100 (M), 120 (L), 140 (XL) */

    /* Called when a display setting changes (live) and when the settings screen closes. */
    scanner_config_cb_t on_style_changed;
    void               *user_data;
} scanner_config_ctx_t;

/* Fill ctx with defaults, then load SCANNER_CONFIG_FILE if it exists. */
void scanner_config_init(scanner_config_ctx_t *ctx, int serial_fd);
void scanner_config_set_serial_fd(scanner_config_ctx_t *ctx, int serial_fd);

/* Open the settings screen. Back returns to parent_scr. */
void scanner_config_open(scanner_config_ctx_t *ctx, lv_obj_t *parent_scr);
bool scanner_config_is_open(void);

/* Call from your scan handler. While settings are open, the code is shown as a
 * toast, so changes can be tested without leaving the screen. */
void scanner_config_notify_scan(const char *barcode);

/* Largest enabled Montserrat font that is <= px (or the smallest one enabled). */
const lv_font_t *scanner_config_get_font(uint8_t px);

/* px per dp for this display (physical size, see "Screen sizes" above).
 * Use it to size your own screens: px = dp * scanner_config_screen_scale(ctx). */
float scanner_config_screen_scale(const scanner_config_ctx_t *ctx);

/* Largest enabled font, up to want_px, that fits text inside max_w x max_h
 * (wrapping onto several lines if needed). Good for long barcodes. */
const lv_font_t *scanner_config_fit_font(const char *text, int32_t want_px, int32_t max_w, int32_t max_h);

/* Kept for older code: applies only the background and text colours to a screen. */
void scanner_config_apply_ui_style(scanner_config_ctx_t *ctx, lv_obj_t *target_scr);

bool scanner_config_save(const scanner_config_ctx_t *ctx, const char *path);
bool scanner_config_load(scanner_config_ctx_t *ctx, const char *path);

/* Send raw bytes to the scanner. */
bool scanner_send_raw_cmd(scanner_config_ctx_t *ctx, const uint8_t *cmd, size_t len, const char *desc);

/* Build a Zebra-SSI style PARAM_SEND frame, the format your checked GM69
 * commands use:
 *   [len] C6 04 08 00 [F2] [param] [value] [chk_hi] [chk_lo]
 * Set extended=true for parameters that need the F2 prefix.
 * Returns the frame length (9 or 10), or 0 if out_size is too small. */
size_t scanner_ssi_build_param(uint8_t param, uint8_t value, bool extended,
                               uint8_t *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* SCANNER_CONFIG_H */
