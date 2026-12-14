/*
 * scanner_config.c - Settings screen for the GM69 scanner and the YonuKiosk display (LVGL v9)
 *
 * Layout on a 3.5" 480x320 screen (7" and 10" screens show cards in 2-3 columns):
 *
 *   +--------------------------------------------------------------+
 *   | <  Settings                                    (o) Connected |  header
 *   +---------+----------------------------------------------------+
 *   |  Scan   |  READ MODE                                         |
 *   |  Sound  |  [ Trigger | Hold ]                                |  grouped cards,
 *   | Display |  [ Continuous | Auto-sense ]                        |  segmented controls,
 *   | System  |  Press the trigger once to read one code.          |  switches,
 *   |         |  DUPLICATE FILTER  [Off|1s|3s|5s|7s|Once]          |  toasts, confirm dialogs
 *   +---------+----------------------------------------------------+
 *
 * - Scanner changes are sent as soon as you tap. A toast confirms or shows the error,
 *   and the control goes back to its old value if sending fails.
 * - Display changes update a live preview and the kiosk screen behind it straight away.
 * - Settings are saved to SCANNER_CONFIG_FILE when you leave the screen.
 * - The settings screen keeps its own fixed colours, so a bad colour choice
 *   (e.g. black text on black) can never make it unreadable.
 */
#include "scanner_config.h"

#include <json-c/json.h>

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

/* LVGL 9.6 added lv_obj_set_scrollable()/lv_obj_set_clickable() and deprecated
 * lv_obj_add_flag()/lv_obj_remove_flag(). Use whichever this LVGL version has. */
#if LVGL_VERSION_MAJOR > 9 || (LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR >= 6)
#define obj_set_scrollable(o, en) lv_obj_set_scrollable((o), (en))
#define obj_set_clickable(o, en)  lv_obj_set_clickable((o), (en))
#define obj_set_hidden(o, en)     lv_obj_set_hidden((o), (en))
#else
static inline void obj_set_flag(lv_obj_t *o, lv_obj_flag_t f, bool en) {
    if (en) lv_obj_add_flag(o, f);
    else lv_obj_remove_flag(o, f);
}
#define obj_set_scrollable(o, en) obj_set_flag((o), LV_OBJ_FLAG_SCROLLABLE, (en))
#define obj_set_clickable(o, en)  obj_set_flag((o), LV_OBJ_FLAG_CLICKABLE, (en))
#define obj_set_hidden(o, en)     obj_set_flag((o), LV_OBJ_FLAG_HIDDEN, (en))
#endif

/* Turn off the theme's grey-out on disabled parts, so our own disabled colours
 * show as set. LVGL 9.2 greys out with a colour filter, 9.6 with recolor. */
static inline void no_grey_out(lv_obj_t *o, lv_style_selector_t sel) {
    lv_obj_set_style_color_filter_opa(o, LV_OPA_TRANSP, sel);
#if LVGL_VERSION_MAJOR > 9 || (LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR >= 6)
    lv_obj_set_style_recolor_opa(o, LV_OPA_TRANSP, sel);
#endif
}

/* =========================================================================
 *  Scanner settings
 *  Every command is a PARAM_SEND frame from the GM69 manual, Appendix 6,
 *  built by scanner_ssi_build_param(prefix, param, value). Each table entry
 *  below gives the manual's prefix + parameter byte and the value byte for
 *  each option, so adding a setting is one entry.
 * ========================================================================= */
#define FIELD(x) offsetof(scanner_config_ctx_t, x), sizeof(((scanner_config_ctx_t *)0)->x)

/* A setting chosen with a segmented control */
typedef struct {
    const char *title;               /* used in the toast, e.g. "Read mode" */
    uint8_t prefix, param;
    const uint8_t *values;           /* value byte sent for each option */
    const char *const *names;        /* option names for the toast */
    const char *const *map;          /* button labels (may contain "\n") */
    uint8_t count, rows;
    size_t field_off, field_size;    /* where the choice is stored in the context */
    void (*after)(void);             /* refresh dependent widgets, may be NULL */
    const uint8_t *prefixes;         /* optional per-option prefix (overrides prefix) */
    const uint8_t *params;           /* optional per-option parameter (overrides param) */
    bool store_value;                /* store the value byte instead of the option index */
} seg_setting_t;

/* An on/off setting */
typedef struct {
    const char *title;
    uint8_t prefix, param, on_value, off_value;
    size_t field_off, field_size;
    void (*after)(void);
} switch_setting_t;

static void after_mode(void);
static void after_interval(void);
static void after_lighting(void);
static void after_aimer(void);
static void after_mute(void);

/* --- Scan --- */
static const char *const MODE_MAP[] = { "Trigger", "Hold", "\n", "Continuous", "Auto-sense", "\n",
                                        "Touch screen", "" };
static const char *const MODE_NAMES[] = { "Trigger", "Hold", "Continuous", "Auto-sense", "Touch screen" };
static const uint8_t MODE_VAL[] = { 0x02, 0x00, 0x04, 0x09, 0x08 }; /* 08 = host mode */
static const char *const MODE_DESC[] = {
    "Press the trigger once to read one code.",
    "Keeps scanning while the trigger is held down.",
    "Always scanning. Best for hands-free kiosks.",
    "Starts scanning when something is held in front of it.",
    "Tap the kiosk screen to start scanning, tap again to stop. No button needed.",
};
static const seg_setting_t SET_MODE = { "Read mode", 0x00, 0x8A, MODE_VAL, MODE_NAMES, MODE_MAP, 5, 3,
                                        FIELD(read_mode), after_mode, NULL, NULL, false };

/* Duplicate filter: "0.5s" uses a different parameter (F3 03) than the quick options (F2 C9) */
static const char *const INTERVAL_MAP[] = { "Off", "0.5s", "1s", "3s", "\n", "5s", "7s", "Once", "" };
static const char *const INTERVAL_NAMES[] = { "Off", "0.5 s", "1 s", "3 s", "5 s", "7 s", "Once" };
static const uint8_t INTERVAL_PFX[] = { 0xF2, 0xF3, 0xF2, 0xF2, 0xF2, 0xF2, 0xF2 };
static const uint8_t INTERVAL_PRM[] = { 0xC9, 0x03, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9 };
static const uint8_t INTERVAL_VAL[] = { 0x00, 0x05, 0x01, 0x03, 0x05, 0x07, 0x09 };
static const seg_setting_t SET_INTERVAL = { "Duplicate filter", 0xF2, 0xC9, INTERVAL_VAL, INTERVAL_NAMES,
                                            INTERVAL_MAP, 7, 2, FIELD(same_code_interval), after_interval,
                                            INTERVAL_PFX, INTERVAL_PRM, false };

static const char *const TIMEOUT_MAP[] = { "3s", "5s", "10s", "20s", "Never", "" };
static const char *const TIMEOUT_NAMES[] = { "3 s", "5 s", "10 s", "20 s", "never" };
static const uint8_t TIMEOUT_VAL[] = { 0x03, 0x05, 0x0A, 0x0C, 0x00 };
static const seg_setting_t SET_TIMEOUT = { "Give up after", 0xF2, 0xFA, TIMEOUT_VAL, TIMEOUT_NAMES, TIMEOUT_MAP,
                                           5, 1, FIELD(scan_timeout_idx), NULL, NULL, NULL, false };

static const char *const BREAK_MAP[] = { "0s", "0.5s", "1s", "2s", "3s", "" };
static const char *const BREAK_NAMES[] = { "0 s", "0.5 s", "1 s", "2 s", "3 s" };
static const uint8_t BREAK_VAL[] = { 0, 5, 10, 20, 30 }; /* 0.1 s units, also the stored value */
static const seg_setting_t SET_BREAK = { "Pause between reads", 0x00, 0x89, BREAK_VAL, BREAK_NAMES, BREAK_MAP,
                                         5, 1, FIELD(break_time_ds), NULL, NULL, NULL, true };

/* Stored as the scanner's own value (1 high, 2 medium, 3 low); the manual's
 * "super high" (0) isn't offered and shows as High */
static const char *const SENS_MAP[] = { "High", "Medium", "Low", "" };
static const char *const SENS_NAMES[] = { "high", "medium", "low" };
static const uint8_t SENS_VAL[] = { 0x01, 0x02, 0x03 };
static const seg_setting_t SET_SENS = { "Sensitivity", 0xF2, 0x04, SENS_VAL, SENS_NAMES, SENS_MAP, 3, 1,
                                        FIELD(sensitivity), NULL, NULL, NULL, true };

static const char *const STABLE_MAP[] = { "0.3s", "0.5s", "1s", "" };
static const char *const STABLE_NAMES[] = { "0.3 s", "0.5 s", "1 s" };
static const uint8_t STABLE_VAL[] = { 0x03, 0x05, 0x0A };
static const seg_setting_t SET_STABLE = { "Wait before reading", 0xF3, 0x02, STABLE_VAL, STABLE_NAMES, STABLE_MAP,
                                          3, 1, FIELD(stable_time_idx), NULL, NULL, NULL, false };

static const switch_setting_t SW_1D  = { "1D barcodes", 0xF2, 0x11, 1, 0, FIELD(codes_1d), NULL };
static const switch_setting_t SW_QR  = { "QR Code", 0xF0, 0x25, 1, 0, FIELD(codes_qr), NULL };
static const switch_setting_t SW_DM  = { "Data Matrix", 0xF0, 0x24, 1, 0, FIELD(codes_datamatrix), NULL };
static const switch_setting_t SW_PDF = { "PDF417", 0x00, 0x0F, 1, 0, FIELD(codes_pdf417), NULL };

/* --- Lights: Auto / On / Off, like a camera flash --- */
static const char *const LIGHT_MAP[] = { "Auto", "On", "Off", "" };
static const char *const LIGHT_NAMES[] = { "auto", "always on", "off" };
static const uint8_t LIGHT_VAL[] = { 0x00, 0x01, 0x02 };
static const seg_setting_t SET_LIGHTING = { "Illumination", 0xF2, 0x02, LIGHT_VAL, LIGHT_NAMES, LIGHT_MAP, 3, 1,
                                            FIELD(lighting_mode), after_lighting, NULL, NULL, false };
static const seg_setting_t SET_AIMER = { "Aiming light", 0xF2, 0x03, LIGHT_VAL, LIGHT_NAMES, LIGHT_MAP, 3, 1,
                                         FIELD(aimer_mode), after_aimer, NULL, NULL, false };
static const char *const ILLUM_DESC[] = {
    "Lights the code only while reading. Saves power.",
    "Always lit. Helps in dark places, uses more power.",
    "Never lit. Use only with bright, even lighting.",
};
static const char *const AIMER_DESC[] = {
    "Shows the red aiming line only while reading.",
    "Red aiming line always visible, so people know where to hold the code.",
    "No aiming line.",
};
static const switch_setting_t SW_BLINK = { "Blink aiming light", 0xF2, 0xB8, 0x00, 0x01, FIELD(aimer_blink), NULL };
static const switch_setting_t SW_LED   = { "Good-read light", 0xF2, 0x0B, 0x01, 0x00, FIELD(good_read_led), NULL };

/* --- Sound --- */
static const char *const BEEP_MAP[] = { "Low", "Medium", "High", "" };
static const char *const BEEP_NAMES[] = { "low", "medium", "high" };
static const uint8_t BEEP_VAL[] = { 0x02, 0x01, 0x00 };
/* stored as buzzer_level 1..3; the callback maps index <-> level */
static const switch_setting_t SW_GOODBEEP = { "Beep on good read", 0x00, 0x38, 1, 0, FIELD(good_read_prompt_enabled), NULL };
static const switch_setting_t SW_STARTUP  = { "Beep at power-on", 0xF2, 0x0D, 1, 0, FIELD(startup_beep), NULL };
/* Silent mode (manual 6.2.2 "Close all prompts"): 01 = all sounds off, 00 = normal */
static const switch_setting_t SW_MUTE     = { "Mute all sounds", 0xF2, 0x0C, 1, 0, FIELD(muted), after_mute };

/* --- System --- */
static const char *const BAUD_NAMES[] = { "9600", "19200", "38400", "57600", "115200" };
static const uint8_t BAUD_VAL[] = { 0x06, 0x07, 0x08, 0x09, 0x0A };
static const switch_setting_t SW_SETUPCODES = { "Setup barcodes", 0x00, 0xEC, 1, 0, FIELD(setup_codes_enabled), NULL };

#define SAVER_OPT_COUNT 4
static const char *const SAVER_MAP[] = { "1 min", "5 min", "10 min", "30 min", "" };
static const uint32_t SAVER_MIN[SAVER_OPT_COUNT] = { 1, 5, 10, 30 };

#define HOLD_OPT_COUNT 4
static const char *const HOLD_MAP[] = { "2 s", "4 s", "8 s", "Keep", "" };
static const uint32_t HOLD_MS[HOLD_OPT_COUNT] = { 2000, 4000, 8000, 0 };

typedef struct {
    const char *name;
    uint32_t bg, surface, accent, text;
} ui_theme_t;

static const ui_theme_t THEMES[] = {
    { "Mocha",    0x1E1E2E, 0x2A2B3D, 0x89B4FA, 0xCDD6F4 },
    { "Midnight", 0x000000, 0x111827, 0x22D3EE, 0xF8FAFC },
    { "Ocean",    0x0F172A, 0x1E293B, 0x38BDF8, 0xE2E8F0 },
    { "Forest",   0x0C1A13, 0x163326, 0x4ADE80, 0xE7F5EC },
    { "Sunset",   0x2B1B24, 0x3D2431, 0xFB923C, 0xFDECE2 },
    { "Paper",    0xF5F5F4, 0xFFFFFF, 0x2563EB, 0x1C1917 },
};
#define THEME_COUNT ((int)(sizeof(THEMES) / sizeof(THEMES[0])))

static const uint32_t PALETTE[] = {
    0x000000, 0x1E1E2E, 0x313244, 0x6C7086, 0xBAC2DE, 0xFFFFFF,
    0xF38BA8, 0xFAB387, 0xF9E2AF, 0xA6E3A1, 0x94E2D5, 0x89DCEB,
    0x89B4FA, 0xB4BEFE, 0xCBA6F7, 0xF5C2E7, 0x74C7EC, 0xEBA0AC,
    0x0F172A, 0x14532D,
};
#define PALETTE_COUNT ((int)(sizeof(PALETTE) / sizeof(PALETTE[0])))

/* =========================================================================
 *  Settings-screen colours: derived from the kiosk theme (see theme_apply()),
 *  with a readability check so a bad colour choice can't make the menu unreadable.
 * ========================================================================= */
static uint32_t c_bg = 0x11111B, c_panel = 0x181825, c_card = 0x1E1E2E, c_card_hi = 0x313244,
                c_border = 0x45475A, c_text = 0xCDD6F4, c_subtext = 0xA6ADC8, c_muted = 0x6C7086,
                c_accent = 0x89B4FA, c_on_accent = 0x11111B, c_ok = 0xA6E3A1, c_warn = 0xF9E2AF,
                c_err = 0xF38BA8;
#define C_BG        c_bg
#define C_PANEL     c_panel
#define C_CARD      c_card
#define C_CARD_HI   c_card_hi
#define C_BORDER    c_border
#define C_TEXT      c_text
#define C_SUBTEXT   c_subtext
#define C_MUTED     c_muted
#define C_ACCENT    c_accent
#define C_ON_ACCENT c_on_accent
#define C_OK        c_ok
#define C_WARN      c_warn
#define C_ERR       c_err

/* =========================================================================
 *  Fonts: every enabled Montserrat size is found at compile time
 * ========================================================================= */
typedef struct {
    uint8_t          px;
    const lv_font_t *font;
} font_entry_t;

static const font_entry_t FONTS[] = {
#if LV_FONT_MONTSERRAT_8
    { 8, &lv_font_montserrat_8 },
#endif
#if LV_FONT_MONTSERRAT_10
    { 10, &lv_font_montserrat_10 },
#endif
#if LV_FONT_MONTSERRAT_12
    { 12, &lv_font_montserrat_12 },
#endif
#if LV_FONT_MONTSERRAT_14
    { 14, &lv_font_montserrat_14 },
#endif
#if LV_FONT_MONTSERRAT_16
    { 16, &lv_font_montserrat_16 },
#endif
#if LV_FONT_MONTSERRAT_18
    { 18, &lv_font_montserrat_18 },
#endif
#if LV_FONT_MONTSERRAT_20
    { 20, &lv_font_montserrat_20 },
#endif
#if LV_FONT_MONTSERRAT_22
    { 22, &lv_font_montserrat_22 },
#endif
#if LV_FONT_MONTSERRAT_24
    { 24, &lv_font_montserrat_24 },
#endif
#if LV_FONT_MONTSERRAT_26
    { 26, &lv_font_montserrat_26 },
#endif
#if LV_FONT_MONTSERRAT_28
    { 28, &lv_font_montserrat_28 },
#endif
#if LV_FONT_MONTSERRAT_30
    { 30, &lv_font_montserrat_30 },
#endif
#if LV_FONT_MONTSERRAT_32
    { 32, &lv_font_montserrat_32 },
#endif
#if LV_FONT_MONTSERRAT_36
    { 36, &lv_font_montserrat_36 },
#endif
#if LV_FONT_MONTSERRAT_40
    { 40, &lv_font_montserrat_40 },
#endif
#if LV_FONT_MONTSERRAT_44
    { 44, &lv_font_montserrat_44 },
#endif
#if LV_FONT_MONTSERRAT_48
    { 48, &lv_font_montserrat_48 },
#endif
    { 0, NULL } /* end marker */
};
#define FONT_COUNT ((int)(sizeof(FONTS) / sizeof(FONTS[0])) - 1)

/* Largest enabled font size, for the "enable bigger fonts" warning */
static uint8_t largest_font_px(void) {
    return FONT_COUNT > 0 ? FONTS[FONT_COUNT - 1].px : 14;
}

const lv_font_t *scanner_config_get_font(uint8_t px) {
    if (FONT_COUNT == 0) return LV_FONT_DEFAULT;
    const lv_font_t *best = FONTS[0].font;
    for (int i = 0; i < FONT_COUNT; i++) {
        if (FONTS[i].px <= px) best = FONTS[i].font;
    }
    return best;
}

/* Kiosk text-size choices, in dp, so a choice looks the same on every screen.
 * The kiosk shrinks long codes to fit, so big sizes are safe. */
#define SIZE_OPT_COUNT 8
static const uint8_t SIZE_DP[SIZE_OPT_COUNT] = { 0, 20, 24, 32, 40, 48, 64, 80 }; /* 0 = Auto: as big as fits */
static const char *const SIZE_MAP[] = { "Auto", "20", "24", "32", "\n", "40", "48", "64", "80", "" };

static int size_index_for_dp(uint8_t dp) {
    int best = 0;
    for (int i = 0; i < SIZE_OPT_COUNT; i++) {
        if (SIZE_DP[i] <= dp) best = i;
    }
    return best;
}

const lv_font_t *scanner_config_fit_font(const char *text, int32_t want_px, int32_t max_w, int32_t max_h) {
    if (FONT_COUNT == 0) return LV_FONT_DEFAULT;
    if (!text) text = "";
    const lv_font_t *fallback = FONTS[0].font;
    for (int i = FONT_COUNT - 1; i >= 0; i--) { /* biggest first */
        if (FONTS[i].px > want_px) continue;
        lv_point_t sz;
        lv_text_get_size(&sz, text, FONTS[i].font, 0, 0, max_w, LV_TEXT_FLAG_NONE);
        if (sz.x <= max_w && sz.y <= max_h) return FONTS[i].font;
    }
    return fallback;
}

/* =========================================================================
 *  State
 * ========================================================================= */
typedef enum {
    COLOR_BG = 0,
    COLOR_SURFACE,
    COLOR_ACCENT,
    COLOR_TEXT,
    COLOR_TARGET_COUNT
} color_target_t;

static const char *const COLOR_NAMES[COLOR_TARGET_COUNT] = { "Background", "Card", "Accent", "Text" };
static const char *const COLOR_HINTS[COLOR_TARGET_COUNT] = {
    "Behind everything", "Behind the scanned code", "Card border and highlights", "Code and labels"
};

typedef enum {
    CONFIRM_FACTORY_RESET = 0,
    CONFIRM_BAUD,
    CONFIRM_DISPLAY_DEFAULTS
} confirm_action_t;

static scanner_config_ctx_t *s_ctx = NULL;
static lv_obj_t *s_cfg_scr = NULL;
static lv_obj_t *s_return_scr = NULL;
static lv_obj_t *s_tabview = NULL;
static bool s_dirty = false;

/* Sizes are in dp (density-independent pixels): 1 dp = 1 px at 160 dpi, about 0.16 mm.
 * SC(48) is about 7.5 mm on any screen, the minimum comfortable touch target. */
static float s_scale = 1.0f;
#define SC(v) ((int32_t)((v) * s_scale + 0.5f))
static int s_cols = 1;          /* card columns per page: 1 on small screens, 2-3 on wide ones */
static int32_t s_content_w = 0; /* page width available for columns, px */

#define SCALE_OPT_COUNT 5
static const char *const SCALE_MAP[] = { "S", "M", "L", "XL", "XXL", "" };
static const uint8_t SCALE_PCT[SCALE_OPT_COUNT] = { 85, 100, 120, 140, 170 };
static const lv_font_t *s_font_small;
static const lv_font_t *s_font_body;
static const lv_font_t *s_font_title;

/* Widgets that need refreshing after a change */
static lv_obj_t *s_header_led;
static lv_obj_t *s_header_status;
static lv_obj_t *s_header_spin;
static lv_obj_t *s_lbl_mode_desc;
static lv_obj_t *s_lbl_interval_desc;
static lv_obj_t *s_seg_mode;
static lv_obj_t *s_seg_interval;
static lv_obj_t *s_seg_beep;
static lv_obj_t *s_lbl_baud_val;   /* "9600" on the Baud rate row */
static lv_obj_t *s_baud_dlg = NULL; /* baud rate picker */
static lv_obj_t *s_lbl_conn_sub;
static lv_obj_t *s_preview_bg;
static lv_obj_t *s_preview_card;
static lv_obj_t *s_preview_hint;
static lv_obj_t *s_preview_code;
static lv_obj_t *s_disp_scroller; /* scrolling part of the Display tab, under the pinned preview */
static lv_obj_t *s_swatch[COLOR_TARGET_COUNT];
static lv_obj_t *s_swatch_lbl[COLOR_TARGET_COUNT];
static lv_obj_t *s_theme_chip[THEME_COUNT];

/* Overlays (on lv_layer_top) */
static lv_obj_t *s_toast = NULL;
static lv_obj_t *s_confirm = NULL;
static confirm_action_t s_confirm_action;
static int s_confirm_arg;

/* Colour picker */
static lv_obj_t *s_picker = NULL;
static lv_obj_t *s_pin = NULL;   /* PIN pad overlay */
static lv_obj_t *s_picker_preview;
static lv_obj_t *s_picker_hex_lbl;
static lv_obj_t *s_sl_h, *s_sl_s, *s_sl_v;
static lv_obj_t *s_pal_btn[PALETTE_COUNT];
static lv_obj_t *s_picker_pal_view, *s_picker_hsv_view;
static color_target_t s_picker_target;
static uint32_t s_picker_hex;

static void build_screen(int active_tab);
static void reset_widget_refs(void);
static void style_setup(void);
static void change_pin_btn_cb(lv_event_t *e);
static void open_settings_now(void);
static float raw_screen_scale(const scanner_config_ctx_t *ctx);

/* =========================================================================
 *  Small helpers
 * ========================================================================= */
static uint32_t color_to_hex(lv_color_t c) {
    return ((uint32_t)c.red << 16) | ((uint32_t)c.green << 8) | (uint32_t)c.blue;
}

/* Dark or light text, whichever is easier to read on bg_hex */
static uint32_t contrast_text(uint32_t bg_hex) {
    uint32_t r = (bg_hex >> 16) & 0xFF, g = (bg_hex >> 8) & 0xFF, b = bg_hex & 0xFF;
    return ((r * 299 + g * 587 + b * 114) / 1000 > 150) ? 0x11111B : 0xF8FAFC;
}

static uint32_t *color_field(color_target_t t) {
    switch (t) {
        case COLOR_BG:      return &s_ctx->ui_style.bg_color_hex;
        case COLOR_SURFACE: return &s_ctx->ui_style.surface_color_hex;
        case COLOR_ACCENT:  return &s_ctx->ui_style.accent_color_hex;
        case COLOR_TEXT:
        default:            return &s_ctx->ui_style.text_color_hex;
    }
}

static void notify_style_changed(void) {
    s_dirty = true;
    if (s_ctx && s_ctx->on_style_changed) s_ctx->on_style_changed(s_ctx);
}

/* Transparent container with no padding or border, used for layout */
static lv_obj_t *make_plain(lv_obj_t *parent) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    obj_set_scrollable(o, false);
    obj_set_clickable(o, false);
    return o;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *txt, const lv_font_t *font, uint32_t color) {
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *txt, uint32_t bg, uint32_t fg,
                             lv_event_cb_t cb, void *user_data) {
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_height(btn, SC(48));
    lv_obj_set_style_min_width(btn, SC(56), 0);
    lv_obj_set_style_radius(btn, SC(12), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(C_BORDER), LV_STATE_DISABLED);
    lv_obj_set_style_text_color(btn, lv_color_hex(fg), 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(C_MUTED), LV_STATE_DISABLED);
    no_grey_out(btn, LV_STATE_DISABLED); /* no theme grey-out */
    lv_obj_set_style_bg_opa(btn, LV_OPA_50, LV_STATE_DISABLED);
    lv_obj_set_style_pad_hor(btn, SC(18), 0);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, s_font_body, 0);
    lv_obj_center(l);
    return btn;
}

/* Small coloured tag such as "NOT SET UP" */
static lv_obj_t *make_badge(lv_obj_t *parent, const char *txt, uint32_t color) {
    lv_obj_t *b = make_plain(parent);
    lv_obj_set_style_bg_opa(b, LV_OPA_20, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(b, SC(8), 0);
    lv_obj_set_style_pad_ver(b, SC(2), 0);
    make_label(b, txt, s_font_small, color);
    return b;
}

/* =========================================================================
 *  Toasts (short messages at the bottom of the screen)
 * ========================================================================= */
typedef enum { TOAST_OK, TOAST_INFO, TOAST_WARN, TOAST_ERR } toast_kind_t;

static void toast_deleted_cb(lv_event_t *e) {
    if (lv_event_get_target_obj(e) == s_toast) s_toast = NULL;
}

/* Two separate exec callbacks, so the fade-in and fade-out animations don't replace each other */
static void toast_fade_in_exec(void *obj, int32_t v) {
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}
static void toast_fade_out_exec(void *obj, int32_t v) {
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}
static void toast_fade_out_done(lv_anim_t *a) {
    lv_obj_delete_async((lv_obj_t *)lv_anim_get_user_data(a));
}

static void toast_show(toast_kind_t kind, const char *fmt, ...) {
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (s_toast) {
        lv_obj_delete(s_toast);
        s_toast = NULL;
    }

    const uint32_t colors[] = { C_OK, C_ACCENT, C_WARN, C_ERR }; /* theme-dependent */
    static const char *const icons[] = { LV_SYMBOL_OK, LV_SYMBOL_BELL, LV_SYMBOL_WARNING, LV_SYMBOL_CLOSE };

    s_toast = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_toast);
    lv_obj_set_size(s_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_toast, lv_pct(90), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_toast, lv_color_hex(C_CARD_HI), 0);
    lv_obj_set_style_border_side(s_toast, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(s_toast, SC(4), 0);
    lv_obj_set_style_border_color(s_toast, lv_color_hex(colors[kind]), 0);
    lv_obj_set_style_radius(s_toast, SC(10), 0);
    lv_obj_set_style_shadow_width(s_toast, SC(16), 0);
    lv_obj_set_style_shadow_opa(s_toast, LV_OPA_50, 0);
    lv_obj_set_style_shadow_color(s_toast, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_hor(s_toast, SC(16), 0);
    lv_obj_set_style_pad_ver(s_toast, SC(12), 0);
    lv_obj_set_style_pad_column(s_toast, SC(10), 0);
    lv_obj_set_flex_flow(s_toast, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_toast, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    obj_set_clickable(s_toast, false);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -SC(16));

    make_label(s_toast, icons[kind], s_font_body, colors[kind]);
    lv_obj_t *l = make_label(s_toast, buf, s_font_body, C_TEXT);
    /* Too long for one line on this screen: wrap onto a second line instead of cutting it off */
    lv_display_t *td = lv_display_get_default();
    int32_t tw = td ? lv_display_get_horizontal_resolution(td) : 480;
    lv_point_t icon_sz, text_sz;
    lv_text_get_size(&icon_sz, icons[kind], s_font_body, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&text_sz, buf, s_font_body, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t avail = tw * 9 / 10 - 2 * SC(16) - SC(4) - SC(10) - icon_sz.x;
    if (text_sz.x > avail && avail > 0) {
        lv_obj_set_width(l, avail);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    }

    lv_obj_add_event_cb(s_toast, toast_deleted_cb, LV_EVENT_DELETE, NULL);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_toast);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&a, 150);
    lv_anim_set_exec_cb(&a, toast_fade_in_exec);
    lv_anim_start(&a);

    lv_anim_init(&a);
    lv_anim_set_var(&a, s_toast);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_duration(&a, 300);
    lv_anim_set_delay(&a, kind == TOAST_ERR ? 2800 : 1800);
    lv_anim_set_early_apply(&a, false);
    lv_anim_set_user_data(&a, s_toast);
    lv_anim_set_exec_cb(&a, toast_fade_out_exec);
    lv_anim_set_completed_cb(&a, toast_fade_out_done);
    lv_anim_start(&a);
}

/* =========================================================================
 *  Serial
 * ========================================================================= */
static void apply_host_baud_rate(int fd, scanner_baud_rate_t baud) {
    if (fd < 0) return;
    struct termios tty;
    if (tcgetattr(fd, &tty) != 0) return;
    static const speed_t SPEEDS[SCANNER_BAUD_COUNT] = { B9600, B19200, B38400, B57600, B115200 };
    speed_t speed = (baud < SCANNER_BAUD_COUNT) ? SPEEDS[baud] : B9600;
    cfsetispeed(&tty, speed);
    cfsetospeed(&tty, speed);
    tcsetattr(fd, TCSANOW, &tty);
}

/* The scanner only sends binary replies (ACK/NAK, values) right after we send it
 * something. Only then may the serial filter hold bytes back while a reply is
 * incomplete; the rest of the time barcode bytes pass straight through. */
static uint32_t s_expect_tick = 0;
static uint32_t s_local_seq = 0;   /* counts setting changes made in this app */
static bool s_expect_any = false;
static void expect_reply(void) {
    s_expect_tick = lv_tick_get();
    s_expect_any = true;
}
static bool expecting_reply(void) {
    return s_expect_any && lv_tick_elaps(s_expect_tick) < 1500;
}

bool scanner_send_raw_cmd(scanner_config_ctx_t *ctx, const uint8_t *cmd, size_t len, const char *desc) {
    if (!ctx || ctx->serial_fd < 0 || !cmd || len == 0) {
        if (s_cfg_scr) toast_show(TOAST_ERR, "Scanner not connected");
        return false;
    }
    expect_reply();
    ssize_t written = write(ctx->serial_fd, cmd, len);
    tcdrain(ctx->serial_fd);
    usleep(30000);
    if (written != (ssize_t)len) {
        if (s_cfg_scr) toast_show(TOAST_ERR, "Send failed: %s", desc ? desc : "command");
        return false;
    }
    return true;
}

/* Send a command and show the result as a toast. Returns true if the scanner got it. */
/* Send one PARAM_SEND command and show the result as a toast.
 * Returns true if the scanner got it. */
static bool send_param(uint8_t prefix, uint8_t param, uint8_t value, const char *fmt, ...) {
    char desc[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(desc, sizeof(desc), fmt, ap);
    va_end(ap);

    s_local_seq++; /* a check already under way must not undo this change */
    if (!s_ctx || s_ctx->serial_fd < 0) {
        /* Unplugged: the app's setting still changes, and goes to the scanner when it connects */
        s_dirty = true;
        toast_show(TOAST_OK, "%s. Sent when the scanner connects", desc);
        return true;
    }
    uint8_t frame[12];
    size_t n = scanner_ssi_build_param(prefix, param, value, frame, sizeof(frame));
    if (!scanner_send_raw_cmd(s_ctx, frame, n, desc)) return false;
    s_dirty = true;
    toast_show(TOAST_OK, "%s", desc);
    return true;
}

size_t scanner_ssi_build_param(uint8_t prefix, uint8_t param, uint8_t value, uint8_t *out, size_t out_size) {
    size_t n = prefix ? 10 : 9;
    if (!out || out_size < n) return 0;
    size_t i = 0;
    out[i++] = (uint8_t)(n - 2); /* length byte: everything except the 2-byte checksum */
    out[i++] = 0xC6;             /* opcode: PARAM_SEND */
    out[i++] = 0x04;             /* message source: host */
    out[i++] = 0x08;             /* status: permanent change */
    out[i++] = 0x00;             /* beep code: none */
    if (prefix) out[i++] = prefix; /* extended parameter page: F0..F3 */
    out[i++] = param;
    out[i++] = value;
    uint16_t sum = 0;
    for (size_t k = 0; k < i; k++) sum = (uint16_t)(sum + out[k]);
    uint16_t chk = (uint16_t)(0x10000u - sum);
    out[i++] = (uint8_t)(chk >> 8);
    out[i++] = (uint8_t)(chk & 0xFF);
    return i;
}


/* =========================================================================
 *  Keeping the scanner and this app on the same settings
 *  A check asks the scanner for its values (SSI PARAM_REQUEST).
 *  - When the scanner connects, the app's settings win: only the ones that
 *    differ are sent (this also sends what was changed while it was unplugged).
 *  - While it stays connected, the scanner wins: a value changed on the scanner
 *    (a setup barcode was scanned) is copied into the app and shown in Settings.
 *    The scanner doesn't say when it reads a setup barcode, so the app asks:
 *    every few seconds while Settings is open, when it opens, when a status chip
 *    is tapped and every few minutes from the kiosk.
 *  A scanner that never answers a read gets every setting sent once, when it connects.
 * ========================================================================= */
static const seg_setting_t *const ALL_SEGS[] = {
    &SET_MODE, &SET_INTERVAL, &SET_TIMEOUT, &SET_BREAK, &SET_SENS, &SET_STABLE, &SET_LIGHTING, &SET_AIMER
};
static const switch_setting_t *const ALL_SWITCHES[] = {
    &SW_1D, &SW_QR, &SW_DM, &SW_PDF, &SW_BLINK, &SW_LED, &SW_GOODBEEP, &SW_STARTUP, &SW_MUTE, &SW_SETUPCODES
};
#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* Parameters to ask for, as [prefix] param. F3 03 comes before F2 C9 so the quick
 * duplicate-filter value wins when the scanner reports both. */
static const uint8_t SYNC_REQ_1[] = { 0x8A, 0xF3, 0x03, 0xF2, 0xC9, 0xF2, 0xFA, 0x89, 0xF2, 0x04,
                                      0xF3, 0x02, 0xF2, 0x11, 0xF0, 0x25, 0xF0, 0x24, 0x0F };
static const uint8_t SYNC_REQ_2[] = { 0xF2, 0x02, 0xF2, 0x03, 0xF2, 0xB8, 0xF2, 0x0B, 0x8C, 0x38,
                                      0xF2, 0x0D, 0xF2, 0x0C, 0x9C, 0xEC };

typedef enum { SYNC_IDLE, SYNC_WAITING, SYNC_DONE, SYNC_FAILED } sync_state_t;
static sync_state_t s_sync = SYNC_IDLE;
static lv_timer_t *s_sync_timeout = NULL;
static lv_timer_t *s_sync_refresh = NULL;
static int s_sync_values = 0;            /* values received in this round */
static uint32_t s_last_rx_tick = 0;       /* when the scanner last sent anything */
static bool s_ever_replied = false;       /* has it ever answered a request (ACK or values)? */
static bool s_probe_pending = false;      /* "are you there?" request sent, waiting */
static uint32_t s_probe_tick = 0;
static bool s_quiet_log = false;          /* don't print probe traffic */
static scanner_link_t s_link = SCANNER_LINK_OK;
static uint8_t s_rx_acc[96];              /* bytes held back between filter calls */
static size_t s_rx_acc_len = 0;
static uint32_t s_rx_acc_tick = 0;

static void update_conn_labels(void);

/* Values the scanner reported in the current check, by [prefix page][param]; -1 = not reported */
static int16_t s_rep[5][256];
static bool s_check_on_connect = false;    /* this check started because the scanner (re)connected */
static bool s_collecting = false;          /* a check is gathering the scanner's values (several frames) */
static int s_push_list[32];                /* settings (index into the wanted list) still to send */
static int s_push_n = 0, s_push_i = 0, s_push_sent = 0;
static lv_timer_t *s_push_timer = NULL;
static uint32_t s_last_push_tick = 0;      /* when a correction was last sent */
static bool s_any_pushed = false;
static bool s_auto_paused = false;         /* scanner kept dropping off right after corrections: stop correcting */
static int s_drop_streak = 0;              /* connects in a row that ended right after a correction */
static bool s_sent_all_once = false;       /* "send everything" (no answer to reads) is done once per run */
static bool s_quiet_check = false;         /* background check from Settings: no spinner, no log lines */
static uint32_t s_check_seq = 0;           /* s_local_seq when the current check started */
static lv_timer_t *s_adopt_redraw = NULL;  /* redraw Settings after values came from the scanner */
static int rep_page(uint8_t prefix) { return prefix == 0 ? 0 : (prefix >= 0xF0 && prefix <= 0xF3) ? prefix - 0xF0 + 1 : -1; }

static void log_bytes(const char *what, const uint8_t *b, size_t n) {
    if (s_quiet_log || (s_quiet_check && s_collecting)) return;
    SCANNER_LOG("[scanner] %s:", what);
    for (size_t i = 0; i < n; i++) SCANNER_LOG(" %02X", b[i]);
    SCANNER_LOG("\n");
    LV_UNUSED(what); LV_UNUSED(b); LV_UNUSED(n);
}

static bool ssi_checksum_ok(const uint8_t *f, size_t n) {
    uint16_t sum = 0;
    for (size_t i = 0; i < n - 2; i++) sum = (uint16_t)(sum + f[i]);
    uint16_t chk = (uint16_t)(0x10000u - sum);
    return f[n - 2] == (uint8_t)(chk >> 8) && f[n - 1] == (uint8_t)(chk & 0xFF);
}

/* One setting as the scanner should have it */
typedef struct {
    uint8_t prefix, param, value;
    const char *title;
    const seg_setting_t *seg;     /* where it comes from, to tell whether a reported value is understood */
    const switch_setting_t *sw;
} wanted_t;

static int field_get_in(const scanner_config_ctx_t *ctx, size_t off, size_t size) {
    const uint8_t *p = (const uint8_t *)ctx + off;
    if (size == 1) return *p;
    if (size == sizeof(int)) { int v; memcpy(&v, p, sizeof(v)); return v; }
    return 0;
}

/* Every scanner setting the app controls, with the value the app wants */
static int build_wanted(const scanner_config_ctx_t *ctx, wanted_t *w, int cap) {
    int n = 0;
    for (int i = 0; i < ARRAY_LEN(ALL_SEGS) && n < cap; i++) {
        const seg_setting_t *st = ALL_SEGS[i];
        int v = field_get_in(ctx, st->field_off, st->field_size);
        int o = 0;
        if (st->store_value) { /* nearest option (the stored value is the byte itself) */
            for (int k = 1; k < st->count; k++) if (abs(st->values[k] - v) < abs(st->values[o] - v)) o = k;
        } else if (v >= 0 && v < st->count) {
            o = v;
        }
        w[n++] = (wanted_t){ st->prefixes ? st->prefixes[o] : st->prefix, st->params ? st->params[o] : st->param,
                             st->values[o], st->title, st, NULL };
    }
    for (int i = 0; i < ARRAY_LEN(ALL_SWITCHES) && n < cap; i++) {
        const switch_setting_t *sw = ALL_SWITCHES[i];
        bool on = field_get_in(ctx, sw->field_off, sw->field_size) != 0;
        w[n++] = (wanted_t){ sw->prefix, sw->param, on ? sw->on_value : sw->off_value, sw->title, NULL, sw };
    }
    if (n < cap) {
        uint8_t lvl = (ctx->buzzer_level >= 1 && ctx->buzzer_level <= 3) ? ctx->buzzer_level : 3;
        w[n++] = (wanted_t){ 0x00, 0x8C, BEEP_VAL[lvl - 1], "Beep volume", NULL, NULL };
    }
    /* Baud rate is left out on purpose: changing it restarts the scanner's port */
    return n;
}

/* Does the reported value mean something this app knows for that setting? If not,
 * the parameter probably means something else on this scanner's firmware, so the
 * automatic check leaves it alone. */
static bool rep_understood(const wanted_t *w, int v) {
    if (w->sw) return v == w->sw->on_value || v == w->sw->off_value;
    if (w->seg) {
        const seg_setting_t *st = w->seg;
        for (int o = 0; o < st->count; o++) {
            uint8_t pf = st->prefixes ? st->prefixes[o] : st->prefix;
            uint8_t pm = st->params ? st->params[o] : st->param;
            if (pf == w->prefix && pm == w->param && (st->store_value || st->values[o] == v)) return true;
        }
        return false;
    }
    if (w->param == 0x8C) return v >= 0 && v <= 2;
    return true;
}

static uint16_t s_run_skip[8];   /* skipped until the app restarts */
static int s_run_skip_n = 0;

static int key_find(const uint16_t *list, int n, uint16_t key) {
    for (int i = 0; i < n && i < 8; i++) if (list[i] == key) return i;
    return -1;
}
static void key_remove(uint16_t *list, uint8_t *n, uint16_t key) {
    int i = key_find(list, *n, key);
    if (i < 0) return;
    list[i] = list[*n - 1];
    (*n)--;
}
static bool auto_skipped(const scanner_config_ctx_t *ctx, uint8_t prefix, uint8_t param) {
    uint16_t key = (uint16_t)((prefix << 8) | param);
    return key_find(ctx->auto_skip, ctx->auto_skip_n, key) >= 0 || key_find(s_run_skip, s_run_skip_n, key) >= 0;
}

static uint8_t s_last_sent_prefix, s_last_sent_param;
static const char *s_last_sent_title = "";

/* Send the queued settings one at a time, 1.5 s apart, so that if the scanner drops
 * off we know which setting did it */
static void push_tick(lv_timer_t *t) {
    LV_UNUSED(t);
    if (!s_ctx || s_ctx->serial_fd < 0 || s_push_i >= s_push_n) {
        lv_timer_delete(s_push_timer);
        s_push_timer = NULL;
        if (s_push_sent > 0) {
            SCANNER_LOG("[scanner] %d setting%s put back to this app's values\n", s_push_sent, s_push_sent == 1 ? "" : "s");
            if (s_cfg_scr) toast_show(TOAST_OK, "Scanner set back to these settings (%d changed)", s_push_sent);
        }
        return;
    }
    wanted_t w[32];
    build_wanted(s_ctx, w, 32); /* the current values, in case one was changed meanwhile */
    const wanted_t *it = &w[s_push_list[s_push_i++]];
    uint8_t frame[12];
    size_t n = scanner_ssi_build_param(it->prefix, it->param, it->value, frame, sizeof(frame));
    SCANNER_LOG("[scanner] set back: %s\n", it->title);
    s_last_sent_prefix = it->prefix;
    s_last_sent_param = it->param;
    s_last_sent_title = it->title;
    if (scanner_send_raw_cmd(s_ctx, frame, n, it->title)) {
        s_push_sent++;
        s_any_pushed = true;
        s_last_push_tick = lv_tick_get();
    }
}

/* Queue the settings that differ from what the scanner reported (or all of them) */
static void push_differences(bool all) {
    if (s_auto_paused) return;
    wanted_t w[32];
    int n = build_wanted(s_ctx, w, 32);
    s_push_n = s_push_i = s_push_sent = 0;
    for (int i = 0; i < n; i++) {
        if (auto_skipped(s_ctx, w[i].prefix, w[i].param)) continue; /* made the scanner drop off before */
        int pg = rep_page(w[i].prefix);
        int v = pg < 0 ? -1 : s_rep[pg][w[i].param];
        uint16_t key = (uint16_t)((w[i].prefix << 8) | w[i].param);
        if (v == (int16_t)w[i].value && key_find(s_ctx->auto_suspect, s_ctx->auto_suspect_n, key) >= 0) {
            key_remove(s_ctx->auto_suspect, &s_ctx->auto_suspect_n, key); /* it took it and stayed: fine */
            scanner_config_save(s_ctx, SCANNER_CONFIG_FILE);
        }
        if (!all && v >= 0 && !rep_understood(&w[i], v)) {
            SCANNER_LOG("[scanner] leaving \"%s\" alone: the scanner reports %02X, which this app doesn't know\n",
                    w[i].title, v);
            continue;
        }
        if (all || v != (int16_t)w[i].value) s_push_list[s_push_n++] = i;
    }
    if (s_push_n == 0) { s_drop_streak = 0; return; } /* scanner matches: no loop */
    if (!s_push_timer) {
        s_push_timer = lv_timer_create(push_tick, 1500, NULL);
        lv_timer_ready(s_push_timer); /* first one now */
    }
}

static void field_set(size_t off, size_t size, int v);

static void adopt_redraw_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    s_adopt_redraw = NULL;
    if (!s_cfg_scr) return;
    if (s_picker || s_confirm || s_pin || s_baud_dlg) { /* not under an open dialog: try again shortly */
        s_adopt_redraw = lv_timer_create(adopt_redraw_cb, 500, NULL);
        lv_timer_set_repeat_count(s_adopt_redraw, 1);
        return;
    }
    build_screen(s_tabview ? (int)lv_tabview_get_tab_active(s_tabview) : 0); /* keeps the scroll position */
}

/* While connected the scanner wins: copy the values it reports that differ from
 * the app's (a setup barcode was scanned) into the app. Values this app doesn't
 * know are left as they are. */
static void adopt_differences(void) {
    if (s_check_seq != s_local_seq) return; /* changed here during the check: the reply is out of date */
    wanted_t w[32];
    int n = build_wanted(s_ctx, w, 32);
    int changed = 0;
    for (int i = 0; i < n; i++) {
        int pg = rep_page(w[i].prefix);
        int v = pg < 0 ? -1 : s_rep[pg][w[i].param];
        if (v < 0 || v == (int16_t)w[i].value || !rep_understood(&w[i], v)) continue;
        if (w[i].sw) {
            field_set(w[i].sw->field_off, w[i].sw->field_size, v == w[i].sw->on_value);
        } else if (w[i].seg) {
            const seg_setting_t *st = w[i].seg;
            for (int o = 0; o < st->count; o++) {
                uint8_t pf = st->prefixes ? st->prefixes[o] : st->prefix;
                uint8_t pm = st->params ? st->params[o] : st->param;
                if (pf != w[i].prefix || pm != w[i].param) continue;
                if (st->store_value) { field_set(st->field_off, st->field_size, v); break; }
                if (st->values[o] == v) { field_set(st->field_off, st->field_size, o); break; }
            }
        } else if (w[i].param == 0x8C) {
            for (int k = 0; k < 3; k++) if (BEEP_VAL[k] == v) s_ctx->buzzer_level = (uint8_t)(k + 1);
        }
        SCANNER_LOG("[scanner] changed on the scanner (setup barcode?): \"%s\" now %02X, the app follows\n",
                    w[i].title, v);
        changed++;
    }
    if (changed == 0) return;
    scanner_config_save(s_ctx, SCANNER_CONFIG_FILE);
    if (s_cfg_scr) {
        toast_show(TOAST_OK, "Changed on the scanner: %d setting%s updated", changed, changed == 1 ? "" : "s");
        if (!s_adopt_redraw) {
            s_adopt_redraw = lv_timer_create(adopt_redraw_cb, 50, NULL);
            lv_timer_set_repeat_count(s_adopt_redraw, 1);
        }
    }
}

static void sync_settle_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    s_sync_refresh = NULL;
    s_collecting = false;
    if (s_check_on_connect) push_differences(false); /* just connected: the app's settings win */
    else adopt_differences();                        /* connected all along: the scanner wins */
    s_quiet_check = false;
}

/* One complete, checksum-valid frame from the scanner */
static void handle_frame(scanner_config_ctx_t *ctx, const uint8_t *f, size_t n) {
    uint8_t op = f[1];
    /* Only an answer to a read proves the "are you there?" check will be answered.
     * An ACK can be for a setting we sent, from a scanner that doesn't answer reads. */
    if (op == 0xC6 && f[2] == 0x00) s_ever_replied = true;
    if (op == 0xC6 && f[2] == 0x00 && n >= 7) { /* PARAM_SEND from the scanner: current values */
        log_bytes("reply", f, n);
        bool asked = s_collecting;
        /* After length, opcode, source, status and beep come [prefix] param value ... */
        size_t k = 5, end = n - 2;
        while (k < end) {
            uint8_t prefix = 0;
            if (f[k] >= 0xF0 && f[k] <= 0xF3) prefix = f[k++];
            if (k + 2 > end) break; /* need param and value */
            uint8_t param = f[k++];
            uint8_t value = f[k++];
            if (asked) { s_rep[rep_page(prefix)][param] = value; s_sync_values++; }
        }
        /* SSI: acknowledge messages from the scanner (CMD_ACK, manual Table 6-1) */
        static const uint8_t ACK[] = { 0x04, 0xD0, 0x04, 0x00, 0xFF, 0x28 };
        if (ctx->serial_fd >= 0) { ssize_t w = write(ctx->serial_fd, ACK, sizeof(ACK)); LV_UNUSED(w); }

        if (asked && s_sync == SYNC_WAITING && s_sync_values > 0) {
            s_sync = SYNC_DONE;
            if (s_sync_timeout) { lv_timer_delete(s_sync_timeout); s_sync_timeout = NULL; }
            /* Compare once all replies are in (the values can come in several frames) */
            if (s_sync_refresh) lv_timer_delete(s_sync_refresh);
            s_sync_refresh = lv_timer_create(sync_settle_cb, 300, NULL);
            lv_timer_set_repeat_count(s_sync_refresh, 1);
        } else if (s_sync_refresh) {
            lv_timer_reset(s_sync_refresh); /* more values of the same check */
        }
        update_conn_labels();
    } else if (op == 0xD1) {
        log_bytes("NAK", f, n);
    }
    /* 0xD0 (ACK) and others need no action */
}

static bool is_ssi_opcode(uint8_t op) {
    return op == 0xC6 || op == 0xC7 || op == 0xD0 || op == 0xD1 || op == 0xA4;
}

size_t scanner_config_rx_filter(scanner_config_ctx_t *ctx, uint8_t *buf, size_t len, size_t cap) {
    if (!ctx || !buf) return 0;
    if (len > 0) s_last_rx_tick = lv_tick_get(); /* any byte means the scanner is there */
    /* Join with bytes held back from last time */
    uint8_t work[sizeof(s_rx_acc) + 1024];
    size_t wn = 0;
    memcpy(work, s_rx_acc, s_rx_acc_len);
    wn = s_rx_acc_len;
    size_t take = LV_MIN(len, sizeof(work) - wn);
    memcpy(work + wn, buf, take);
    wn += take;
    bool stale = s_rx_acc_len > 0 && lv_tick_elaps(s_rx_acc_tick) > 150; /* held too long: it's data */
    bool expecting = expecting_reply();
    s_rx_acc_len = 0;

    size_t out = 0, i = 0;
    while (i < wn) {
        uint8_t b = work[i];
        bool may_start = (b >= 0x04 && b <= 0x50);
        if (may_start && !stale) {
            /* Wait for more bytes only while a reply is expected; otherwise
             * barcode bytes (like a final CR) are never delayed */
            if (i + 1 >= wn) { if (expecting) break; goto data; }
            if (is_ssi_opcode(work[i + 1])) {
                size_t need = (size_t)b + 2;              /* length byte excludes the checksum */
                if (wn - i < need) { if (expecting) break; goto data; } /* frame not complete yet */
                if (ssi_checksum_ok(work + i, need)) {
                    handle_frame(ctx, work + i, need);
                    i += need;
                    continue;
                }
            }
        }
    data:
        stale = false;
        if (out < cap) buf[out++] = b;
        i++;
    }
    if (i < wn) { /* hold the rest back until more bytes arrive */
        size_t keep = LV_MIN(wn - i, sizeof(s_rx_acc));
        memcpy(s_rx_acc, work + i, keep);
        s_rx_acc_len = keep;
        s_rx_acc_tick = lv_tick_get();
    }
    return out;
}

static void sync_timeout_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    s_sync_timeout = NULL;
    if (s_sync != SYNC_WAITING) return;
    s_sync = SYNC_FAILED;
    s_collecting = false;
    s_quiet_check = false;
    if (s_ever_replied) s_link = SCANNER_LINK_NO_RESPONSE; /* it used to answer: it's gone quiet */
    update_conn_labels();
    /* A scanner that has never answered a read may simply not support it: send it
     * everything once when it connects (not on every check, to spare its memory) */
    if (s_check_on_connect && !s_ever_replied && !s_sent_all_once && s_ctx && s_ctx->serial_fd >= 0) {
        SCANNER_LOG("[scanner] no answer to the settings read: sending all settings (once)\n");
        s_sent_all_once = true;
        push_differences(true);
    } else if (s_cfg_scr) {
        toast_show(TOAST_WARN, "The scanner didn't answer, so its settings couldn't be checked");
    }
}

static void send_request(scanner_config_ctx_t *ctx, const uint8_t *params, size_t n) {
    uint8_t f[48];
    size_t i = 0;
    f[i++] = (uint8_t)(4 + n); /* length */
    f[i++] = 0xC7;             /* PARAM_REQUEST */
    f[i++] = 0x04;             /* from host */
    f[i++] = 0x00;
    memcpy(f + i, params, n);
    i += n;
    uint16_t sum = 0;
    for (size_t k = 0; k < i; k++) sum = (uint16_t)(sum + f[k]);
    uint16_t chk = (uint16_t)(0x10000u - sum);
    f[i++] = (uint8_t)(chk >> 8);
    f[i++] = (uint8_t)(chk & 0xFF);
    log_bytes("request", f, i);
    expect_reply();
    ssize_t w = write(ctx->serial_fd, f, i);
    LV_UNUSED(w);
    tcdrain(ctx->serial_fd);
    usleep(30000);
}

/* "Are you there?": ask for one parameter (read mode). Any reply counts. */
static void send_probe(scanner_config_ctx_t *ctx) {
    static const uint8_t WAKE = 0x00, PARAM[] = { 0x8A };
    ssize_t w = write(ctx->serial_fd, &WAKE, 1); /* the scanner may be asleep between reads */
    LV_UNUSED(w);
    tcdrain(ctx->serial_fd);
    usleep(50000);
    s_quiet_log = true;
    send_request(ctx, PARAM, sizeof(PARAM));
    s_quiet_log = false;
}

scanner_link_t scanner_config_link_check(scanner_config_ctx_t *ctx) {
    scanner_link_t prev = s_link;
    if (!ctx || ctx->serial_fd < 0) {
        s_link = SCANNER_LINK_DISCONNECTED;
    } else if (!s_ever_replied || lv_tick_elaps(s_last_rx_tick) < 5000) {
        s_link = SCANNER_LINK_OK;       /* heard from it recently (or can't check) */
        s_probe_pending = false;
    } else if (!s_probe_pending) {
        send_probe(ctx);                /* quiet for 5 s: ask */
        s_probe_pending = true;
        s_probe_tick = lv_tick_get();
    } else if (lv_tick_elaps(s_probe_tick) > 2000) {
        s_link = SCANNER_LINK_NO_RESPONSE; /* no answer: keep asking every ~2 s */
        send_probe(ctx);
        s_probe_tick = lv_tick_get();
    }
    if (s_link != prev) {
        update_conn_labels();
        if (s_cfg_scr) {
            if (s_link == SCANNER_LINK_NO_RESPONSE) toast_show(TOAST_ERR, "Scanner not responding");
            else if (s_link == SCANNER_LINK_OK && prev == SCANNER_LINK_NO_RESPONSE) toast_show(TOAST_OK, "Scanner responding again");
        }
    }
    return s_link;
}

static bool send_decode_cmd(scanner_config_ctx_t *ctx, uint8_t opcode) {
    if (!ctx || ctx->serial_fd < 0) return false;
    static const uint8_t WAKE = 0x00;  /* the scanner may be asleep (manual, Appendix 6) */
    ssize_t w = write(ctx->serial_fd, &WAKE, 1);
    LV_UNUSED(w);
    tcdrain(ctx->serial_fd);
    usleep(50000);
    uint8_t f[6] = { 0x04, opcode, 0x04, 0x00, 0, 0 };
    uint16_t sum = (uint16_t)(f[0] + f[1] + f[2] + f[3]);
    uint16_t chk = (uint16_t)(0x10000u - sum);
    f[4] = (uint8_t)(chk >> 8);
    f[5] = (uint8_t)(chk & 0xFF);
    expect_reply();
    return write(ctx->serial_fd, f, sizeof(f)) == (ssize_t)sizeof(f);
}

bool scanner_config_start_decode(scanner_config_ctx_t *ctx) {
    return send_decode_cmd(ctx, 0xE4); /* START_DECODE: 04 E4 04 00 FF 14 */
}

bool scanner_config_stop_decode(scanner_config_ctx_t *ctx) {
    return send_decode_cmd(ctx, 0xE5); /* STOP_DECODE: 04 E5 04 00 FF 13 */
}

uint32_t scanner_config_scan_timeout_ms(const scanner_config_ctx_t *ctx) {
    static const uint32_t MS[] = { 3000, 5000, 10000, 20000, 0 };
    return (ctx && ctx->scan_timeout_idx < 5) ? MS[ctx->scan_timeout_idx] : 3000;
}

scanner_sync_t scanner_config_sync_state(void) {
    switch (s_sync) {
        case SYNC_WAITING: return SCANNER_SYNC_WAITING;
        case SYNC_DONE:    return SCANNER_SYNC_DONE;
        case SYNC_FAILED:  return SCANNER_SYNC_FAILED;
        default:           return SCANNER_SYNC_IDLE;
    }
}

static bool check_start_ex(scanner_config_ctx_t *ctx, bool on_connect, bool quiet) {
    if (!ctx || ctx->serial_fd < 0) return false;
    if (s_push_timer) return true; /* still sending the last corrections */
    /* A pending "app wins" check (just connected) isn't turned into a "scanner wins" one */
    if (s_sync == SYNC_WAITING && s_check_on_connect && !on_connect) return true;
    s_check_on_connect = on_connect;
    s_quiet_check = quiet;
    s_check_seq = s_local_seq;
    memset(s_rep, 0xFF, sizeof(s_rep)); /* -1 = not reported */
    s_collecting = true;
    /* Wake the scanner first: it may be asleep between reads (manual, Appendix 6) */
    static const uint8_t WAKE = 0x00;
    ssize_t w = write(ctx->serial_fd, &WAKE, 1);
    LV_UNUSED(w);
    tcdrain(ctx->serial_fd);
    usleep(50000);
    s_quiet_log = quiet;
    send_request(ctx, SYNC_REQ_1, sizeof(SYNC_REQ_1));
    send_request(ctx, SYNC_REQ_2, sizeof(SYNC_REQ_2));
    s_quiet_log = false;

    s_sync = SYNC_WAITING;
    s_sync_values = 0;
    if (s_sync_timeout) lv_timer_delete(s_sync_timeout);
    s_sync_timeout = lv_timer_create(sync_timeout_cb, 2000, NULL);
    lv_timer_set_repeat_count(s_sync_timeout, 1);
    update_conn_labels();
    return true;
}

static bool check_start(scanner_config_ctx_t *ctx, bool on_connect) {
    return check_start_ex(ctx, on_connect, false);
}

bool scanner_config_check_scanner(scanner_config_ctx_t *ctx) {
    return check_start(ctx, false);
}

/* While Settings is open, look for changes made on the scanner every few seconds */
#define SETTINGS_POLL_MS 3000
static lv_timer_t *s_poll_timer = NULL;
static void settings_poll_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    if (!s_cfg_scr) { lv_timer_delete(s_poll_timer); s_poll_timer = NULL; return; }
    if (!s_ctx || s_ctx->serial_fd < 0 || !s_ever_replied) return; /* nothing to ask, or it never answers */
    if (s_sync == SYNC_WAITING || s_push_timer || s_picker || s_confirm || s_pin || s_baud_dlg) return;
    check_start_ex(s_ctx, false, true);
}

/* =========================================================================
 *  Segmented control (button matrix that looks like an iOS/Material segmented button)
 * ========================================================================= */
static lv_obj_t *seg_create_ud(lv_obj_t *parent, const char *const *map, uint32_t rows,
                               uint32_t selected, lv_event_cb_t cb, const void *user_data) {
    lv_obj_t *bm = lv_buttonmatrix_create(parent);
    lv_buttonmatrix_set_map(bm, map);
    lv_buttonmatrix_set_button_ctrl_all(bm, LV_BUTTONMATRIX_CTRL_CHECKABLE | LV_BUTTONMATRIX_CTRL_NO_REPEAT);
    lv_buttonmatrix_set_one_checked(bm, true);
    lv_buttonmatrix_set_button_ctrl(bm, selected, LV_BUTTONMATRIX_CTRL_CHECKED);

    int32_t pad = SC(4), gap = SC(4), item_h = SC(44); /* 44 + 2*4 = 52 dp tall */
    lv_obj_set_width(bm, lv_pct(100));
    lv_obj_set_height(bm, (int32_t)rows * item_h + ((int32_t)rows - 1) * gap + 2 * pad);

    lv_obj_set_style_bg_opa(bm, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bm, lv_color_hex(C_BG), LV_PART_MAIN);
    lv_obj_set_style_border_width(bm, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(bm, SC(12), LV_PART_MAIN);
    lv_obj_set_style_pad_all(bm, pad, LV_PART_MAIN);
    lv_obj_set_style_pad_row(bm, gap, LV_PART_MAIN);
    lv_obj_set_style_pad_column(bm, gap, LV_PART_MAIN);
    lv_obj_set_style_outline_width(bm, 0, LV_PART_MAIN | LV_STATE_FOCUSED);
    lv_obj_set_style_outline_width(bm, 0, LV_PART_MAIN | LV_STATE_FOCUS_KEY);

    lv_obj_set_style_radius(bm, SC(9), LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(bm, 0, LV_PART_ITEMS);
    lv_obj_set_style_border_width(bm, 0, LV_PART_ITEMS);
    lv_obj_set_style_text_font(bm, s_font_body, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(bm, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_set_style_text_color(bm, lv_color_hex(C_SUBTEXT), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(bm, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(bm, lv_color_hex(C_CARD_HI), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(bm, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(bm, lv_color_hex(C_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(bm, lv_color_hex(C_ON_ACCENT), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(bm, LV_OPA_TRANSP, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_text_color(bm, lv_color_hex(C_BORDER), LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(bm, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED | LV_STATE_DISABLED);
    lv_obj_set_style_bg_color(bm, lv_color_hex(C_CARD_HI), LV_PART_ITEMS | LV_STATE_CHECKED | LV_STATE_DISABLED);
    lv_obj_set_style_text_color(bm, lv_color_hex(C_SUBTEXT), LV_PART_ITEMS | LV_STATE_CHECKED | LV_STATE_DISABLED);
    no_grey_out(bm, LV_PART_ITEMS | LV_STATE_DISABLED);
    no_grey_out(bm, LV_PART_MAIN | LV_STATE_DISABLED);

    lv_obj_add_event_cb(bm, cb, LV_EVENT_VALUE_CHANGED, (void *)user_data);
    return bm;
}

static lv_obj_t *seg_create(lv_obj_t *parent, const char *const *map, uint32_t rows,
                            uint32_t selected, lv_event_cb_t cb) {
    return seg_create_ud(parent, map, rows, selected, cb, NULL);
}

static void seg_select(lv_obj_t *bm, uint32_t idx) {
    if (bm) lv_buttonmatrix_set_button_ctrl(bm, idx, LV_BUTTONMATRIX_CTRL_CHECKED);
}

/* =========================================================================
 *  Cards and rows
 * ========================================================================= */
#define PAGE_PAD SC(16)
#define COL_GAP  SC(16)

/* On wide screens a page holds s_cols column containers and sections are dealt
 * into them in turn (1st left, 2nd right, ...). On small screens the page is one column. */
static lv_obj_t *make_page(lv_obj_t *tab, int n_sections) {
    int cols = LV_MIN(s_cols, n_sections); /* never leave an empty column */
    lv_obj_set_style_pad_all(tab, PAGE_PAD, 0);
    lv_obj_set_style_pad_bottom(tab, SC(72), 0); /* room so the last card can scroll above a toast */
    lv_obj_set_scrollbar_mode(tab, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_bg_opa(tab, LV_OPA_TRANSP, 0);
    lv_obj_set_user_data(tab, (void *)(intptr_t)0); /* sections added so far */
    if (cols <= 1) {
        lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_COLUMN);
        return tab;
    }
    lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tab, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(tab, COL_GAP, 0);
    int32_t col_w = (s_content_w - (cols - 1) * COL_GAP) / cols;
    for (int i = 0; i < cols; i++) {
        lv_obj_t *col = make_plain(tab);
        lv_obj_set_width(col, col_w);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    }
    return tab;
}

/* Small accent heading followed by a rounded card. Returns the card. */
static lv_obj_t *make_section(lv_obj_t *page, const char *title) {
    int idx = (int)(intptr_t)lv_obj_get_user_data(page);
    lv_obj_set_user_data(page, (void *)(intptr_t)(idx + 1));
    int cols = (int)lv_obj_get_child_count(page);
    bool multi = cols > 0 && lv_obj_get_style_flex_flow(page, 0) == LV_FLEX_FLOW_ROW;
    lv_obj_t *col = multi ? lv_obj_get_child(page, idx % cols) : page;

    lv_obj_t *hdr = make_label(col, title, s_font_small, C_ACCENT);
    lv_obj_set_style_text_letter_space(hdr, 1, 0);
    lv_obj_set_style_pad_left(hdr, SC(6), 0);
    lv_obj_set_style_pad_bottom(hdr, SC(8), 0);
    if (lv_obj_get_child_count(col) > 1) lv_obj_set_style_margin_top(hdr, SC(24), 0);

    lv_obj_t *card = lv_obj_create(col);
    lv_obj_set_size(card, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_radius(card, SC(16), 0);
    lv_obj_set_style_pad_all(card, SC(16), 0);
    lv_obj_set_style_pad_row(card, SC(12), 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    obj_set_scrollable(card, false);
    return card;
}

/* A row: [title + subtitle] [control]. Returns the row; add the control to it.
 * If not_setup is true, a "NOT SET UP" badge goes next to the title. */
static lv_obj_t *make_row(lv_obj_t *card, const char *title, const char *subtitle,
                          bool not_setup, lv_obj_t **out_sub) {
    lv_obj_t *row = make_plain(card);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_style_min_height(row, SC(48), 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, SC(16), 0);

    if (lv_obj_get_child_count(card) > 1) { /* thin line between rows */
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_TOP, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(C_BORDER), 0);
        lv_obj_set_style_border_opa(row, LV_OPA_50, 0);
        lv_obj_set_style_pad_top(row, SC(12), 0);
    }

    lv_obj_t *col = make_plain(row);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, SC(3), 0);

    lv_obj_t *line = make_plain(col);
    lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(line, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(line, SC(8), 0);
    make_label(line, title, s_font_body, not_setup ? C_MUTED : C_TEXT);
    if (not_setup) make_badge(line, "NOT SET UP", C_WARN);

    lv_obj_t *sub = NULL;
    if (subtitle) {
        sub = make_label(col, subtitle, s_font_small, C_MUTED);
        lv_obj_set_width(sub, lv_pct(100));
        lv_label_set_long_mode(sub, LV_LABEL_LONG_WRAP);
    }
    if (out_sub) *out_sub = sub;
    return row;
}

static lv_obj_t *make_switch_ud(lv_obj_t *row, bool checked, bool enabled, lv_event_cb_t cb, const void *user_data) {
    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, SC(56), SC(32));
    lv_obj_set_ext_click_area(sw, SC(8)); /* 48 dp touch area */
    lv_obj_set_style_bg_color(sw, lv_color_hex(C_CARD_HI), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, lv_color_hex(C_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_pad_all(sw, -SC(2), LV_PART_KNOB);
    if (checked) lv_obj_add_state(sw, LV_STATE_CHECKED);
    if (!enabled) lv_obj_add_state(sw, LV_STATE_DISABLED);
    no_grey_out(sw, LV_PART_MAIN | LV_STATE_DISABLED);
    no_grey_out(sw, LV_PART_INDICATOR | LV_STATE_DISABLED);
    no_grey_out(sw, LV_PART_KNOB | LV_STATE_DISABLED);
    lv_obj_set_style_opa(sw, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, (void *)user_data);
    return sw;
}

/* Undo a switch change, e.g. when the scanner did not get the command */
static void switch_revert(lv_obj_t *sw, bool checked) {
    if (checked) lv_obj_add_state(sw, LV_STATE_CHECKED);
    else lv_obj_remove_state(sw, LV_STATE_CHECKED);
}

/* =========================================================================
 *  Confirm dialog (lv_msgbox)
 * ========================================================================= */
static void apply_factory_reset(void);
static void apply_baud(scanner_baud_rate_t baud);
static void apply_display_defaults(void);

static void confirm_close(void) {
    if (s_confirm) {
        lv_msgbox_close_async(s_confirm);
        s_confirm = NULL;
    }
}

static void confirm_btn_cb(lv_event_t *e) {
    bool ok = (bool)(intptr_t)lv_event_get_user_data(e);
    confirm_action_t action = s_confirm_action;
    confirm_close();
    if (!ok) return;
    switch (action) {
        case CONFIRM_FACTORY_RESET:    apply_factory_reset(); break;
        case CONFIRM_BAUD:             apply_baud((scanner_baud_rate_t)s_confirm_arg); break;
        case CONFIRM_DISPLAY_DEFAULTS: apply_display_defaults(); break;
    }
}

static void confirm_show(const char *title, const char *text, const char *ok_txt, bool danger,
                         confirm_action_t action, int arg) {
    confirm_close();
    s_confirm_action = action;
    s_confirm_arg = arg;

    s_confirm = lv_msgbox_create(NULL); /* NULL = modal, dims the screen behind */
    lv_obj_set_width(s_confirm, LV_MIN(SC(420), lv_display_get_horizontal_resolution(lv_display_get_default()) - SC(32)));
    lv_obj_set_style_bg_color(s_confirm, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_radius(s_confirm, SC(18), 0);
    lv_obj_set_style_pad_all(s_confirm, SC(12), 0);
    lv_obj_set_style_border_width(s_confirm, 1, 0);
    lv_obj_set_style_border_color(s_confirm, lv_color_hex(C_BORDER), 0);

    lv_obj_t *lt = lv_msgbox_add_title(s_confirm, title);
    lv_obj_set_style_text_font(lt, s_font_title, 0);
    lv_obj_set_style_text_color(lt, lv_color_hex(danger ? C_ERR : C_TEXT), 0);
    lv_obj_t *header = lv_obj_get_parent(lt);
    if (header) lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);

    lv_obj_t *lx = lv_msgbox_add_text(s_confirm, text);
    lv_obj_set_style_text_font(lx, s_font_body, 0);
    lv_obj_set_style_text_color(lx, lv_color_hex(C_SUBTEXT), 0);
    lv_obj_set_style_text_line_space(lx, SC(3), 0);

    lv_obj_t *b_cancel = lv_msgbox_add_footer_button(s_confirm, "Cancel");
    lv_obj_t *b_ok = lv_msgbox_add_footer_button(s_confirm, ok_txt);
    lv_obj_t *footer = lv_obj_get_parent(b_ok);
    if (footer) {
        lv_obj_set_style_bg_opa(footer, LV_OPA_TRANSP, 0);
        lv_obj_set_height(footer, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_column(footer, SC(12), 0);
        lv_obj_set_style_pad_top(footer, SC(12), 0);
    }

    lv_obj_t *btns[2] = { b_cancel, b_ok };
    for (int i = 0; i < 2; i++) {
        lv_obj_set_flex_grow(btns[i], 1);
        lv_obj_set_height(btns[i], SC(48));
        lv_obj_set_style_radius(btns[i], SC(12), 0);
        lv_obj_set_style_shadow_width(btns[i], 0, 0);
        lv_obj_set_style_text_font(btns[i], s_font_body, 0);
        lv_obj_add_event_cb(btns[i], confirm_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(i == 1));
    }
    lv_obj_set_style_bg_color(b_cancel, lv_color_hex(C_CARD_HI), 0);
    lv_obj_set_style_text_color(b_cancel, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_bg_color(b_ok, lv_color_hex(danger ? C_ERR : C_ACCENT), 0);
    lv_obj_set_style_text_color(b_ok, lv_color_hex(C_ON_ACCENT), 0);
}

/* =========================================================================
 *  Live preview & colour swatches
 * ========================================================================= */
static void refresh_display_widgets(void) {
    if (!s_ctx) return;
    const scanner_ui_style_t *st = &s_ctx->ui_style;
    if (s_preview_card) lv_obj_update_layout(s_preview_card); /* need real sizes to measure */
    /* The preview is a miniature of the kiosk card: the code is scaled by
     * (preview width / kiosk card width), so each text size keeps its real
     * proportion and the difference between sizes is visible. */
    lv_display_t *disp = lv_display_get_default();
    int32_t W = disp ? lv_display_get_horizontal_resolution(disp) : 480;
    int32_t H = disp ? lv_display_get_vertical_resolution(disp) : 320;
    float ks = scanner_config_screen_scale(s_ctx);
    bool kshort = (float)H / ks < 400.0f;                 /* same rules as the kiosk layout */
    int32_t kiosk_w = W - 2 * (int32_t)((kshort ? 12 : 20) * ks) - 2 * (int32_t)((kshort ? 16 : 32) * ks);
    int32_t prev_w = s_preview_card ? lv_obj_get_content_width(s_preview_card) - SC(12) : 100;
    int32_t prev_h = s_preview_card ? lv_obj_get_content_height(s_preview_card)
                                      - lv_font_get_line_height(s_font_small) - SC(4) : 40;
    float mini = (kiosk_w > 0) ? (float)prev_w / (float)kiosk_w : 1.0f;
    if (mini > 1.0f) mini = 1.0f;
    int32_t want_px = st->text_size_px ? (int32_t)(st->text_size_px * ks * mini) : 255; /* 0 = Auto: fill */
    const lv_font_t *kf = scanner_config_fit_font("4006381333931", LV_MAX(want_px, 1), prev_w, LV_MAX(prev_h, 10));

    if (s_preview_bg) lv_obj_set_style_bg_color(s_preview_bg, lv_color_hex(st->bg_color_hex), 0);
    if (s_preview_card) {
        lv_obj_set_style_bg_color(s_preview_card, lv_color_hex(st->surface_color_hex), 0);
        lv_obj_set_style_border_color(s_preview_card, lv_color_hex(st->accent_color_hex), 0);
    }
    if (s_preview_hint) {
        lv_obj_set_style_text_color(s_preview_hint, lv_color_hex(st->accent_color_hex), 0);
        lv_obj_set_style_text_font(s_preview_hint, s_font_small, 0);
    }
    if (s_preview_code) {
        lv_obj_set_style_text_color(s_preview_code, lv_color_hex(st->text_color_hex), 0);
        lv_obj_set_style_text_font(s_preview_code, kf, 0);
    }
    for (int i = 0; i < COLOR_TARGET_COUNT; i++) {
        if (!s_swatch[i]) continue;
        uint32_t hex = *color_field((color_target_t)i);
        lv_obj_set_style_bg_color(s_swatch[i], lv_color_hex(hex), 0);
        lv_label_set_text_fmt(s_swatch_lbl[i], "#%06X", (unsigned)hex);
        lv_obj_set_style_text_color(s_swatch_lbl[i], lv_color_hex(contrast_text(hex)), 0);
    }
    for (int i = 0; i < THEME_COUNT; i++) {
        if (!s_theme_chip[i]) continue;
        const ui_theme_t *t = &THEMES[i];
        bool sel = st->bg_color_hex == t->bg && st->surface_color_hex == t->surface &&
                   st->accent_color_hex == t->accent && st->text_color_hex == t->text;
        lv_obj_set_style_border_width(s_theme_chip[i], sel ? SC(3) : 1, 0);
        lv_obj_set_style_border_color(s_theme_chip[i], lv_color_hex(sel ? C_ACCENT : C_BORDER), 0);
    }
}

/* =========================================================================
 *  Colour picker popup: palette + hue/saturation/brightness sliders
 * ========================================================================= */
static void picker_update_visuals(bool sync_sliders) {
    if (!s_picker) return;
    lv_color_t c = lv_color_hex(s_picker_hex);
    lv_obj_set_style_bg_color(s_picker_preview, c, 0);
    lv_label_set_text_fmt(s_picker_hex_lbl, "#%06X", (unsigned)s_picker_hex);

    if (sync_sliders) {
        lv_color_hsv_t hsv = lv_color_to_hsv(c);
        lv_slider_set_value(s_sl_h, hsv.h, LV_ANIM_OFF);
        lv_slider_set_value(s_sl_s, hsv.s, LV_ANIM_OFF);
        lv_slider_set_value(s_sl_v, hsv.v, LV_ANIM_OFF);
    }
    uint16_t h = (uint16_t)lv_slider_get_value(s_sl_h);
    uint8_t s = (uint8_t)lv_slider_get_value(s_sl_s);
    uint8_t v = (uint8_t)lv_slider_get_value(s_sl_v);

    /* Saturation and brightness tracks show the range they cover */
    lv_obj_set_style_bg_color(s_sl_s, lv_color_hsv_to_rgb(h, 0, v), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(s_sl_s, lv_color_hsv_to_rgb(h, 100, v), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_sl_v, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(s_sl_v, lv_color_hsv_to_rgb(h, s, 100), LV_PART_MAIN);

    for (int i = 0; i < PALETTE_COUNT; i++) {
        bool sel = (PALETTE[i] == s_picker_hex);
        lv_obj_set_style_border_width(s_pal_btn[i], sel ? SC(3) : 1, 0);
        lv_obj_set_style_border_color(s_pal_btn[i], lv_color_hex(sel ? 0xFFFFFF : C_BORDER), 0);
        lv_obj_set_style_outline_width(s_pal_btn[i], sel ? SC(2) : 0, 0);
    }
}

static void picker_close(void) {
    if (s_picker) {
        lv_obj_delete_async(s_picker);
        s_picker = NULL;
    }
}

static void picker_slider_cb(lv_event_t *e) {
    LV_UNUSED(e);
    uint16_t h = (uint16_t)lv_slider_get_value(s_sl_h);
    uint8_t s = (uint8_t)lv_slider_get_value(s_sl_s);
    uint8_t v = (uint8_t)lv_slider_get_value(s_sl_v);
    s_picker_hex = color_to_hex(lv_color_hsv_to_rgb(h, s, v));
    picker_update_visuals(false);
}

static void picker_palette_cb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_picker_hex = PALETTE[idx];
    picker_update_visuals(true);
}

static void picker_btn_cb(lv_event_t *e) {
    bool apply = (bool)(intptr_t)lv_event_get_user_data(e);
    if (apply && s_ctx) {
        *color_field(s_picker_target) = s_picker_hex;
        notify_style_changed();
        build_screen(s_tabview ? (int)lv_tabview_get_tab_active(s_tabview) : 0); /* menu follows the colours */
        toast_show(TOAST_OK, "%s colour updated", COLOR_NAMES[s_picker_target]);
    }
    picker_close();
}

/* "Palette | Custom" switch: show one view at a time so the popup fits a 3.5" screen */
static void picker_view_cb(lv_event_t *e) {
    uint32_t id = lv_buttonmatrix_get_selected_button(lv_event_get_target_obj(e));
    obj_set_hidden(s_picker_pal_view, id != 0);
    obj_set_hidden(s_picker_hsv_view, id != 1);
}

static lv_obj_t *picker_slider_row(lv_obj_t *parent, const char *name, int32_t max) {
    lv_obj_t *row = make_plain(parent);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, SC(16), 0);

    lv_obj_t *l = make_label(row, name, s_font_small, C_SUBTEXT);
    lv_obj_set_width(l, SC(84));

    /* Holder for the track drawing (rainbow for hue) and the slider on top. 40 dp tall to grab easily. */
    lv_obj_t *holder = make_plain(row);
    lv_obj_set_flex_grow(holder, 1);
    lv_obj_set_height(holder, SC(40));
    lv_obj_set_style_pad_hor(holder, SC(12), 0); /* keep the knob inside at both ends */

    lv_obj_t *sl = lv_slider_create(holder);
    lv_slider_set_range(sl, 0, max);
    lv_obj_set_size(sl, lv_pct(100), SC(12));
    lv_obj_center(sl);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(sl, LV_GRAD_DIR_HOR, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, SC(6), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_border_color(sl, lv_color_hex(0x11111B), LV_PART_KNOB);
    lv_obj_set_style_border_width(sl, SC(2), LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, SC(7), LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sl, SC(8), LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(sl, LV_OPA_50, LV_PART_KNOB);
    lv_obj_set_ext_click_area(sl, SC(14));
    lv_obj_add_event_cb(sl, picker_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sl;
}

/* Hue track: 6 two-colour gradients in a row. Works with the default
 * LV_GRADIENT_MAX_STOPS = 2. It sits behind the slider, which has a see-through track. */
static void picker_make_hue_track(lv_obj_t *slider) {
    lv_obj_t *holder = lv_obj_get_parent(slider);
    lv_obj_t *strip = make_plain(holder);
    lv_obj_set_size(strip, lv_pct(100), SC(12));
    lv_obj_center(strip);
    lv_obj_set_flex_flow(strip, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_radius(strip, SC(6), 0);
    lv_obj_set_style_clip_corner(strip, true, 0);
    static const uint32_t hues[7] = { 0xFF0000, 0xFFFF00, 0x00FF00, 0x00FFFF, 0x0000FF, 0xFF00FF, 0xFF0000 };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *seg = make_plain(strip);
        lv_obj_set_height(seg, lv_pct(100));
        lv_obj_set_flex_grow(seg, 1);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(seg, lv_color_hex(hues[i]), 0);
        lv_obj_set_style_bg_grad_color(seg, lv_color_hex(hues[i + 1]), 0);
        lv_obj_set_style_bg_grad_dir(seg, LV_GRAD_DIR_HOR, 0);
    }
    lv_obj_move_to_index(strip, 0); /* draw it first, under the slider */
    lv_obj_set_style_bg_opa(slider, LV_OPA_TRANSP, LV_PART_MAIN);
}

static void picker_open(color_target_t target) {
    if (!s_ctx || s_picker) return;
    s_picker_target = target;
    s_picker_hex = *color_field(target);

    /* Full-screen dimmed backdrop that blocks touches to the screen behind */
    s_picker = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_picker);
    lv_obj_set_size(s_picker, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(s_picker, LV_OPA_60, 0);
    lv_obj_set_style_bg_color(s_picker, lv_color_hex(0x000000), 0);
    obj_set_clickable(s_picker, true);

    int32_t scr_w = lv_display_get_horizontal_resolution(lv_display_get_default());
    int32_t scr_h = lv_display_get_vertical_resolution(lv_display_get_default());
    int32_t margin = SC(12);
    int32_t panel_w = LV_MIN(scr_w - 2 * margin, SC(560));
    int32_t pad = SC(16);
    int32_t inner_w = panel_w - 2 * pad - 2;

    lv_obj_t *panel = lv_obj_create(s_picker);
    lv_obj_set_size(panel, panel_w, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(panel, scr_h - 2 * margin, 0);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, SC(18), 0);
    lv_obj_set_style_pad_all(panel, pad, 0);
    lv_obj_set_style_pad_row(panel, SC(16), 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);

    /* Header: [preview] [title / hex] [Palette | Custom] */
    lv_obj_t *hdr = make_plain(panel);
    lv_obj_set_width(hdr, lv_pct(100));
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hdr, SC(12), 0);

    s_picker_preview = make_plain(hdr);
    lv_obj_set_size(s_picker_preview, SC(48), SC(48));
    lv_obj_set_style_bg_opa(s_picker_preview, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_picker_preview, SC(12), 0);
    lv_obj_set_style_border_width(s_picker_preview, 1, 0);
    lv_obj_set_style_border_color(s_picker_preview, lv_color_hex(C_BORDER), 0);

    lv_obj_t *tcol = make_plain(hdr);
    lv_obj_set_flex_grow(tcol, 1);
    lv_obj_set_flex_flow(tcol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tcol, SC(2), 0);
    lv_obj_t *title = make_label(tcol, "", s_font_title, C_TEXT);
    lv_label_set_text(title, COLOR_NAMES[target]);
    s_picker_hex_lbl = make_label(tcol, "", s_font_small, C_SUBTEXT);

    bool in_palette = false;
    for (int i = 0; i < PALETTE_COUNT; i++) in_palette |= (PALETTE[i] == s_picker_hex);
    static const char *const VIEW_MAP[] = { "Palette", "Custom", "" };
    lv_obj_t *view_seg = seg_create(hdr, VIEW_MAP, 1, in_palette ? 0 : 1, picker_view_cb);
    lv_obj_set_width(view_seg, LV_MIN(SC(220), inner_w / 2));

    /* Palette view: swatches wrap inside a fixed width */
    s_picker_pal_view = make_plain(panel);
    lv_obj_set_width(s_picker_pal_view, inner_w);
    lv_obj_set_flex_flow(s_picker_pal_view, LV_FLEX_FLOW_ROW_WRAP);
    int32_t sw_size = SC(40), sw_gap = SC(10);
    int per_row = (int)((inner_w + sw_gap) / (sw_size + sw_gap));
    if (per_row < 1) per_row = 1;
    int32_t used = per_row * sw_size + (per_row - 1) * sw_gap;
    lv_obj_set_style_pad_left(s_picker_pal_view, (inner_w - used) / 2, 0); /* centre the grid */
    lv_obj_set_style_pad_row(s_picker_pal_view, sw_gap, 0);
    lv_obj_set_style_pad_column(s_picker_pal_view, sw_gap, 0);
    for (int i = 0; i < PALETTE_COUNT; i++) {
        lv_obj_t *b = lv_button_create(s_picker_pal_view);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, sw_size, sw_size);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(PALETTE[i]), 0);
        lv_obj_set_style_outline_color(b, lv_color_hex(C_ACCENT), 0);
        lv_obj_set_style_outline_pad(b, SC(2), 0);
        lv_obj_set_style_transform_scale(b, 220, LV_STATE_PRESSED);
        lv_obj_set_ext_click_area(b, sw_gap / 2);
        lv_obj_add_event_cb(b, picker_palette_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_pal_btn[i] = b;
    }

    /* Custom view: hue / saturation / brightness */
    s_picker_hsv_view = make_plain(panel);
    lv_obj_set_width(s_picker_hsv_view, lv_pct(100));
    lv_obj_set_flex_flow(s_picker_hsv_view, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_picker_hsv_view, SC(4), 0);
    s_sl_h = picker_slider_row(s_picker_hsv_view, "Hue", 359);
    picker_make_hue_track(s_sl_h);
    s_sl_s = picker_slider_row(s_picker_hsv_view, "Saturation", 100);
    s_sl_v = picker_slider_row(s_picker_hsv_view, "Brightness", 100);

    obj_set_hidden(s_picker_pal_view, !in_palette);
    obj_set_hidden(s_picker_hsv_view, in_palette);

    /* Footer */
    lv_obj_t *ftr = make_plain(panel);
    lv_obj_set_width(ftr, lv_pct(100));
    lv_obj_set_flex_flow(ftr, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(ftr, SC(12), 0);
    lv_obj_t *b_cancel = make_button(ftr, "Cancel", C_CARD_HI, C_TEXT, picker_btn_cb, (void *)(intptr_t)0);
    lv_obj_t *b_apply = make_button(ftr, LV_SYMBOL_OK " Apply", C_ACCENT, C_ON_ACCENT, picker_btn_cb, (void *)(intptr_t)1);
    lv_obj_set_flex_grow(b_cancel, 1);
    lv_obj_set_flex_grow(b_apply, 1);

    picker_update_visuals(true);
}

static void swatch_cb(lv_event_t *e) {
    picker_open((color_target_t)(intptr_t)lv_event_get_user_data(e));
}

/* =========================================================================
 *  Applying settings
 * ========================================================================= */
/* Read/write a context field of any integer size (bool, uint8_t, enum) */
static int field_get(size_t off, size_t size) {
    return field_get_in(s_ctx, off, size);
}
static void field_set(size_t off, size_t size, int v) {
    uint8_t *p = (uint8_t *)s_ctx + off;
    if (size == 1) *p = (uint8_t)v;
    else if (size == sizeof(int)) memcpy(p, &v, sizeof(v));
}

/* Option index of a segmented setting's current value */
static int seg_setting_index(const seg_setting_t *st) {
    int v = field_get(st->field_off, st->field_size);
    if (st->store_value) { /* nearest option, e.g. a pause the scanner reports as 0.4 s */
        int best = 0;
        for (int i = 1; i < st->count; i++) {
            if (abs(st->values[i] - v) < abs(st->values[best] - v)) best = i;
        }
        return best;
    }
    return (v >= 0 && v < st->count) ? v : 0;
}

static void seg_setting_cb(lv_event_t *e) {
    const seg_setting_t *st = (const seg_setting_t *)lv_event_get_user_data(e);
    lv_obj_t *bm = lv_event_get_target_obj(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(bm);
    int cur = seg_setting_index(st);
    if (id >= st->count || (int)id == cur) return;

    uint8_t pfx = st->prefixes ? st->prefixes[id] : st->prefix;
    uint8_t prm = st->params ? st->params[id] : st->param;
    if (send_param(pfx, prm, st->values[id], "%s: %s", st->title, st->names[id])) {
        field_set(st->field_off, st->field_size, st->store_value ? st->values[id] : (int)id);
        if (st->after) st->after();
    } else {
        seg_select(bm, (uint32_t)cur); /* scanner didn't get it: go back */
    }
}

static void switch_setting_cb(lv_event_t *e) {
    const switch_setting_t *sw = (const switch_setting_t *)lv_event_get_user_data(e);
    lv_obj_t *obj = lv_event_get_target_obj(e);
    bool on = lv_obj_has_state(obj, LV_STATE_CHECKED);
    if (send_param(sw->prefix, sw->param, on ? sw->on_value : sw->off_value, "%s %s", sw->title, on ? "on" : "off")) {
        field_set(sw->field_off, sw->field_size, on);
        if (sw->after) sw->after();
    } else {
        switch_revert(obj, field_get(sw->field_off, sw->field_size) != 0);
    }
}

/* Widgets that depend on other settings */
static lv_obj_t *s_grp_continuous, *s_grp_induction;
static lv_obj_t *s_lbl_illum_desc, *s_lbl_aimer_desc, *s_sw_blink;
static lv_obj_t *s_sound_group; /* volume and beep options, greyed out while muted */
static lv_obj_t *s_lbl_mute_desc;

static void after_mode(void) {
    if (s_lbl_mode_desc) lv_label_set_text(s_lbl_mode_desc, MODE_DESC[s_ctx->read_mode]);
    /* Show only the options that matter for this mode */
    if (s_grp_continuous) obj_set_hidden(s_grp_continuous, s_ctx->read_mode != SCANNER_MODE_CONTINUOUS);
    if (s_grp_induction) obj_set_hidden(s_grp_induction, s_ctx->read_mode != SCANNER_MODE_INDUCTION);
}

static void after_interval(void) {
    if (!s_lbl_interval_desc) return;
    scanner_same_code_interval_t iv = s_ctx->same_code_interval;
    if (iv == SCANNER_INTERVAL_OFF) {
        lv_label_set_text(s_lbl_interval_desc, "Every read is reported, even repeats of the same code.");
    } else if (iv == SCANNER_INTERVAL_INF) {
        lv_label_set_text(s_lbl_interval_desc, "A code is reported once, then ignored until a different code is read.");
    } else {
        lv_label_set_text_fmt(s_lbl_interval_desc, "The same code is ignored for %s after it is read.",
                              INTERVAL_NAMES[iv]);
    }
}

static void after_lighting(void) {
    if (s_lbl_illum_desc) lv_label_set_text(s_lbl_illum_desc, ILLUM_DESC[s_ctx->lighting_mode]);
}

static void after_aimer(void) {
    if (s_lbl_aimer_desc) lv_label_set_text(s_lbl_aimer_desc, AIMER_DESC[s_ctx->aimer_mode]);
    /* Blinking only works while the aimer can be on (GM69 manual, 5.2) */
    if (s_sw_blink) {
        if (s_ctx->aimer_mode == SCANNER_LIGHT_OFF) lv_obj_add_state(s_sw_blink, LV_STATE_DISABLED);
        else lv_obj_remove_state(s_sw_blink, LV_STATE_DISABLED);
    }
}

/* Grey out (and lock) every control inside obj, or unlock them */
static void set_disabled(lv_obj_t *obj, bool disabled) {
    if (disabled) lv_obj_add_state(obj, LV_STATE_DISABLED);
    else lv_obj_remove_state(obj, LV_STATE_DISABLED);
    /* A segmented control draws each option from its own state, so mark them too */
    if (lv_obj_check_type(obj, &lv_buttonmatrix_class)) {
        if (disabled) lv_buttonmatrix_set_button_ctrl_all(obj, LV_BUTTONMATRIX_CTRL_DISABLED);
        else lv_buttonmatrix_clear_button_ctrl_all(obj, LV_BUTTONMATRIX_CTRL_DISABLED);
    }
}
static void set_disabled_tree(lv_obj_t *obj, bool disabled) {
    set_disabled(obj, disabled);
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; i++) set_disabled_tree(lv_obj_get_child(obj, (int32_t)i), disabled);
}

static void after_mute(void) {
    /* Muting doesn't change the other settings: they're only locked, and the
     * scanner uses them again as soon as it's unmuted */
    if (s_sound_group) {
        set_disabled_tree(s_sound_group, s_ctx->muted);
        lv_obj_set_style_opa(s_sound_group, s_ctx->muted ? LV_OPA_50 : LV_OPA_COVER, 0);
    }
    if (s_lbl_mute_desc) {
        lv_label_set_text(s_lbl_mute_desc, s_ctx->muted
                          ? "The scanner is silent. Your volume and beep settings are kept for when you unmute."
                          : "Silences every scanner sound at once, without changing the settings below.");
    }
}

static void beep_cb(lv_event_t *e) {
    lv_obj_t *bm = lv_event_get_target_obj(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(bm);
    uint32_t cur = (s_ctx->buzzer_level >= 1 && s_ctx->buzzer_level <= 3) ? s_ctx->buzzer_level - 1u : 2u;
    if (id > 2 || id == cur) return;
    if (send_param(0x00, 0x8C, BEEP_VAL[id], "Beep volume: %s", BEEP_NAMES[id])) {
        s_ctx->buzzer_level = (uint8_t)(id + 1);
    } else {
        seg_select(bm, cur);
    }
}

static void update_conn_labels(void) {
    bool ok = s_ctx && s_ctx->serial_fd >= 0;
    bool silent = ok && s_link == SCANNER_LINK_NO_RESPONSE;
    bool checking = ok && s_sync == SYNC_WAITING && !s_quiet_check;
    if (s_header_led) {
        lv_led_set_color(s_header_led, lv_color_hex(!ok ? C_ERR : silent ? C_WARN : C_OK));
        lv_led_on(s_header_led);
        obj_set_hidden(s_header_led, checking);
    }
    if (s_header_spin) obj_set_hidden(s_header_spin, !checking);
    if (s_header_status) {
        lv_label_set_text(s_header_status, !ok ? "Disconnected" : checking ? "Checking..."
                                           : silent ? "No response" : "Connected");
    }
    if (s_lbl_conn_sub) {
        if (!ok) lv_label_set_text(s_lbl_conn_sub, "Disconnected. Plug the scanner in; it reconnects by itself.");
        else if (silent) lv_label_set_text(s_lbl_conn_sub, "The port is open but the scanner isn't answering. "
                                                         "Check its cable and power.");
        else lv_label_set_text_fmt(s_lbl_conn_sub, "Connected at %s baud, 8N1. %s", BAUD_NAMES[s_ctx->baud_rate],
                                   s_sync == SYNC_DONE    ? "The scanner uses the settings below." :
                                   s_sync == SYNC_FAILED  ? "The scanner didn't answer, so its settings couldn't be checked." :
                                   s_sync == SYNC_WAITING ? "Checking the scanner's settings..." : "");
    }
}

static void apply_baud(scanner_baud_rate_t baud) {
    if (send_param(0x00, 0x9C, BAUD_VAL[baud], "Baud rate: %s", BAUD_NAMES[baud])) {
        s_ctx->baud_rate = baud;
        apply_host_baud_rate(s_ctx->serial_fd, baud); /* follow the scanner */
    }
    if (s_lbl_baud_val) lv_label_set_text(s_lbl_baud_val, BAUD_NAMES[s_ctx->baud_rate]);
    update_conn_labels();
}

/* ---- Baud rate picker: a list of big rows, Change only after picking a new speed ---- */
static lv_obj_t *s_baud_rows[SCANNER_BAUD_COUNT];
static lv_obj_t *s_baud_dots[SCANNER_BAUD_COUNT];
static lv_obj_t *s_baud_ok;
static int s_baud_sel;

static void baud_dlg_close(void) {
    if (s_baud_dlg) { lv_obj_delete_async(s_baud_dlg); s_baud_dlg = NULL; }
}

static void baud_dlg_show_sel(void) {
    for (int i = 0; i < SCANNER_BAUD_COUNT; i++) {
        bool on = (i == s_baud_sel);
        lv_obj_set_style_border_color(s_baud_rows[i], lv_color_hex(on ? C_ACCENT : C_CARD_HI), 0);
        lv_obj_set_style_bg_color(s_baud_rows[i], lv_color_hex(on ? C_CARD_HI : C_BG), 0);
        lv_obj_set_style_border_color(s_baud_dots[i], lv_color_hex(on ? C_ACCENT : C_MUTED), 0);
        lv_obj_set_style_bg_opa(s_baud_dots[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
    /* Change only when a different speed is picked: one stray tap changes nothing */
    if (s_baud_sel == (int)s_ctx->baud_rate) lv_obj_add_state(s_baud_ok, LV_STATE_DISABLED);
    else lv_obj_remove_state(s_baud_ok, LV_STATE_DISABLED);
}

static void baud_row_cb(lv_event_t *e) {
    s_baud_sel = (int)(intptr_t)lv_event_get_user_data(e);
    baud_dlg_show_sel();
}

static void baud_dlg_btn_cb(lv_event_t *e) {
    bool change = (bool)(intptr_t)lv_event_get_user_data(e);
    int sel = s_baud_sel;
    baud_dlg_close();
    if (!change || sel == (int)s_ctx->baud_rate) return;
    /* A wrong speed loses the scanner, so ask once more before sending it */
    char msg[220];
    snprintf(msg, sizeof(msg),
             "The scanner and this kiosk will both switch from %s to %s baud. "
             "If the scanner can't use this speed, the connection will be lost until you switch back.",
             BAUD_NAMES[s_ctx->baud_rate], BAUD_NAMES[sel]);
    confirm_show("Change baud rate?", msg, "Change", false, CONFIRM_BAUD, sel);
}

static void baud_cb(lv_event_t *e) {
    LV_UNUSED(e);
    if (s_baud_dlg) return;
    if (!s_ctx || s_ctx->serial_fd < 0) { /* both ends must change together */
        toast_show(TOAST_ERR, "Connect the scanner to change its baud rate");
        return;
    }
    s_baud_sel = (int)s_ctx->baud_rate;
    lv_display_t *disp = lv_display_get_default();
    int32_t w = lv_display_get_horizontal_resolution(disp), h = lv_display_get_vertical_resolution(disp);
    int32_t margin = SC(12), pad = SC(16), row_h = SC(52), gap = SC(6);

    s_baud_dlg = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_baud_dlg);
    lv_obj_set_size(s_baud_dlg, w, h);
    lv_obj_set_style_bg_opa(s_baud_dlg, LV_OPA_60, 0);
    lv_obj_set_style_bg_color(s_baud_dlg, lv_color_hex(0x000000), 0);
    obj_set_clickable(s_baud_dlg, true);

    /* Panel as tall as needed, but never taller than the screen: the list scrolls then */
    int32_t natural = 2 * pad + lv_font_get_line_height(s_font_title) + 2 * lv_font_get_line_height(s_font_small) +
                      SCANNER_BAUD_COUNT * (row_h + gap) + SC(48) + 3 * SC(12);
    lv_obj_t *panel = lv_obj_create(s_baud_dlg);
    lv_obj_set_size(panel, LV_MIN(w - 2 * margin, SC(440)), LV_MIN(natural, h - 2 * margin));
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, SC(18), 0);
    lv_obj_set_style_pad_all(panel, pad, 0);
    lv_obj_set_style_pad_row(panel, SC(12), 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    obj_set_scrollable(panel, false);

    make_label(panel, "Baud rate", s_font_title, C_TEXT);
    lv_obj_t *info = make_label(panel, "The scanner and this kiosk both switch to the new speed. If the scanner "
                                       "can't use it, the connection is lost until you switch back.",
                                s_font_small, C_SUBTEXT);
    lv_obj_set_width(info, lv_pct(100));
    lv_label_set_long_mode(info, LV_LABEL_LONG_WRAP);

    lv_obj_t *list = make_plain(panel);
    lv_obj_set_width(list, lv_pct(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, gap, 0);
    obj_set_scrollable(list, true);
    for (int i = 0; i < SCANNER_BAUD_COUNT; i++) {
        lv_obj_t *r = lv_button_create(list);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, lv_pct(100), row_h);
        lv_obj_set_style_radius(r, SC(12), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(r, SC(2), 0);
        lv_obj_set_style_pad_hor(r, SC(14), 0);
        lv_obj_set_style_pad_column(r, SC(12), 0);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(r, baud_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_baud_dots[i] = make_plain(r); /* radio circle */
        lv_obj_set_size(s_baud_dots[i], SC(18), SC(18));
        lv_obj_set_style_radius(s_baud_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_baud_dots[i], SC(3), 0);
        lv_obj_set_style_bg_color(s_baud_dots[i], lv_color_hex(C_ACCENT), 0);
        lv_obj_t *lbl = make_label(r, BAUD_NAMES[i], s_font_body, C_TEXT);
        lv_obj_set_flex_grow(lbl, 1);
        const char *note = (i == (int)s_ctx->baud_rate) ? "current" : (i == SCANNER_BAUD_9600) ? "factory setting" : NULL;
        if (note) make_label(r, note, s_font_small, C_MUTED);
        s_baud_rows[i] = r;
    }

    lv_obj_t *ftr = make_plain(panel);
    lv_obj_set_width(ftr, lv_pct(100));
    lv_obj_set_flex_flow(ftr, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(ftr, SC(12), 0);
    lv_obj_t *b_cancel = make_button(ftr, "Cancel", C_CARD_HI, C_TEXT, baud_dlg_btn_cb, (void *)(intptr_t)0);
    s_baud_ok = make_button(ftr, "Change", C_ACCENT, C_ON_ACCENT, baud_dlg_btn_cb, (void *)(intptr_t)1);
    lv_obj_set_flex_grow(b_cancel, 1);
    lv_obj_set_flex_grow(s_baud_ok, 1);
    baud_dlg_show_sel();
}

/* Scanner settings after a factory reset (GM69 manual defaults) */
static void set_scanner_factory_defaults(scanner_config_ctx_t *ctx) {
    ctx->read_mode = SCANNER_MODE_CONTINUOUS;
    ctx->same_code_interval = SCANNER_INTERVAL_0_5S;
    ctx->scan_timeout_idx = 0;          /* 3 s */
    ctx->break_time_ds = 5;             /* 0.5 s */
    ctx->sensitivity = 1;               /* high */
    ctx->stable_time_idx = 1;           /* 0.5 s */
    ctx->codes_1d = ctx->codes_qr = ctx->codes_datamatrix = ctx->codes_pdf417 = true;
    ctx->lighting_mode = SCANNER_LIGHT_AUTO;
    ctx->aimer_mode = SCANNER_LIGHT_AUTO;
    ctx->aimer_blink = true;
    ctx->good_read_led = true;
    ctx->buzzer_level = 3;              /* high */
    ctx->good_read_prompt_enabled = true;
    ctx->startup_beep = true;
    ctx->muted = false;
    ctx->baud_rate = SCANNER_BAUD_9600;
    ctx->setup_codes_enabled = true;
}

/* After a reset, make sure each code still ends with CR LF: the kiosk needs it
 * to know where a code ends. Sent a moment later, once the scanner has restarted. */
static void restore_terminator_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    uint8_t frame[12];
    size_t n = scanner_ssi_build_param(0xF2, 0x05, 0x01, frame, sizeof(frame)); /* terminator: CR LF */
    if (s_ctx && s_ctx->serial_fd >= 0) {
        ssize_t w = write(s_ctx->serial_fd, frame, n);
        LV_UNUSED(w);
        tcdrain(s_ctx->serial_fd);
    }
}

static void apply_factory_reset(void) {
    if (!send_param(0xF2, 0xFF, 0x00, "Scanner reset to factory settings")) return;
    set_scanner_factory_defaults(s_ctx);
    apply_host_baud_rate(s_ctx->serial_fd, SCANNER_BAUD_9600);
    lv_timer_t *t = lv_timer_create(restore_terminator_cb, 1500, NULL);
    lv_timer_set_repeat_count(t, 1);
    build_screen(s_tabview ? (int)lv_tabview_get_tab_active(s_tabview) : 0); /* show the new values */
}

static void apply_display_defaults(void) {
    const ui_theme_t *t = &THEMES[0];
    s_ctx->ui_style.bg_color_hex = t->bg;
    s_ctx->ui_style.surface_color_hex = t->surface;
    s_ctx->ui_style.accent_color_hex = t->accent;
    s_ctx->ui_style.text_color_hex = t->text;
    s_ctx->ui_style.text_size_px = 0; /* Auto */
    s_ctx->result_hold_ms = 4000;
    s_ctx->screensaver_enabled = true;
    s_ctx->screensaver_ms = 5 * 60000u;
    notify_style_changed();
    build_screen(s_tabview ? (int)lv_tabview_get_tab_active(s_tabview) : 0);
    toast_show(TOAST_OK, "Display settings restored");
}


static void factory_btn_cb(lv_event_t *e) {
    LV_UNUSED(e);
    if (!s_ctx || s_ctx->serial_fd < 0) {
        toast_show(TOAST_ERR, "Connect the scanner to reset it");
        return;
    }
    confirm_show("Factory reset?",
                 "All scanner settings go back to factory values (continuous mode, 9600 baud). "
                 "Display settings are not changed.",
                 "Reset", true, CONFIRM_FACTORY_RESET, 0);
}

static void display_defaults_btn_cb(lv_event_t *e) {
    LV_UNUSED(e);
    confirm_show("Restore display?", "Colours, text size, hold time and screen saver go back to their defaults.",
                 "Restore", false, CONFIRM_DISPLAY_DEFAULTS, 0);
}

static void theme_cb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    const ui_theme_t *t = &THEMES[idx];
    s_ctx->ui_style.bg_color_hex = t->bg;
    s_ctx->ui_style.surface_color_hex = t->surface;
    s_ctx->ui_style.accent_color_hex = t->accent;
    s_ctx->ui_style.text_color_hex = t->text;
    notify_style_changed();
    build_screen(s_tabview ? (int)lv_tabview_get_tab_active(s_tabview) : 0); /* menu follows the theme */
    toast_show(TOAST_OK, "Theme: %s", t->name);
}

static void text_size_cb(lv_event_t *e) {
    uint32_t id = lv_buttonmatrix_get_selected_button(lv_event_get_target_obj(e));
    if (id >= SIZE_OPT_COUNT) return;
    s_ctx->ui_style.text_size_px = SIZE_DP[id];
    refresh_display_widgets();
    notify_style_changed();
}

/* Screen saver (kiosk only, nothing is sent to the scanner) */
static lv_obj_t *s_saver_seg;
static lv_obj_t *s_lbl_card_sub, *s_lbl_last_card, *s_visit_seg; /* Settings > System > Card reader */
static void saver_switch_cb(lv_event_t *e) {
    s_ctx->screensaver_enabled = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    s_dirty = true;
    if (s_saver_seg) set_disabled(s_saver_seg, !s_ctx->screensaver_enabled);
    toast_show(TOAST_OK, s_ctx->screensaver_enabled ? "Screen saver on" : "Screen saver off");
}
static void saver_time_cb(lv_event_t *e) {
    uint32_t id = lv_buttonmatrix_get_selected_button(lv_event_get_target_obj(e));
    if (id >= SAVER_OPT_COUNT) return;
    s_ctx->screensaver_ms = SAVER_MIN[id] * 60000u;
    s_dirty = true;
    toast_show(TOAST_OK, "Screen saver after %u min", (unsigned)SAVER_MIN[id]);
}

static void hold_cb(lv_event_t *e) {
    uint32_t id = lv_buttonmatrix_get_selected_button(lv_event_get_target_obj(e));
    if (id >= HOLD_OPT_COUNT) return;
    s_ctx->result_hold_ms = HOLD_MS[id];
    s_dirty = true;
    if (HOLD_MS[id]) toast_show(TOAST_OK, "Result stays on screen for %u s", (unsigned)(HOLD_MS[id] / 1000));
    else toast_show(TOAST_OK, "Result stays until the next scan");
}

static void scale_cb(lv_event_t *e) {
    uint32_t id = lv_buttonmatrix_get_selected_button(lv_event_get_target_obj(e));
    if (id >= SCALE_OPT_COUNT || SCALE_PCT[id] == s_ctx->settings_scale_pct) return;
    s_ctx->settings_scale_pct = SCALE_PCT[id];
    s_dirty = true;
    notify_style_changed();                                                   /* kiosk screen resizes too */
    build_screen(s_tabview ? (int)lv_tabview_get_tab_active(s_tabview) : 0); /* redraw at the new size */
    toast_show(TOAST_OK, "Interface size: %s", SCALE_MAP[id]);
}

/* =========================================================================
 *  Pages
 * ========================================================================= */
/* Small helpers for pages built from the settings tables */
static lv_obj_t *desc_label(lv_obj_t *card, const char *txt) {
    lv_obj_t *l = make_label(card, txt, s_font_small, C_SUBTEXT);
    lv_obj_set_width(l, lv_pct(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_pad_left(l, SC(4), 0);
    return l;
}

static lv_obj_t *seg_setting(lv_obj_t *parent, const seg_setting_t *st) {
    return seg_create_ud(parent, st->map, st->rows, (uint32_t)seg_setting_index(st), seg_setting_cb, st);
}

/* Title row + segmented control underneath */
static lv_obj_t *seg_setting_row(lv_obj_t *card, const seg_setting_t *st, const char *subtitle) {
    make_row(card, st->title, subtitle, false, NULL);
    return seg_setting(card, st);
}

/* Tapping anywhere on a switch row flips the switch: a much bigger touch target */
static void switch_row_click_cb(lv_event_t *e) {
    lv_obj_t *sw = (lv_obj_t *)lv_event_get_user_data(e);
    if (!sw || lv_obj_has_state(sw, LV_STATE_DISABLED)) return;
    if (lv_obj_has_state(sw, LV_STATE_CHECKED)) lv_obj_remove_state(sw, LV_STATE_CHECKED);
    else lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, NULL);
}

static lv_obj_t *switch_setting_row(lv_obj_t *card, const switch_setting_t *sw, const char *subtitle) {
    lv_obj_t *row = make_row(card, sw->title, subtitle, false, NULL);
    lv_obj_t *obj = make_switch_ud(row, field_get(sw->field_off, sw->field_size) != 0, true, switch_setting_cb, sw);
    obj_set_clickable(row, true);
    lv_obj_add_event_cb(row, switch_row_click_cb, LV_EVENT_CLICKED, obj);
    return obj;
}

/* A group of rows that can be shown or hidden together */
static lv_obj_t *make_group(lv_obj_t *card) {
    lv_obj_t *g = make_plain(card);
    lv_obj_set_width(g, lv_pct(100));
    lv_obj_set_flex_flow(g, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g, SC(12), 0);
    return g;
}

static void build_scan_page(lv_obj_t *page) {
    /* Read mode, with the options that only matter for some modes shown below it */
    lv_obj_t *card = make_section(page, "READ MODE");
    s_seg_mode = seg_setting(card, &SET_MODE);
    s_lbl_mode_desc = desc_label(card, "");

    s_grp_continuous = make_group(card);
    seg_setting_row(s_grp_continuous, &SET_BREAK, "Rest time before looking for the next code");

    s_grp_induction = make_group(card);
    seg_setting_row(s_grp_induction, &SET_SENS, "How easily something in front of the scanner starts a scan");
    seg_setting_row(s_grp_induction, &SET_STABLE, "How long it must be still before reading");

    seg_setting_row(card, &SET_TIMEOUT, "How long to keep trying to read one code");
    after_mode();

    card = make_section(page, "DUPLICATE FILTER");
    s_seg_interval = seg_setting(card, &SET_INTERVAL);
    s_lbl_interval_desc = desc_label(card, "");
    after_interval();

    card = make_section(page, "BARCODE TYPES");
    switch_setting_row(card, &SW_1D, "EAN, UPC, Code 128, Code 39 and others");
    switch_setting_row(card, &SW_QR, "Phones, tickets, payment codes");
    switch_setting_row(card, &SW_DM, "Small square codes on parts and labels");
    switch_setting_row(card, &SW_PDF, "ID cards, boarding passes");
}

static void build_lights_page(lv_obj_t *page) {
    lv_obj_t *card = make_section(page, "ILLUMINATION");
    seg_setting(card, &SET_LIGHTING);
    s_lbl_illum_desc = desc_label(card, "");
    after_lighting();

    card = make_section(page, "AIMING LIGHT");
    seg_setting(card, &SET_AIMER);
    s_lbl_aimer_desc = desc_label(card, "");
    s_sw_blink = switch_setting_row(card, &SW_BLINK, "Blinks to catch attention. Not available when off.");
    after_aimer();

    card = make_section(page, "STATUS LIGHT");
    switch_setting_row(card, &SW_LED, "Lights up briefly when a code is read");
}

static void build_sound_page(lv_obj_t *page) {
    lv_obj_t *card = make_section(page, "MUTE");
    switch_setting_row(card, &SW_MUTE, NULL);
    s_lbl_mute_desc = desc_label(card, "");

    card = make_section(page, "BEEP");
    s_sound_group = make_group(card);
    make_row(s_sound_group, "Volume", NULL, false, NULL);
    uint32_t vol = (s_ctx->buzzer_level >= 1 && s_ctx->buzzer_level <= 3) ? s_ctx->buzzer_level - 1u : 2u;
    s_seg_beep = seg_create(s_sound_group, BEEP_MAP, 1, vol, beep_cb);
    switch_setting_row(s_sound_group, &SW_GOODBEEP, "Beep each time a code is read");
    switch_setting_row(s_sound_group, &SW_STARTUP, "Beep when the scanner switches on");
    after_mute();
}

static void build_display_page(lv_obj_t *tab) {
    /* The tab itself doesn't scroll: the preview stays pinned at the top and the
     * settings scroll underneath it, so every change can be seen as it's made. */
    int32_t h = lv_display_get_vertical_resolution(lv_display_get_default());
    bool short_scr = (float)h / s_scale < 400.0f;
    lv_obj_set_style_pad_all(tab, 0, 0);
    lv_obj_set_style_pad_row(tab, 0, 0);
    lv_obj_set_style_bg_opa(tab, LV_OPA_TRANSP, 0);
    obj_set_scrollable(tab, false);
    lv_obj_set_flex_flow(tab, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *pin = make_plain(tab);
    lv_obj_set_width(pin, lv_pct(100));
    lv_obj_set_style_pad_hor(pin, PAGE_PAD, 0);
    lv_obj_set_style_pad_top(pin, short_scr ? SC(8) : SC(14), 0);
    lv_obj_set_style_pad_bottom(pin, short_scr ? SC(8) : SC(12), 0);
    lv_obj_set_style_bg_opa(pin, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(pin, lv_color_hex(C_BG), 0);
    lv_obj_set_style_border_side(pin, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(pin, 1, 0);
    lv_obj_set_style_border_color(pin, lv_color_hex(C_BORDER), 0);

    s_preview_bg = make_plain(pin);
    lv_obj_set_size(s_preview_bg, lv_pct(100), short_scr ? SC(84) : SC(120));
    lv_obj_set_style_bg_opa(s_preview_bg, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_preview_bg, SC(12), 0);
    lv_obj_set_style_pad_all(s_preview_bg, short_scr ? SC(8) : SC(12), 0);

    s_preview_card = make_plain(s_preview_bg);
    lv_obj_set_size(s_preview_card, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(s_preview_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_preview_card, 2, 0);
    lv_obj_set_style_radius(s_preview_card, SC(12), 0);
    lv_obj_set_flex_flow(s_preview_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_preview_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_preview_card, SC(4), 0);
    s_preview_hint = lv_label_create(s_preview_card);
    lv_label_set_text(s_preview_hint, "CHECKED OUT");
    lv_obj_set_style_text_letter_space(s_preview_hint, 1, 0);
    s_preview_code = lv_label_create(s_preview_card);
    lv_label_set_text(s_preview_code, "4006381333931");

    /* Settings scroll below the preview */
    s_disp_scroller = lv_obj_create(tab);
    lv_obj_remove_style_all(s_disp_scroller);
    lv_obj_set_width(s_disp_scroller, lv_pct(100));
    lv_obj_set_flex_grow(s_disp_scroller, 1);
    obj_set_scrollable(s_disp_scroller, true);
    lv_obj_t *page = make_page(s_disp_scroller, 4);
    lv_obj_t *card;

    /* Theme presets */
    card = make_section(page, "THEME");
    lv_obj_t *chips = make_plain(card);
    lv_obj_set_width(chips, lv_pct(100));
    lv_obj_set_flex_flow(chips, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(chips, SC(10), 0);
    lv_obj_set_style_pad_column(chips, SC(10), 0);
    /* Chip width from the real card width: 3 per row if they fit at 96 dp, else 2 */
    int cols = LV_MIN(s_cols, 3);
    int32_t col_w = (cols > 1) ? (s_content_w - (cols - 1) * COL_GAP) / cols : s_content_w;
    int32_t inner_w = col_w - 2 * SC(16);
    int per_row = (inner_w >= 3 * SC(96) + 2 * SC(10)) ? 3 : 2;
    int32_t chip_w = (inner_w - (per_row - 1) * SC(10)) / per_row - 1;
    for (int i = 0; i < THEME_COUNT; i++) {
        const ui_theme_t *t = &THEMES[i];
        lv_obj_t *chip = lv_button_create(chips);
        lv_obj_remove_style_all(chip);
        lv_obj_set_size(chip, chip_w, SC(52));
        lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(chip, lv_color_hex(t->bg), 0);
        lv_obj_set_style_radius(chip, SC(12), 0);
        lv_obj_set_style_pad_hor(chip, SC(8), 0);
        lv_obj_set_style_pad_column(chip, SC(8), 0);
        lv_obj_set_style_transform_scale(chip, 240, LV_STATE_PRESSED);
        lv_obj_set_flex_flow(chip, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(chip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(chip, theme_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *dot = make_plain(chip);
        lv_obj_set_size(dot, SC(14), SC(14));
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(t->accent), 0);
        lv_obj_set_style_border_width(dot, SC(2), 0);
        lv_obj_set_style_border_color(dot, lv_color_hex(t->surface), 0);
        make_label(chip, t->name, s_font_small, t->text);
        s_theme_chip[i] = chip;
    }

    /* Individual colours */
    card = make_section(page, "COLOURS");
    for (int i = 0; i < COLOR_TARGET_COUNT; i++) {
        lv_obj_t *row = make_row(card, COLOR_NAMES[i], COLOR_HINTS[i], false, NULL);
        obj_set_clickable(row, true); /* tap anywhere on the row */
        lv_obj_add_event_cb(row, swatch_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *sw = lv_button_create(row);
        lv_obj_set_size(sw, SC(112), SC(44));
        lv_obj_set_style_radius(sw, SC(10), 0);
        lv_obj_set_style_shadow_width(sw, 0, 0);
        lv_obj_set_style_border_width(sw, 1, 0);
        lv_obj_set_style_border_color(sw, lv_color_hex(C_BORDER), 0);
        lv_obj_add_event_cb(sw, swatch_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_swatch_lbl[i] = make_label(sw, "", s_font_small, 0xFFFFFF);
        lv_obj_center(s_swatch_lbl[i]);
        s_swatch[i] = sw;
    }

    /* Text size and how long a result stays on screen */
    card = make_section(page, "TEXT & TIMING");
    lv_obj_t *row = make_row(card, "Text size", "Size of the scanned code. Auto makes it as big as the screen allows.", false, NULL);
    LV_UNUSED(row);
    seg_create(card, SIZE_MAP, 2, (uint32_t)size_index_for_dp(s_ctx->ui_style.text_size_px), text_size_cb);

    row = make_row(card, "Show result for", "How long a scanned code stays on screen", false, NULL);
    uint32_t hold_idx = 1;
    for (uint32_t i = 0; i < HOLD_OPT_COUNT; i++) {
        if (HOLD_MS[i] == s_ctx->result_hold_ms) hold_idx = i;
    }
    seg_create(card, HOLD_MAP, 1, hold_idx, hold_cb);

    card = make_section(page, "SCREEN SAVER");
    row = make_row(card, "Screen saver", "A drifting clock when nobody uses the kiosk. Scan or tap to wake.", false, NULL);
    lv_obj_t *sw = make_switch_ud(row, s_ctx->screensaver_enabled, true, saver_switch_cb, NULL);
    obj_set_clickable(row, true);                              /* tap the row to flip it */
    lv_obj_add_event_cb(row, switch_row_click_cb, LV_EVENT_CLICKED, sw);
    make_row(card, "Start after", "Time without a scan or touch", false, NULL);
    uint32_t saver_idx = 1;
    for (uint32_t i = 0; i < SAVER_OPT_COUNT; i++) {
        if (SAVER_MIN[i] * 60000u == s_ctx->screensaver_ms) saver_idx = i;
    }
    s_saver_seg = seg_create(card, SAVER_MAP, 1, saver_idx, saver_time_cb);
    if (!s_ctx->screensaver_enabled) set_disabled(s_saver_seg, true);

    refresh_display_widgets();
}

/* ---------- Card reader ---------- */
#define VISIT_OPT_COUNT 4
static const uint8_t VISIT_S[VISIT_OPT_COUNT] = { 10, 20, 30, 60 };
static const char *const VISIT_MAP[] = { "10 s", "20 s", "30 s", "60 s", "" };

static void update_card_labels(void) {
    if (!s_ctx) return;
    if (s_lbl_card_sub) {
        char m[160];
        uint32_t col = C_MUTED;
        if (!s_ctx->card_reader_enabled) {
            snprintf(m, sizeof(m), "Off: items are checked in and out without a card.");
        } else if (s_ctx->card_reader_found) {
            snprintf(m, sizeof(m), "Connected: %s. Tap a card, then scan items.", s_ctx->card_reader_name);
            col = C_OK;
        } else {
            snprintf(m, sizeof(m), "Not found. Plug in the card reader (" CARD_READER_NAME "); it is found by itself.");
            col = C_ERR;
        }
        lv_label_set_text(s_lbl_card_sub, m);
        lv_obj_set_style_text_color(s_lbl_card_sub, lv_color_hex(col), 0);
    }
    if (s_lbl_last_card) lv_label_set_text(s_lbl_last_card, s_ctx->last_card[0] ? s_ctx->last_card : "-");
    if (s_visit_seg) set_disabled(s_visit_seg, !s_ctx->card_reader_enabled);
}

static void card_switch_cb(lv_event_t *e) {
    s_ctx->card_reader_enabled = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    s_dirty = true;
    update_card_labels();
    toast_show(TOAST_OK, s_ctx->card_reader_enabled ? "Card reader on: tap a card before scanning"
                                                    : "Card reader off: scan items without a card");
}

static void visit_time_cb(lv_event_t *e) {
    uint32_t id = lv_buttonmatrix_get_selected_button(lv_event_get_target_obj(e));
    if (id >= VISIT_OPT_COUNT) return;
    s_ctx->visit_s = VISIT_S[id];
    s_dirty = true;
}

void scanner_config_notify_card(const char *card) {
    if (s_ctx && card) snprintf(s_ctx->last_card, sizeof(s_ctx->last_card), "%s", card);
    if (!s_cfg_scr || !card || !card[0]) return;
    update_card_labels();
    toast_show(TOAST_INFO, "Card: %s", card);
}

void scanner_config_card_reader_changed(void) {
    if (s_cfg_scr) update_card_labels();
}

static void build_system_page(lv_obj_t *page) {
    lv_obj_t *card = make_section(page, "CONNECTION");
    make_row(card, "Scanner port", "", false, &s_lbl_conn_sub);
    /* One row showing the speed; tap it to choose another in a list */
    lv_obj_t *brow = make_row(card, "Baud rate", "Speed of the serial link", false, NULL);
    obj_set_clickable(brow, true);
    lv_obj_set_style_bg_opa(brow, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(brow, lv_color_hex(C_CARD_HI), LV_STATE_PRESSED);
    lv_obj_add_event_cb(brow, baud_cb, LV_EVENT_CLICKED, NULL);
    s_lbl_baud_val = make_label(brow, BAUD_NAMES[s_ctx->baud_rate], s_font_body, C_ACCENT);
    make_label(brow, LV_SYMBOL_RIGHT, s_font_small, C_MUTED);
    update_conn_labels();

    card = make_section(page, "CARD READER");
    lv_obj_t *crow = make_row(card, "Card reader", "", false, &s_lbl_card_sub);
    lv_obj_t *csw = make_switch_ud(crow, s_ctx->card_reader_enabled, true, card_switch_cb, NULL);
    obj_set_clickable(crow, true);                             /* tap the row to flip it */
    lv_obj_add_event_cb(crow, switch_row_click_cb, LV_EVENT_CLICKED, csw);
    lv_obj_t *lrow = make_row(card, "Last card", "Tap a card on the reader to test it", false, NULL);
    s_lbl_last_card = make_label(lrow, "-", s_font_body, C_ACCENT);
    make_row(card, "Finish a visit after", "No scan for this long ends the visit", false, NULL);
    uint32_t visit_idx = 1;
    for (uint32_t i = 0; i < VISIT_OPT_COUNT; i++) {
        if (VISIT_S[i] == s_ctx->visit_s) visit_idx = i;
    }
    s_visit_seg = seg_create(card, VISIT_MAP, 1, visit_idx, visit_time_cb);
    update_card_labels();

    card = make_section(page, "SECURITY");
    lv_obj_t *prow = make_row(card, "Settings PIN", "6 digits, asked every time Settings opens", false, NULL);
    make_button(prow, "Change", C_CARD_HI, C_TEXT, change_pin_btn_cb, NULL);

    card = make_section(page, "SCANNER");
    switch_setting_row(card, &SW_SETUPCODES,
                       "Lets setup barcodes from the manual change scanner settings. "
                       "Turn off so customers can't change them.");
    lv_obj_t *row = make_row(card, "Factory reset", "Put all scanner settings back to factory values", false, NULL);
    make_button(row, LV_SYMBOL_WARNING, C_ERR, contrast_text(C_ERR), factory_btn_cb, NULL);

    card = make_section(page, "INTERFACE");
    make_row(card, "Size", "Buttons and text on both screens", false, NULL);
    uint32_t scale_idx = 1;
    for (uint32_t i = 0; i < SCALE_OPT_COUNT; i++) {
        if (SCALE_PCT[i] == s_ctx->settings_scale_pct) scale_idx = i;
    }
    seg_create(card, SCALE_MAP, 1, scale_idx, scale_cb);
    row = make_row(card, "Display defaults", "Default colours, text size and hold time", false, NULL);
    make_button(row, LV_SYMBOL_REFRESH, C_CARD_HI, C_TEXT, display_defaults_btn_cb, NULL);

    /* Text can't grow past the largest enabled font: say so on big screens */
    uint8_t need_px = (uint8_t)LV_MIN((int32_t)(raw_screen_scale(s_ctx) * 20.0f + 0.5f), 255);
    if (need_px > largest_font_px() + 4) {
        char msg[200];
        snprintf(msg, sizeof(msg), "This screen could use %u px text, but the largest enabled font is "
                 "%u px, so the UI is kept smaller. Enable bigger Montserrat fonts in lv_conf.h.",
                 (unsigned)need_px, (unsigned)largest_font_px());
        lv_obj_t *frow = make_row(card, "Fonts too small", msg, false, NULL);
        make_badge(lv_obj_get_child(lv_obj_get_child(frow, 0), 0), "CHECK", C_WARN);
        LV_LOG_WARN("scanner_config: %s", msg);
    }

    card = make_section(page, "ABOUT");
    char about[96];
    snprintf(about, sizeof(about), "GM69 barcode scanner  |  LVGL %d.%d.%d",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
    make_row(card, "YonuKiosk", about, false, NULL);
}

/* =========================================================================
 *  Screen
 * ========================================================================= */
static void pin_close(void);
static void close_overlays(void) {
    picker_close();
    confirm_close();
    pin_close();
    baud_dlg_close();
}

static void back_cb(lv_event_t *e) {
    LV_UNUSED(e);
    if (!s_cfg_scr) return;
    close_overlays();

    if (s_dirty && s_ctx) {
        if (scanner_config_save(s_ctx, SCANNER_CONFIG_FILE)) toast_show(TOAST_OK, "Settings saved");
        else toast_show(TOAST_WARN, "Settings applied, but could not be saved");
        s_dirty = false;
    }
    if (s_ctx && s_ctx->on_style_changed) s_ctx->on_style_changed(s_ctx);

    lv_obj_t *old = s_cfg_scr;
    s_cfg_scr = NULL;
    reset_widget_refs();
    if (s_return_scr) {
        lv_screen_load_anim(s_return_scr, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 220, 0, true); /* true: delete settings screen */
    } else {
        lv_obj_delete_async(old);
    }
}

/* Own navigation rail instead of the tabview's built-in tab bar: same look on
 * every LVGL 9.x version (9.2's tab bar stretches the active button). */
#define TAB_COUNT 5
static const char *const TAB_NAMES[TAB_COUNT] = {
    LV_SYMBOL_EYE_OPEN "\nScan", LV_SYMBOL_CHARGE "\nLights", LV_SYMBOL_VOLUME_MAX "\nSound",
    LV_SYMBOL_IMAGE "\nDisplay", LV_SYMBOL_SETTINGS "\nSystem"
};
static lv_obj_t *s_rail_btn[TAB_COUNT];

static void rail_select(uint32_t idx) {
    for (uint32_t i = 0; i < TAB_COUNT; i++) {
        if (!s_rail_btn[i]) continue;
        if (i == idx) lv_obj_add_state(s_rail_btn[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(s_rail_btn[i], LV_STATE_CHECKED);
    }
    if (s_tabview) lv_tabview_set_active(s_tabview, idx, LV_ANIM_OFF);
}

static void rail_btn_cb(lv_event_t *e) {
    rail_select((uint32_t)(intptr_t)lv_event_get_user_data(e));
}

static void build_rail(lv_obj_t *scr, int32_t y, int32_t rail_w, int32_t rail_h) {
    lv_obj_t *rail = make_plain(scr);
    lv_obj_set_size(rail, rail_w, rail_h);
    lv_obj_set_pos(rail, 0, y);
    lv_obj_set_style_bg_opa(rail, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(rail, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_pad_all(rail, SC(6), 0);
    lv_obj_set_style_pad_row(rail, SC(6), 0);
    lv_obj_set_flex_flow(rail, LV_FLEX_FLOW_COLUMN);

    /* Fixed-height buttons, smaller if 4 would not fit, but never smaller than
     * their two-line label; then the rail scrolls instead */
    int32_t line_h = lv_font_get_line_height(s_font_small);
    int32_t min_h = 2 * line_h + SC(4) + SC(8);
    int32_t btn_h = LV_MIN(SC(72), (rail_h - 2 * SC(6) - (TAB_COUNT - 1) * SC(6)) / TAB_COUNT);
    if (btn_h < min_h) btn_h = min_h;
    obj_set_scrollable(rail, TAB_COUNT * btn_h + (TAB_COUNT + 1) * SC(6) > rail_h);
    lv_obj_set_scrollbar_mode(rail, LV_SCROLLBAR_MODE_OFF);
    for (uint32_t i = 0; i < TAB_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(rail);
        lv_obj_remove_style_all(btn);
        lv_obj_set_size(btn, lv_pct(100), btn_h);
        lv_obj_set_style_radius(btn, SC(14), 0);
        lv_obj_set_style_text_color(btn, lv_color_hex(C_MUTED), 0);
        lv_obj_set_style_text_font(btn, s_font_small, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(btn, lv_color_hex(C_CARD_HI), LV_STATE_CHECKED);
        lv_obj_set_style_text_color(btn, lv_color_hex(C_ACCENT), LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(btn, lv_color_hex(C_CARD), LV_STATE_PRESSED);
        lv_obj_add_event_cb(btn, rail_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, TAB_NAMES[i]);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(lbl, SC(4), 0);
        lv_obj_center(lbl);
        s_rail_btn[i] = btn;
    }
}

/* Rotating refresh icon, shown while the connection is being checked */
static void spin_exec(void *obj, int32_t v) {
    lv_obj_set_style_transform_rotation((lv_obj_t *)obj, v, 0);
}

static lv_obj_t *make_spinner(lv_obj_t *parent, const lv_font_t *font, uint32_t color) {
    int32_t sz = lv_font_get_line_height(font);
    lv_obj_t *sp = make_label(parent, LV_SYMBOL_REFRESH, font, color);
    lv_obj_set_size(sp, sz, sz);
    lv_obj_set_style_text_align(sp, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_transform_pivot_x(sp, sz / 2, 0);
    lv_obj_set_style_transform_pivot_y(sp, sz / 2, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, sp);
    lv_anim_set_values(&a, 0, 3600);
    lv_anim_set_duration(&a, 900);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&a, spin_exec);
    lv_anim_start(&a);
    obj_set_hidden(sp, true);
    return sp;
}

static void status_chip_cb(lv_event_t *e) {
    LV_UNUSED(e);
    if (!s_ctx || s_ctx->serial_fd < 0) {
        toast_show(TOAST_ERR, "Scanner disconnected. Plug it in; it reconnects by itself.");
        return;
    }
    if (s_sync == SYNC_WAITING) return; /* already checking */
    scanner_config_check_scanner(s_ctx);
}

static void build_header(lv_obj_t *scr, int32_t header_h) {
    lv_obj_t *hdr = make_plain(scr);
    lv_obj_set_size(hdr, lv_pct(100), header_h);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_pad_hor(hdr, SC(8), 0);
    lv_obj_set_style_pad_right(hdr, SC(12), 0);
    lv_obj_set_style_pad_column(hdr, SC(12), 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *back = make_button(hdr, LV_SYMBOL_LEFT, C_CARD_HI, C_TEXT, back_cb, NULL);
    lv_obj_set_size(back, SC(56), SC(48));
    lv_obj_set_style_pad_hor(back, 0, 0);
    lv_obj_set_ext_click_area(back, SC(4));

    lv_obj_t *col = make_plain(hdr);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    make_label(col, "Settings", s_font_title, C_TEXT);
    make_label(col, "Scanner and display", s_font_small, C_MUTED);

    lv_obj_t *chip = make_plain(hdr);
    lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(chip, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_radius(chip, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(chip, SC(12), 0);
    lv_obj_set_style_pad_ver(chip, SC(8), 0);
    lv_obj_set_style_pad_column(chip, SC(8), 0);
    lv_obj_set_flex_flow(chip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(chip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_header_led = lv_led_create(chip);
    lv_obj_set_size(s_header_led, SC(10), SC(10));
    lv_obj_set_style_shadow_spread(s_header_led, SC(2), 0);
    s_header_spin = make_spinner(chip, s_font_small, C_ACCENT);
    s_header_status = make_label(chip, "", s_font_small, C_TEXT);

    /* Tap the status to check the connection again */
    obj_set_clickable(chip, true);
    lv_obj_set_ext_click_area(chip, SC(8));
    lv_obj_set_style_bg_color(chip, lv_color_hex(C_CARD_HI), LV_STATE_PRESSED);
    lv_obj_add_event_cb(chip, status_chip_cb, LV_EVENT_CLICKED, NULL);
}

static void reset_widget_refs(void) {
    s_tabview = NULL;
    memset(s_rail_btn, 0, sizeof(s_rail_btn));
    s_header_led = s_header_status = s_header_spin = NULL;
    s_lbl_mode_desc = s_lbl_interval_desc = NULL;
    s_seg_mode = s_seg_interval = s_seg_beep = NULL;
    s_lbl_baud_val = NULL;
    s_lbl_conn_sub = NULL;
    s_preview_bg = s_preview_card = s_preview_hint = s_preview_code = NULL;
    s_disp_scroller = NULL;
    s_saver_seg = NULL;
    s_lbl_card_sub = s_lbl_last_card = s_visit_seg = NULL;
    memset(s_swatch, 0, sizeof(s_swatch));
    memset(s_swatch_lbl, 0, sizeof(s_swatch_lbl));
    memset(s_theme_chip, 0, sizeof(s_theme_chip));
    s_grp_continuous = s_grp_induction = NULL;
    s_lbl_illum_desc = s_lbl_aimer_desc = s_sw_blink = NULL;
    s_sound_group = s_lbl_mute_desc = NULL;
}

/* Resolution factor (smaller side vs 480x320) -> UI scale. A gentle curve
 * (about factor^0.7): big screens get bigger UI, without making a 10" look like
 * a stretched 3.5". No libm needed. */
static float scale_curve(float f) {
    static const float X[] = { 0.5f, 1.0f, 1.5f, 2.0f, 2.5f, 3.0f, 3.5f, 4.0f, 5.0f, 6.0f, 8.0f };
    static const float Y[] = { 0.62f, 1.0f, 1.33f, 1.62f, 1.90f, 2.16f, 2.40f, 2.64f, 3.09f, 3.50f, 4.29f };
    const int n = (int)(sizeof(X) / sizeof(X[0]));
    if (f <= X[0]) return Y[0];
    for (int i = 1; i < n; i++) {
        if (f <= X[i]) return Y[i - 1] + (Y[i] - Y[i - 1]) * (f - X[i - 1]) / (X[i] - X[i - 1]);
    }
    return Y[n - 1];
}

/* Scale before limiting it to the fonts that are enabled */
static float raw_screen_scale(const scanner_config_ctx_t *ctx) {
    float sc;
    if (ctx && ctx->ui_scale > 0.1f) {
        sc = ctx->ui_scale;
    } else {
        lv_display_t *disp = lv_display_get_default();
        int32_t w = disp ? lv_display_get_horizontal_resolution(disp) : 480;
        int32_t h = disp ? lv_display_get_vertical_resolution(disp) : 320;
        float fx = (float)w / 480.0f, fy = (float)h / 320.0f;
        if (h > w) { fx = (float)w / 320.0f; fy = (float)h / 480.0f; } /* portrait */
        sc = scale_curve(fx < fy ? fx : fy);
    }
    uint8_t pct = (ctx && ctx->settings_scale_pct) ? ctx->settings_scale_pct : 100;
    sc *= (float)pct / 100.0f;
    if (sc < 0.6f) sc = 0.6f;
    if (sc > 6.0f) sc = 6.0f;
    return sc;
}

float scanner_config_screen_scale(const scanner_config_ctx_t *ctx) {
    float sc = raw_screen_scale(ctx);
    /* Don't grow boxes past what the text can follow: body text is 16 dp, so with
     * fonts up to N px the layout stops at about N/16 (+15%). Enable bigger fonts
     * in lv_conf.h to lift this. A fixed ctx->ui_scale is used as given. */
    if (!(ctx && ctx->ui_scale > 0.1f)) {
        float font_cap = (float)largest_font_px() / 16.0f * 1.15f;
        if (font_cap < 1.0f) font_cap = 1.0f;
        if (sc > font_cap) sc = font_cap;
    }
    return sc;
}

/* ---- Menu colours from the kiosk theme ---- */
static uint32_t mix_rgb(uint32_t a, uint32_t b, uint32_t t /* 0..255, amount of b */) {
    uint32_t r = (((a >> 16) & 0xFF) * (255 - t) + ((b >> 16) & 0xFF) * t) / 255;
    uint32_t g = (((a >> 8) & 0xFF) * (255 - t) + ((b >> 8) & 0xFF) * t) / 255;
    uint32_t bl = ((a & 0xFF) * (255 - t) + (b & 0xFF) * t) / 255;
    return (r << 16) | (g << 8) | bl;
}

/* Relative luminance 0..1 (sRGB, gamma approximated by squaring) */
static float lum(uint32_t c) {
    float r = (float)((c >> 16) & 0xFF) / 255.0f, g = (float)((c >> 8) & 0xFF) / 255.0f, b = (float)(c & 0xFF) / 255.0f;
    return 0.2126f * r * r + 0.7152f * g * g + 0.0722f * b * b;
}

/* WCAG contrast ratio, 1..21 */
static float contrast_ratio(uint32_t a, uint32_t b) {
    float la = lum(a), lb = lum(b);
    if (la < lb) { float t = la; la = lb; lb = t; }
    return (la + 0.05f) / (lb + 0.05f);
}

static void theme_apply(void) {
    const scanner_ui_style_t *st = &s_ctx->ui_style;
    uint32_t bg = st->bg_color_hex, card = st->surface_color_hex;
    uint32_t text = st->text_color_hex, accent = st->accent_color_hex;
    bool light = lum(card) > 0.35f;

    /* Cards must stand out a little from the background */
    if (contrast_ratio(bg, card) < 1.08f) card = mix_rgb(bg, light ? 0x000000 : 0xFFFFFF, 18);
    /* Text must be readable on the cards (WCAG AA 4.5:1), otherwise use black or white */
    if (contrast_ratio(text, card) < 4.5f) text = contrast_text(card);
    /* Accent must be visible on the cards */
    if (contrast_ratio(accent, card) < 2.0f) accent = light ? 0x2563EB : 0x89B4FA;

    c_bg = bg;
    c_panel = mix_rgb(bg, card, 128);
    c_card = card;
    c_card_hi = mix_rgb(card, text, 30);
    c_border = mix_rgb(card, text, 56);
    c_text = text;
    c_subtext = mix_rgb(text, card, 70);
    c_muted = mix_rgb(text, card, 110);
    c_accent = accent;
    c_on_accent = contrast_text(accent);
    /* Status colours: pastel on dark themes, deeper shades on light themes */
    c_ok = light ? 0x15803D : 0xA6E3A1;
    c_warn = light ? 0xB45309 : 0xF9E2AF;
    c_err = light ? 0xDC2626 : 0xF38BA8;
}

bool scanner_config_is_light_theme(const scanner_config_ctx_t *ctx) {
    return ctx && lum(ctx->ui_style.surface_color_hex) > 0.35f;
}

/* Colours, scale and fonts for the settings screen and the PIN pad */
static void style_setup(void) {
    theme_apply();                                /* menu colours follow the kiosk theme */
    s_scale = scanner_config_screen_scale(s_ctx); /* includes the user's S..XXL choice */
    /* Fonts follow the scale, but never go below a size that is readable on a kiosk */
    s_font_small = scanner_config_get_font((uint8_t)LV_MAX(SC(13), 12));
    s_font_body = scanner_config_get_font((uint8_t)LV_MAX(SC(16), 14));
    s_font_title = scanner_config_get_font((uint8_t)LV_MAX(SC(20), 16));
}

/* Build (or rebuild) the settings screen and show the given tab. */
static void build_screen(int active_tab) {
    lv_obj_t *old = s_cfg_scr;

    /* When rebuilding (theme or size change), keep the page scrolled where it was */
    int32_t keep_scroll = 0;
    if (old && s_tabview) {
        lv_obj_t *pg = (active_tab == 3 && s_disp_scroller) ? s_disp_scroller
                                                            : lv_obj_get_child(lv_tabview_get_content(s_tabview), active_tab);
        if (pg) keep_scroll = lv_obj_get_scroll_y(pg);
    }
    reset_widget_refs();
    style_setup();

    lv_display_t *disp = lv_display_get_default();
    int32_t w = disp ? lv_display_get_horizontal_resolution(disp) : 480;
    int32_t h = disp ? lv_display_get_vertical_resolution(disp) : 320;

    /* Columns: use extra width for more cards side by side, not for wider cards */
    int32_t rail_w = SC(96);
    int32_t content_w = w - rail_w - 2 * PAGE_PAD;
    float content_dp = (float)content_w / s_scale;
    s_cols = (content_dp >= 1100.0f) ? 3 : (content_dp >= 640.0f) ? 2 : 1;
    s_content_w = content_w;

    s_cfg_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_cfg_scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_text_color(s_cfg_scr, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(s_cfg_scr, s_font_body, 0);
    obj_set_scrollable(s_cfg_scr, false);

    int32_t header_h = ((float)h / s_scale < 400.0f) ? SC(56) : SC(68); /* slimmer on short screens */
    build_header(s_cfg_scr, header_h);

    build_rail(s_cfg_scr, header_h, rail_w, h - header_h);

    /* The tabview only holds the pages; its own tab bar is hidden */
    s_tabview = lv_tabview_create(s_cfg_scr);
    lv_tabview_set_tab_bar_position(s_tabview, LV_DIR_LEFT);
    obj_set_hidden(lv_tabview_get_tab_bar(s_tabview), true);
    lv_obj_set_size(s_tabview, w - rail_w, h - header_h);
    lv_obj_set_pos(s_tabview, rail_w, header_h);
    lv_obj_set_style_bg_color(s_tabview, lv_color_hex(C_BG), 0);
    lv_obj_set_style_radius(s_tabview, 0, 0);
    lv_obj_set_style_border_width(s_tabview, 0, 0);
    lv_obj_set_style_pad_all(s_tabview, 0, 0);

    /* No swiping between tabs, so dragging a slider can't change the tab by accident */
    obj_set_scrollable(lv_tabview_get_content(s_tabview), false);

    lv_obj_t *t_scan   = make_page(lv_tabview_add_tab(s_tabview, TAB_NAMES[0]), 3);
    lv_obj_t *t_lights = make_page(lv_tabview_add_tab(s_tabview, TAB_NAMES[1]), 3);
    lv_obj_t *t_sound  = make_page(lv_tabview_add_tab(s_tabview, TAB_NAMES[2]), 2);
    lv_obj_t *t_disp   = lv_tabview_add_tab(s_tabview, TAB_NAMES[3]); /* laid out by build_display_page */
    lv_obj_t *t_sys    = make_page(lv_tabview_add_tab(s_tabview, TAB_NAMES[4]), 5);

    build_scan_page(t_scan);
    build_lights_page(t_lights);
    build_sound_page(t_sound);
    build_display_page(t_disp);
    build_system_page(t_sys);
    update_conn_labels();

    if (active_tab < 0 || active_tab >= TAB_COUNT) active_tab = 0;
    rail_select((uint32_t)active_tab);
    if (keep_scroll) {
        lv_obj_t *pg = (active_tab == 3 && s_disp_scroller) ? s_disp_scroller
                                                            : lv_obj_get_child(lv_tabview_get_content(s_tabview), active_tab);
        lv_obj_update_layout(s_cfg_scr);
        if (pg) lv_obj_scroll_to_y(pg, keep_scroll, LV_ANIM_OFF);
    }

    if (old) { /* rebuilding in place */
        lv_screen_load(s_cfg_scr);
        lv_obj_delete_async(old);
    }
}

/* =========================================================================
 *  PIN for opening Settings (6 digits, default 000000)
 *  Stored in settings.json as a SHA-256 hash, not the digits.
 *  Forgotten PIN: delete the "security" section from settings.json.
 * ========================================================================= */
#define PIN_LEN       6
#define PIN_MAX_TRIES 5
#define PIN_LOCK_S    30
#define PIN_DEFAULT   "000000"

typedef enum { PIN_UNLOCK, PIN_CURRENT, PIN_NEW, PIN_CONFIRM } pin_mode_t;
/* Modes that check the PIN: they share the wrong-try count and the lockout */
#define PIN_CHECKS(m) ((m) == PIN_UNLOCK || (m) == PIN_CURRENT)

static lv_obj_t *s_pin_box, *s_pin_title, *s_pin_msg, *s_pin_pad;
static lv_obj_t *s_pin_dots[PIN_LEN];
static char s_pin_buf[PIN_LEN + 1], s_pin_first[PIN_LEN + 1];
static int s_pin_n = 0;
static pin_mode_t s_pin_mode;
static int s_pin_fails = 0;
static uint32_t s_pin_lock_start = 0;        /* tick when the lockout began (survives closing the pad) */
static lv_timer_t *s_pin_lock_timer = NULL;

/* Compact SHA-256 (FIPS 180-4) for the PIN hash */
static void sha256_hex(const char *msg, char out[65]) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    size_t len = strlen(msg), total = ((len + 9 + 63) / 64) * 64;
    uint8_t buf[128] = { 0 };                  /* PIN messages are short: at most 2 blocks */
    if (total > sizeof(buf)) { out[0] = '\0'; return; }
    memcpy(buf, msg, len);
    buf[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) buf[total - 1 - i] = (uint8_t)(bits >> (8 * i));
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
    for (size_t blk = 0; blk < total; blk += 64) {
        uint32_t w[64], a[8];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[blk + 4 * i] << 24) | ((uint32_t)buf[blk + 4 * i + 1] << 16) |
                   ((uint32_t)buf[blk + 4 * i + 2] << 8) | buf[blk + 4 * i + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        memcpy(a, h, sizeof(a));
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = a[7] + (ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + K[i] + w[i];
            uint32_t t2 = (ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
            memmove(a + 1, a, 7 * sizeof(uint32_t));
            a[4] += t1;
            a[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) h[i] += a[i];
    }
#undef ROR
    for (int i = 0; i < 8; i++) snprintf(out + 8 * i, 9, "%08x", (unsigned)h[i]);
}

static void pin_hash(const char *pin, char out[65]) {
    char msg[64];
    snprintf(msg, sizeof(msg), "yonukiosk-pin:%s", pin);
    sha256_hex(msg, out);
}

static bool pin_matches(const char *pin) {
    char h[65], def[65];
    pin_hash(pin, h);
    if (s_ctx->pin_hash[0]) return strcmp(h, s_ctx->pin_hash) == 0;
    pin_hash(PIN_DEFAULT, def);                /* no PIN set yet: 000000 */
    return strcmp(h, def) == 0;
}

static void pin_close(void) {
    if (s_pin_lock_timer) { lv_timer_delete(s_pin_lock_timer); s_pin_lock_timer = NULL; }
    if (s_pin) { lv_obj_delete_async(s_pin); s_pin = NULL; }
}

static void pin_show_dots(void) {
    for (int i = 0; i < PIN_LEN; i++) {
        bool on = i < s_pin_n;
        lv_obj_set_style_bg_opa(s_pin_dots[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(s_pin_dots[i], lv_color_hex(on ? C_ACCENT : C_MUTED), 0);
    }
}

static void pin_set_text(const char *title, const char *msg, uint32_t msg_color) {
    if (title) lv_label_set_text(s_pin_title, title);
    lv_label_set_text(s_pin_msg, msg ? msg : "");
    lv_obj_set_style_text_color(s_pin_msg, lv_color_hex(msg_color), 0);
}

/* Wrong PIN: shake the box sideways */
static void pin_shake_exec(void *obj, int32_t v) {
    int32_t amp = SC(14) * (1000 - v) / 1000;
    lv_obj_set_style_translate_x((lv_obj_t *)obj, amp * lv_trigo_sin((int16_t)((v * 1440 / 1000) % 360)) / 32767, 0);
}
static void pin_shake(void) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_pin_box);
    lv_anim_set_values(&a, 0, 1000);
    lv_anim_set_duration(&a, 420);
    lv_anim_set_exec_cb(&a, pin_shake_exec);
    lv_anim_start(&a);
}

#define PIN_KEY_CANCEL 9 /* button id of "Cancel" in the keypad map */
static void pin_pad_lock(bool on) {
    for (uint32_t id = 0; id < 12; id++) {
        if (id == PIN_KEY_CANCEL) continue;
        if (on) lv_buttonmatrix_set_button_ctrl(s_pin_pad, id, LV_BUTTONMATRIX_CTRL_DISABLED);
        else lv_buttonmatrix_clear_button_ctrl(s_pin_pad, id, LV_BUTTONMATRIX_CTRL_DISABLED);
    }
}

static void pin_lock_tick(lv_timer_t *t) {
    LV_UNUSED(t);
    if (!s_pin) return;
    int32_t left = PIN_LOCK_S - (int32_t)(lv_tick_elaps(s_pin_lock_start) / 1000);
    if (left > 0) {
        char m[96];
        snprintf(m, sizeof(m), "Too many wrong tries.\nTry again in %d s, or tap Cancel to go back.", (int)left);
        pin_set_text(NULL, m, C_ERR);
        return;
    }
    lv_timer_delete(s_pin_lock_timer);
    s_pin_lock_timer = NULL;
    s_pin_fails = 0;
    pin_pad_lock(false);
    pin_set_text(NULL, "", C_MUTED);
}

/* Lockout: digits and backspace are disabled, Cancel stays usable so the kiosk
 * can go back to scanning. The countdown keeps running if the pad is closed, so
 * Cancel + reopen does not give more tries. */
static void pin_start_lockout(bool fresh) {
    if (fresh) s_pin_lock_start = lv_tick_get();
    pin_pad_lock(true);
    s_pin_lock_timer = lv_timer_create(pin_lock_tick, 250, NULL);
    pin_lock_tick(NULL);
}

/* All 6 digits typed */
static void pin_complete_cb(lv_timer_t *t) {
    LV_UNUSED(t);
    if (!s_pin) return;
    char entered[PIN_LEN + 1];
    memcpy(entered, s_pin_buf, sizeof(entered));
    s_pin_n = 0;
    s_pin_buf[0] = '\0';

    if (PIN_CHECKS(s_pin_mode)) {
        if (pin_matches(entered)) {
            s_pin_fails = 0;
            if (s_pin_mode == PIN_CURRENT) { /* changing the PIN: now ask for the new one */
                s_pin_mode = PIN_NEW;
                pin_set_text("Enter a new 6-digit PIN", "", C_MUTED);
                pin_show_dots();
                return;
            }
            pin_close();
            open_settings_now();
            return;
        }
        pin_shake();
        if (++s_pin_fails >= PIN_MAX_TRIES) {
            pin_start_lockout(true);
        } else {
            char m[64];
            snprintf(m, sizeof(m), "Wrong PIN. %d %s left.", PIN_MAX_TRIES - s_pin_fails,
                     PIN_MAX_TRIES - s_pin_fails == 1 ? "try" : "tries");
            pin_set_text(NULL, m, C_ERR);
        }
    } else if (s_pin_mode == PIN_NEW) {
        memcpy(s_pin_first, entered, sizeof(s_pin_first));
        s_pin_mode = PIN_CONFIRM;
        pin_set_text("Enter the new PIN again", "", C_MUTED);
    } else { /* PIN_CONFIRM */
        if (strcmp(entered, s_pin_first) == 0) {
            pin_hash(entered, s_ctx->pin_hash);
            pin_close();
            bool saved = scanner_config_save(s_ctx, SCANNER_CONFIG_FILE); /* save straight away */
            toast_show(saved ? TOAST_OK : TOAST_WARN, saved ? "PIN changed" : "PIN changed, but could not be saved");
            return;
        }
        pin_shake();
        s_pin_mode = PIN_NEW;
        pin_set_text("Enter a new 6-digit PIN", "The two PINs didn't match. Try again.", C_ERR);
    }
    pin_show_dots();
}

static void pin_key_cb(lv_event_t *e) {
    lv_obj_t *bm = lv_event_get_target_obj(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(bm);
    const char *txt = lv_buttonmatrix_get_button_text(bm, id);
    if (!txt || !s_pin) return;
    if (strcmp(txt, "Cancel") == 0) { pin_close(); return; } /* works during a lockout too */
    if (s_pin_lock_timer) return;
    if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
        if (s_pin_n > 0) s_pin_buf[--s_pin_n] = '\0';
    } else if (txt[0] >= '0' && txt[0] <= '9' && s_pin_n < PIN_LEN) {
        s_pin_buf[s_pin_n++] = txt[0];
        s_pin_buf[s_pin_n] = '\0';
        if (s_pin_n == PIN_LEN) { /* let the last dot show, then check */
            lv_timer_t *t = lv_timer_create(pin_complete_cb, 150, NULL);
            lv_timer_set_repeat_count(t, 1);
        }
    }
    if (PIN_CHECKS(s_pin_mode) && s_pin_n == 1 && s_pin_fails == 0) pin_set_text(NULL, "", C_MUTED);
    pin_show_dots();
}

static void pin_open(pin_mode_t mode) {
    if (s_pin) return;
    s_pin_mode = mode;
    s_pin_n = 0;
    s_pin_buf[0] = '\0';

    lv_display_t *disp = lv_display_get_default();
    int32_t w = lv_display_get_horizontal_resolution(disp);
    int32_t h = lv_display_get_vertical_resolution(disp);
    /* Short landscape screens (3.5"): text on the left, keypad on the right */
    bool side_by_side = w > h && (float)h / s_scale < 460.0f;

    s_pin = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_pin);
    lv_obj_set_size(s_pin, w, h);
    lv_obj_set_style_bg_opa(s_pin, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_pin, lv_color_hex(C_BG), 0);
    obj_set_clickable(s_pin, true);            /* block touches to the screen behind */
    lv_obj_set_flex_flow(s_pin, side_by_side ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_pin, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(s_pin, SC(16), 0);
    lv_obj_set_style_pad_gap(s_pin, side_by_side ? SC(28) : SC(20), 0);

    /* Title, dots and message */
    s_pin_box = make_plain(s_pin);
    lv_obj_set_flex_flow(s_pin_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_pin_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_pin_box, SC(16), 0);
    if (side_by_side) lv_obj_set_width(s_pin_box, LV_MIN(SC(200), w / 2 - SC(40)));
    s_pin_title = make_label(s_pin_box, mode == PIN_UNLOCK ? "Enter PIN" : mode == PIN_CURRENT ? "Enter the current PIN"
                                                                                     : "Enter a new 6-digit PIN",
                             s_font_title, C_TEXT);
    lv_obj_set_style_text_align(s_pin_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_pin_title, LV_LABEL_LONG_WRAP);
    if (side_by_side) lv_obj_set_width(s_pin_title, lv_pct(100));
    lv_obj_t *dots = make_plain(s_pin_box);
    lv_obj_set_flex_flow(dots, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(dots, SC(12), 0);
    for (int i = 0; i < PIN_LEN; i++) {
        s_pin_dots[i] = make_plain(dots);
        lv_obj_set_size(s_pin_dots[i], SC(16), SC(16));
        lv_obj_set_style_radius(s_pin_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_pin_dots[i], lv_color_hex(C_ACCENT), 0);
        lv_obj_set_style_border_width(s_pin_dots[i], SC(2), 0);
    }
    s_pin_msg = make_label(s_pin_box, mode == PIN_UNLOCK ? "to open Settings" : mode == PIN_CURRENT ? "to change the PIN" : "",
                           s_font_small, C_MUTED);
    lv_obj_set_style_text_align(s_pin_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_pin_msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_pin_msg, side_by_side ? lv_pct(100) : LV_MIN(SC(320), w - SC(32)));

    /* Keypad: big keys, at least 48 dp */
    static const char *const MAP[] = { "1", "2", "3", "\n", "4", "5", "6", "\n", "7", "8", "9", "\n",
                                       "Cancel", "0", LV_SYMBOL_BACKSPACE, "" };
    s_pin_pad = lv_buttonmatrix_create(s_pin);
    lv_buttonmatrix_set_map(s_pin_pad, MAP);
    int32_t key_h = side_by_side ? LV_MIN(SC(58), (h - SC(32) - 3 * SC(8)) / 4) : SC(64);
    lv_obj_set_size(s_pin_pad, side_by_side ? LV_MIN(SC(300), w / 2) : LV_MIN(SC(340), w - SC(32)),
                    4 * key_h + 3 * SC(8));
    lv_obj_set_style_bg_opa(s_pin_pad, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_pin_pad, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_pin_pad, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_gap(s_pin_pad, SC(8), LV_PART_MAIN);
    lv_obj_set_style_outline_width(s_pin_pad, 0, LV_PART_MAIN | LV_STATE_FOCUS_KEY);
    lv_obj_set_style_radius(s_pin_pad, SC(14), LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(s_pin_pad, 0, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(s_pin_pad, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_pin_pad, lv_color_hex(C_CARD), LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_pin_pad, lv_color_hex(C_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_pin_pad, s_font_title, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_pin_pad, lv_color_hex(C_ACCENT), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(s_pin_pad, lv_color_hex(C_ON_ACCENT), LV_PART_ITEMS | LV_STATE_PRESSED);
    /* Locked keys: faded, so Cancel stands out as the one that still works */
    no_grey_out(s_pin_pad, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_bg_color(s_pin_pad, lv_color_hex(C_CARD), LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(s_pin_pad, LV_OPA_40, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_text_color(s_pin_pad, lv_color_hex(C_MUTED), LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_text_opa(s_pin_pad, LV_OPA_50, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_pin_pad, pin_key_cb, LV_EVENT_VALUE_CHANGED, NULL);

    pin_show_dots();
    if (PIN_CHECKS(mode) && s_pin_fails >= PIN_MAX_TRIES) pin_start_lockout(false); /* still locked out: countdown continues */
}

static void change_pin_btn_cb(lv_event_t *e) {
    LV_UNUSED(e);
    pin_open(PIN_CURRENT); /* the current PIN first, then the new one twice */
}

/* =========================================================================
 *  Public API
 * ========================================================================= */
void scanner_config_init(scanner_config_ctx_t *ctx, int serial_fd) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->serial_fd = serial_fd;
    set_scanner_factory_defaults(ctx); /* what the scanner does out of the box */

    ctx->ui_style.bg_color_hex = THEMES[0].bg;
    ctx->ui_style.surface_color_hex = THEMES[0].surface;
    ctx->ui_style.accent_color_hex = THEMES[0].accent;
    ctx->ui_style.text_color_hex = THEMES[0].text;
    ctx->ui_style.text_size_px = 0; /* Auto: as big as fits */
    ctx->result_hold_ms = 4000;
    ctx->screensaver_enabled = true;
    ctx->screensaver_ms = 5 * 60000u;
    ctx->card_reader_enabled = true;
    ctx->visit_s = 20;
    ctx->settings_scale_pct = 100;

    scanner_config_load(ctx, SCANNER_CONFIG_FILE);

    /* If another baud rate was saved, open the host side at that speed too */
    if (ctx->baud_rate != SCANNER_BAUD_9600) apply_host_baud_rate(serial_fd, ctx->baud_rate);
    s_ctx = ctx;
    check_start(ctx, true); /* put the scanner on these settings; replies come through scanner_config_rx_filter() */
}

void scanner_config_set_serial_fd(scanner_config_ctx_t *ctx, int serial_fd) {
    if (!ctx || ctx->serial_fd == serial_fd) return;
    bool was_open = ctx->serial_fd >= 0;
    ctx->serial_fd = serial_fd;
    s_rx_acc_len = 0;
    s_probe_pending = false;
    s_link = (serial_fd >= 0) ? SCANNER_LINK_OK : SCANNER_LINK_DISCONNECTED;
    if (serial_fd >= 0) {
        s_last_rx_tick = lv_tick_get();
        if (ctx->baud_rate != SCANNER_BAUD_9600) apply_host_baud_rate(serial_fd, ctx->baud_rate);
        check_start(ctx, true); /* it may have been changed by another device while away */
        if (s_cfg_scr && !was_open) toast_show(TOAST_OK, "Scanner connected");
    } else {
        s_sync = SYNC_IDLE;
        s_collecting = false;
        s_quiet_check = false;
        /* Dropped off within 10 s of a correction: the scanner probably restarts when
         * it gets one of these settings. Stop correcting so it can't loop. */
        if (s_any_pushed && lv_tick_elaps(s_last_push_tick) < 3000 && s_ctx &&
            !auto_skipped(s_ctx, s_last_sent_prefix, s_last_sent_param)) {
            /* Dropped off right after this setting (e.g. it switched the scanner's USB mode) */
            uint16_t key = (uint16_t)((s_last_sent_prefix << 8) | s_last_sent_param);
            if (s_run_skip_n < 8) s_run_skip[s_run_skip_n++] = key;
            if (key_find(s_ctx->auto_suspect, s_ctx->auto_suspect_n, key) >= 0) {
                key_remove(s_ctx->auto_suspect, &s_ctx->auto_suspect_n, key);
                if (s_ctx->auto_skip_n < 8) s_ctx->auto_skip[s_ctx->auto_skip_n++] = key;
                SCANNER_LOG("[scanner] the scanner disconnected right after \"%s\" was sent, again: "
                                "it won't be sent automatically any more\n", s_last_sent_title);
            } else {
                if (s_ctx->auto_suspect_n < 8) s_ctx->auto_suspect[s_ctx->auto_suspect_n++] = key;
                SCANNER_LOG("[scanner] the scanner disconnected right after \"%s\" was sent: "
                                "it won't be sent again until the app restarts\n", s_last_sent_title);
            }
            scanner_config_save(s_ctx, SCANNER_CONFIG_FILE);
        }
        if (s_any_pushed && !s_auto_paused && lv_tick_elaps(s_last_push_tick) < 10000) {
            /* Dropped off right after a correction. One restart can be the scanner
             * applying it; three in a row means it loops, so stop correcting. */
            if (++s_drop_streak >= 3) {
                s_auto_paused = true;
                SCANNER_LOG("[scanner] the scanner restarted after settings were sent, 3 times in a row: "
                                "automatic correction paused until the app restarts\n");
            }
        }
        if (s_push_timer) { lv_timer_delete(s_push_timer); s_push_timer = NULL; }
        if (s_cfg_scr && was_open) toast_show(TOAST_ERR, "Scanner disconnected");
    }
    update_conn_labels();
}

/* Called once the PIN was entered correctly */
static void open_settings_now(void) {
    s_dirty = false;
    build_screen(0);
    scanner_config_check_scanner(s_ctx); /* show what the scanner uses now */
    if (!s_poll_timer) s_poll_timer = lv_timer_create(settings_poll_cb, SETTINGS_POLL_MS, NULL);
    lv_screen_load_anim(s_cfg_scr, LV_SCR_LOAD_ANIM_MOVE_LEFT, 220, 0, false);
}

void scanner_config_open(scanner_config_ctx_t *ctx, lv_obj_t *parent_scr) {
    if (!ctx || s_cfg_scr || s_pin) return;
    s_ctx = ctx;
    s_return_scr = parent_scr ? parent_scr : lv_screen_active();
    style_setup();
    pin_open(PIN_UNLOCK); /* settings open only after the PIN */
}

bool scanner_config_is_open(void) {
    return s_cfg_scr != NULL || s_pin != NULL; /* settings screen or its PIN pad */
}

void scanner_config_notify_scan(const char *barcode) {
    if (!s_cfg_scr || !barcode || !barcode[0]) return;
    toast_show(TOAST_INFO, "Scanned: %s", barcode);
}

void scanner_config_apply_ui_style(scanner_config_ctx_t *ctx, lv_obj_t *target_scr) {
    if (!ctx || !target_scr) return;
    lv_obj_set_style_bg_color(target_scr, lv_color_hex(ctx->ui_style.bg_color_hex), 0);
    lv_obj_set_style_text_color(target_scr, lv_color_hex(ctx->ui_style.text_color_hex), 0);
}

/* ---------- Saving and loading settings ---------- */
static void mkdir_parent(const char *path) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return;
    *slash = '\0';
    for (char *p = dir + 1; *p; p++) { /* like mkdir -p */
        if (*p == '/') {
            *p = '\0';
            mkdir(dir, 0755);
            *p = '/';
        }
    }
    mkdir(dir, 0755);
}

/* ---- Settings file (JSON, via json-c) ----
 * Values are stored as words ("continuous", "auto", "#1E1E2E") so the file can
 * be read and edited by hand. Missing or unknown values keep their defaults. */
static const char *const J_MODE[]     = { "trigger", "hold", "continuous", "auto_sense", "touch_screen" };
static const char *const J_DUP[]      = { "off", "0.5s", "1s", "3s", "5s", "7s", "once" };
static const char *const J_TIMEOUT[]  = { "3s", "5s", "10s", "20s", "never" };
static const char *const J_SENS[]     = { "high", "medium", "low" };          /* stored 1..3 */
static const char *const J_STABLE[]   = { "0.3s", "0.5s", "1s" };
static const char *const J_LIGHT[]    = { "auto", "on", "off" };
static const char *const J_VOLUME[]   = { "low", "medium", "high" };          /* stored 1..3 */
static const char *const J_SIZE[]     = { "S", "M", "L", "XL", "XXL" };       /* SCALE_PCT order */
static const int BAUD_BPS[SCANNER_BAUD_COUNT] = { 9600, 19200, 38400, 57600, 115200 };

static const char *j_word(const char *const *words, int n, int idx) {
    return (idx >= 0 && idx < n) ? words[idx] : words[0];
}

/* Index of `word` in `words`, or -1 */
static int j_index(const char *const *words, int n, const char *word) {
    if (!word) return -1;
    for (int i = 0; i < n; i++) if (strcmp(words[i], word) == 0) return i;
    return -1;
}

static void j_color(json_object *o, const char *key, uint32_t hex) {
    char buf[8];
    snprintf(buf, sizeof(buf), "#%06X", (unsigned)(hex & 0xFFFFFFu));
    json_object_object_add(o, key, json_object_new_string(buf));
}

bool scanner_config_save(const scanner_config_ctx_t *ctx, const char *path) {
    if (!ctx || !path) return false;
    mkdir_parent(path);

    json_object *root = json_object_new_object();
    json_object_object_add(root, "version", json_object_new_int(1));

    json_object *sc = json_object_new_object();
    json_object_object_add(sc, "read_mode", json_object_new_string(j_word(J_MODE, 5, ctx->read_mode)));
    json_object_object_add(sc, "duplicate_filter", json_object_new_string(j_word(J_DUP, 7, ctx->same_code_interval)));
    json_object_object_add(sc, "scan_timeout", json_object_new_string(j_word(J_TIMEOUT, 5, ctx->scan_timeout_idx)));
    json_object_object_add(sc, "pause_between_reads_ms", json_object_new_int(ctx->break_time_ds * 100));
    json_object_object_add(sc, "sensitivity", json_object_new_string(j_word(J_SENS, 3, ctx->sensitivity - 1)));
    json_object_object_add(sc, "wait_before_reading", json_object_new_string(j_word(J_STABLE, 3, ctx->stable_time_idx)));
    json_object *bc = json_object_new_object();
    json_object_object_add(bc, "1d", json_object_new_boolean(ctx->codes_1d));
    json_object_object_add(bc, "qr_code", json_object_new_boolean(ctx->codes_qr));
    json_object_object_add(bc, "data_matrix", json_object_new_boolean(ctx->codes_datamatrix));
    json_object_object_add(bc, "pdf417", json_object_new_boolean(ctx->codes_pdf417));
    json_object_object_add(sc, "barcode_types", bc);
    json_object *skip = json_object_new_array();
    for (int i = 0; i < ctx->auto_skip_n && i < 8; i++) {
        char k[8];
        snprintf(k, sizeof(k), "%04X", ctx->auto_skip[i]);
        json_object_array_add(skip, json_object_new_string(k));
    }
    json_object_object_add(sc, "auto_correct_skip", skip); /* settings the automatic check won't send */
    json_object *sus = json_object_new_array();
    for (int i = 0; i < ctx->auto_suspect_n && i < 8; i++) {
        char k[8];
        snprintf(k, sizeof(k), "%04X", ctx->auto_suspect[i]);
        json_object_array_add(sus, json_object_new_string(k));
    }
    json_object_object_add(sc, "auto_correct_suspect", sus); /* dropped off once after these */
    json_object_object_add(root, "scanner", sc);

    json_object *li = json_object_new_object();
    json_object_object_add(li, "illumination", json_object_new_string(j_word(J_LIGHT, 3, ctx->lighting_mode)));
    json_object_object_add(li, "aiming_light", json_object_new_string(j_word(J_LIGHT, 3, ctx->aimer_mode)));
    json_object_object_add(li, "aiming_light_blink", json_object_new_boolean(ctx->aimer_blink));
    json_object_object_add(li, "good_read_light", json_object_new_boolean(ctx->good_read_led));
    json_object_object_add(root, "lights", li);

    json_object *so = json_object_new_object();
    json_object_object_add(so, "muted", json_object_new_boolean(ctx->muted));
    json_object_object_add(so, "volume", json_object_new_string(j_word(J_VOLUME, 3, ctx->buzzer_level - 1)));
    json_object_object_add(so, "good_read_beep", json_object_new_boolean(ctx->good_read_prompt_enabled));
    json_object_object_add(so, "power_on_beep", json_object_new_boolean(ctx->startup_beep));
    json_object_object_add(root, "sound", so);

    json_object *sy = json_object_new_object();
    json_object_object_add(sy, "baud_rate", json_object_new_int(BAUD_BPS[ctx->baud_rate < SCANNER_BAUD_COUNT ? ctx->baud_rate : 0]));
    json_object_object_add(sy, "setup_barcodes", json_object_new_boolean(ctx->setup_codes_enabled));
    json_object_object_add(root, "system", sy);

    json_object *di = json_object_new_object();
    json_object *th = json_object_new_object();
    j_color(th, "background", ctx->ui_style.bg_color_hex);
    j_color(th, "card", ctx->ui_style.surface_color_hex);
    j_color(th, "accent", ctx->ui_style.accent_color_hex);
    j_color(th, "text", ctx->ui_style.text_color_hex);
    json_object_object_add(di, "colors", th);
    if (ctx->ui_style.text_size_px == 0) json_object_object_add(di, "text_size", json_object_new_string("auto"));
    else json_object_object_add(di, "text_size", json_object_new_int(ctx->ui_style.text_size_px));
    json_object_object_add(di, "result_hold_ms", json_object_new_int((int)ctx->result_hold_ms));
    int size_idx = 1;
    for (int i = 0; i < SCALE_OPT_COUNT; i++) if (SCALE_PCT[i] == ctx->settings_scale_pct) size_idx = i;
    json_object_object_add(di, "interface_size", json_object_new_string(J_SIZE[size_idx]));
    json_object *ss = json_object_new_object();
    json_object_object_add(ss, "enabled", json_object_new_boolean(ctx->screensaver_enabled));
    json_object_object_add(ss, "wait_min", json_object_new_int((int)(ctx->screensaver_ms / 60000u)));
    json_object_object_add(di, "screen_saver", ss);
    json_object_object_add(root, "display", di);

    json_object *cr = json_object_new_object();
    json_object_object_add(cr, "enabled", json_object_new_boolean(ctx->card_reader_enabled));
    json_object_object_add(cr, "visit_seconds", json_object_new_int(ctx->visit_s));
    json_object_object_add(root, "card_reader", cr);

    if (ctx->pin_hash[0]) { /* only once a PIN was set; otherwise the default 000000 applies */
        json_object *se = json_object_new_object();
        json_object_object_add(se, "pin_sha256", json_object_new_string(ctx->pin_hash));
        json_object_object_add(root, "security", se);
    }

    /* Write to .tmp, then rename: a power cut can't leave a half-written file */
    char tmp[272];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    const char *text = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED | JSON_C_TO_STRING_NOSLASHESCAPE);
    bool ok = false;
    FILE *f = fopen(tmp, "w");
    if (f) {
        ok = fputs(text, f) >= 0 && fputc('\n', f) != EOF && fflush(f) == 0;
        fsync(fileno(f));
        ok = (fclose(f) == 0) && ok;
        if (!ok || rename(tmp, path) != 0) { unlink(tmp); ok = false; }
    }
    json_object_put(root);
    return ok;
}

/* Small readers: change the field only if the value is present and valid */
static json_object *j_get(json_object *o, const char *key) {
    json_object *v = NULL;
    return (o && json_object_object_get_ex(o, key, &v)) ? v : NULL;
}
static const char *j_str(json_object *o, const char *key) {
    json_object *v = j_get(o, key);
    return (v && json_object_is_type(v, json_type_string)) ? json_object_get_string(v) : NULL;
}
static void j_bool(json_object *o, const char *key, bool *out) {
    json_object *v = j_get(o, key);
    if (v && json_object_is_type(v, json_type_boolean)) *out = json_object_get_boolean(v);
}
/* A list like ["F2FA", "0089"] of (prefix << 8) | param, at most 8 */
static void j_keys(json_object *arr, uint16_t *out, uint8_t *n) {
    if (!arr || !json_object_is_type(arr, json_type_array)) return;
    *n = 0;
    for (size_t k = 0; k < json_object_array_length(arr) && *n < 8; k++) {
        const char *str = json_object_get_string(json_object_array_get_idx(arr, k));
        unsigned v;
        if (str && sscanf(str, "%x", &v) == 1 && v <= 0xFFFF) out[(*n)++] = (uint16_t)v;
    }
}

static bool j_int(json_object *o, const char *key, int lo, int hi, int *out) {
    json_object *v = j_get(o, key);
    if (!v || !json_object_is_type(v, json_type_int)) return false;
    int n = json_object_get_int(v);
    if (n < lo || n > hi) return false;
    *out = n;
    return true;
}
static void j_read_color(json_object *o, const char *key, uint32_t *out) {
    const char *s = j_str(o, key);
    if (s && s[0] == '#' && strlen(s) == 7 && strspn(s + 1, "0123456789abcdefABCDEF") == 6) {
        *out = (uint32_t)strtoul(s + 1, NULL, 16);
    }
}

bool scanner_config_load(scanner_config_ctx_t *ctx, const char *path) {
    if (!ctx || !path) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false; /* no file yet: keep the defaults */
    char text[16384];
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = '\0';

    enum json_tokener_error err = json_tokener_success;
    json_object *root = json_tokener_parse_verbose(text, &err);
    if (!root || !json_object_is_type(root, json_type_object)) {
        /* Broken file (e.g. a typo after editing by hand): keep it as .bad so
         * it isn't lost when settings are next saved, and use the defaults */
        char bad[272];
        snprintf(bad, sizeof(bad), "%s.bad", path);
        rename(path, bad);
        SCANNER_LOG("[scanner_config] %s is not valid JSON (%s); moved to %s, using defaults\n",
                path, json_tokener_error_desc(err), bad);
        if (root) json_object_put(root);
        return false;
    }

    int i;
    json_object *sc = j_get(root, "scanner");
    if ((i = j_index(J_MODE, 5, j_str(sc, "read_mode"))) >= 0) ctx->read_mode = (scanner_read_mode_t)i;
    if ((i = j_index(J_DUP, 7, j_str(sc, "duplicate_filter"))) >= 0) ctx->same_code_interval = (scanner_same_code_interval_t)i;
    if ((i = j_index(J_TIMEOUT, 5, j_str(sc, "scan_timeout"))) >= 0) ctx->scan_timeout_idx = (uint8_t)i;
    if (j_int(sc, "pause_between_reads_ms", 0, 9900, &i)) ctx->break_time_ds = (uint8_t)(i / 100);
    if ((i = j_index(J_SENS, 3, j_str(sc, "sensitivity"))) >= 0) ctx->sensitivity = (uint8_t)(i + 1);
    if ((i = j_index(J_STABLE, 3, j_str(sc, "wait_before_reading"))) >= 0) ctx->stable_time_idx = (uint8_t)i;
    json_object *bc = j_get(sc, "barcode_types");
    j_bool(bc, "1d", &ctx->codes_1d);
    j_bool(bc, "qr_code", &ctx->codes_qr);
    j_bool(bc, "data_matrix", &ctx->codes_datamatrix);
    j_bool(bc, "pdf417", &ctx->codes_pdf417);
    j_keys(j_get(sc, "auto_correct_skip"), ctx->auto_skip, &ctx->auto_skip_n);
    j_keys(j_get(sc, "auto_correct_suspect"), ctx->auto_suspect, &ctx->auto_suspect_n);

    json_object *li = j_get(root, "lights");
    if ((i = j_index(J_LIGHT, 3, j_str(li, "illumination"))) >= 0) ctx->lighting_mode = (scanner_light_mode_t)i;
    if ((i = j_index(J_LIGHT, 3, j_str(li, "aiming_light"))) >= 0) ctx->aimer_mode = (scanner_light_mode_t)i;
    j_bool(li, "aiming_light_blink", &ctx->aimer_blink);
    j_bool(li, "good_read_light", &ctx->good_read_led);

    json_object *so = j_get(root, "sound");
    j_bool(so, "muted", &ctx->muted);
    if ((i = j_index(J_VOLUME, 3, j_str(so, "volume"))) >= 0) ctx->buzzer_level = (uint8_t)(i + 1);
    j_bool(so, "good_read_beep", &ctx->good_read_prompt_enabled);
    j_bool(so, "power_on_beep", &ctx->startup_beep);

    json_object *sy = j_get(root, "system");
    if (j_int(sy, "baud_rate", 0, 1000000, &i)) {
        for (int b = 0; b < SCANNER_BAUD_COUNT; b++) if (BAUD_BPS[b] == i) ctx->baud_rate = (scanner_baud_rate_t)b;
    }
    j_bool(sy, "setup_barcodes", &ctx->setup_codes_enabled);

    json_object *di = j_get(root, "display");
    json_object *th = j_get(di, "colors");
    j_read_color(th, "background", &ctx->ui_style.bg_color_hex);
    j_read_color(th, "card", &ctx->ui_style.surface_color_hex);
    j_read_color(th, "accent", &ctx->ui_style.accent_color_hex);
    j_read_color(th, "text", &ctx->ui_style.text_color_hex);
    const char *ts = j_str(di, "text_size");
    if (ts && strcmp(ts, "auto") == 0) ctx->ui_style.text_size_px = 0;
    else if (j_int(di, "text_size", 8, 120, &i)) ctx->ui_style.text_size_px = (uint8_t)i;
    if (j_int(di, "result_hold_ms", 0, 600000, &i)) ctx->result_hold_ms = (uint32_t)i;
    if ((i = j_index(J_SIZE, SCALE_OPT_COUNT, j_str(di, "interface_size"))) >= 0) ctx->settings_scale_pct = SCALE_PCT[i];
    json_object *ss = j_get(di, "screen_saver");
    j_bool(ss, "enabled", &ctx->screensaver_enabled);
    if (j_int(ss, "wait_min", 1, 240, &i)) ctx->screensaver_ms = (uint32_t)i * 60000u;
    json_object *cr = j_get(root, "card_reader");
    j_bool(cr, "enabled", &ctx->card_reader_enabled);
    if (j_int(cr, "visit_seconds", 5, 255, &i)) ctx->visit_s = (uint8_t)i;

    const char *ph = j_str(j_get(root, "security"), "pin_sha256");
    if (ph && strlen(ph) == 64 && strspn(ph, "0123456789abcdef") == 64) snprintf(ctx->pin_hash, sizeof(ctx->pin_hash), "%s", ph);

    json_object_put(root);
    return true;
}
