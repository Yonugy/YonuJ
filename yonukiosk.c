#include "yonukiosk.h"
#include "lvgl/lvgl.h"
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <linux/vt.h>
#include <linux/kd.h>
#include <signal.h>
#include <stdlib.h>
#include <errno.h>
#include <ctype.h>
#include <dirent.h>
#include <linux/input.h>
#include "scanner_config.h"
#include "scan_log.h"

#include "clock_font.h"   /* big sharp digits for the screen saver clock */

// UI Widgets for Full-Screen Layout (1920x1080)
// static lv_obj_t * ta_barcode;
// static lv_obj_t * table_log;
static lv_obj_t * main_screen = NULL;
#define KIOSK_TITLE "YonuKiosk Inventory Tracker"
static lv_obj_t * lbl_title = NULL;
static lv_obj_t * lbl_clock = NULL;  /* live date and time under the title */
static lv_obj_t * lbl_status;
static lv_obj_t * card_code;
static lv_obj_t * lbl_code;
static lv_obj_t * lbl_hint;       /* line under the code: instructions or read time */
static lv_obj_t * lbl_caption;    /* small heading above the code: READY / CHECKED OUT / CHECKED IN */
static lv_obj_t * lbl_detail;     /* check-in: how long the item was out */
static scan_result_t last_result; /* what the last scan did (check in / out) */
static bool detail_visible = false;
static lv_obj_t * status_led;
static lv_obj_t * status_chip;
static lv_obj_t * cfg_btn;
static lv_obj_t * hold_bar;       /* shrinks while a result is on screen */
static lv_timer_t * clear_code_timer = NULL;

/* Responsive sizing: everything is in dp (1 dp = 1 px on a 3.5" 480x320).
 * K() converts to px using the screen's physical size, so the kiosk looks the
 * same on 3.5" to 10" panels. */
static float ui_k = 1.0f;
#define K(v) ((int32_t)((v) * ui_k + 0.5f))

typedef enum { KIOSK_IDLE, KIOSK_SCANNED, KIOSK_OFFLINE, KIOSK_NO_RESPONSE, KIOSK_SCANNING } kiosk_state_t;
static kiosk_state_t kiosk_state = KIOSK_IDLE;
static char last_code[128];
static char offline_port[64];   /* serial port path, also used to reconnect */
static bool scanner_silent = false; /* port open, but the scanner stopped answering */
static bool checking_link = false;  /* status chip tapped: re-checking the connection */
static bool last_scan_missed = false; /* touch mode: the last scan timed out without a code */
static lv_obj_t * status_spin;      /* rotating icon shown while checking */
static lv_timer_t * scan_timeout_timer = NULL;

/* ---- Card reader visits (see "Card reader" further down) ----
 * With the card reader on, a visit starts with a card tap; the items scanned
 * during it are checked out to (or returned by) that card. */
#define VISIT_MAX 40
typedef enum { ROW_OUT, ROW_IN, ROW_ALREADY, ROW_REPEAT } visit_row_kind_t;
typedef struct {
    char code[48];
    visit_row_kind_t kind;
    long long out_ms, in_ms;
    bool saved;
} visit_row_t;
static int card_fd = -1;                /* the card reader's input device, -1 = not found */
static bool visit_active = false;
static char visit_card[40];
static visit_row_t visit_rows[VISIT_MAX]; /* oldest first */
static int visit_n = 0, visit_outs = 0, visit_ins = 0;
static uint32_t visit_last_tick = 0;      /* last scan: the visit ends visit_s after it */
static bool visit_card_ok = true;         /* card check: authorized or not */
static char visit_card_err[64];           /* why not, e.g. "invalid card" ("" if authorized) */
static bool summary_shown = false;        /* "ALL DONE" after a visit */
static bool card_first = false;           /* an item was scanned before a card was tapped */
static char card_first_code[48];
static int32_t card_text_dp = 0;          /* size of the big line between visits (0 = default) */
static lv_obj_t * card_icon = NULL;       /* card picture above "TAP YOUR CARD" */
static lv_obj_t * visit_view = NULL;      /* the visit: who, list, buttons, countdown */
static lv_obj_t * visit_icon, * visit_who, * visit_sub, * visit_list, * visit_bar, * visit_left;
static lv_obj_t * visit_type_btn, * visit_done_btn;
static lv_obj_t * type_btn;               /* "Can't scan? Type the code" (see below) */
static void visit_apply_style(void);
static int32_t card_pad = 0, card_pad_btn = 0; /* card bottom padding without / with the type button */
static void visit_render(void);
static void set_card_icon_color(lv_obj_t * icon, uint32_t col);

/* Status colours: pastel on dark themes, deeper shades on light themes so they stay readable */
#define COLOR_OK   (scanner_config_is_light_theme(&scanner_cfg_ctx) ? 0x15803D : 0xA6E3A1)
#define COLOR_ERR  (scanner_config_is_light_theme(&scanner_cfg_ctx) ? 0xDC2626 : 0xF38BA8)
#define COLOR_OUT  COLOR_OK                                                                 /* checked out: green */
#define COLOR_IN   (scanner_config_is_light_theme(&scanner_cfg_ctx) ? 0xB45309 : 0xFAB387) /* checked in: orange */

/* LVGL 9.6 replaced lv_obj_add_flag()/lv_obj_remove_flag() with per-flag setters */
#if LVGL_VERSION_MAJOR > 9 || (LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR >= 6)
#define kiosk_set_hidden(o, en)        lv_obj_set_hidden((o), (en))
#define kiosk_set_clickable(o, en)     lv_obj_set_clickable((o), (en))
#define kiosk_set_ignore_layout(o, en) lv_obj_set_ignore_layout((o), (en))
#define kiosk_is_hidden(o)             lv_obj_is_hidden(o)
#else
#define kiosk_set_hidden(o, en)        ((en) ? lv_obj_add_flag((o), LV_OBJ_FLAG_HIDDEN) : lv_obj_remove_flag((o), LV_OBJ_FLAG_HIDDEN))
#define kiosk_set_clickable(o, en)     ((en) ? lv_obj_add_flag((o), LV_OBJ_FLAG_CLICKABLE) : lv_obj_remove_flag((o), LV_OBJ_FLAG_CLICKABLE))
#define kiosk_set_ignore_layout(o, en) ((en) ? lv_obj_add_flag((o), LV_OBJ_FLAG_IGNORE_LAYOUT) : lv_obj_remove_flag((o), LV_OBJ_FLAG_IGNORE_LAYOUT))
#define kiosk_is_hidden(o)             lv_obj_has_flag((o), LV_OBJ_FLAG_HIDDEN)
#endif

// Serial Communication Variables
static int serial_fd = -1;
static char rx_buffer[128];
static int rx_index = 0;
static int tty_fd = -1;

static scanner_config_ctx_t scanner_cfg_ctx;
static bool touch_mode(void) { return scanner_cfg_ctx.read_mode == SCANNER_MODE_HOST; }
// static const char *MAIN_CFG_BTN_MAP[] = { LV_SYMBOL_SETTINGS " CFG", NULL };

// Scanner Mode Definition
typedef enum {
    MODE_TRIGGER,
    MODE_HOLD,
    MODE_CONTINUOUS
} scanner_mode_t;

// Structure to track active items & their row mapping in the table (In-Memory)
#define YONUEYE_MAX_ITEMS 100
typedef struct {
    char barcode[32];
    time_t checkin_time;
    int row_index;
    int active;
} yonueye_tracked_item_t;

// static yonueye_tracked_item_t item_database[YONUEYE_MAX_ITEMS];
#define MAX_TABLE_ROWS 100
// static int active_row_count = 0;

// static scanner_mode_t current_mode = MODE_TRIGGER;

// static lv_obj_t * mode_btn;
// static lv_obj_t * mode_lbl;

extern bool is_mpi3511_display(void);

static const lv_font_t * font_dp(int32_t dp) {
    return scanner_config_get_font((uint8_t)LV_MIN(K(dp), 255));
}

/* Pick the biggest font that fits the code in the card (long codes wrap, then shrink).
 * When even the largest enabled font leaves lots of room (big screens), the label
 * is zoomed up to 2.5x so the code still fills the card. */
static void fit_code_font(void) {
    if (!lbl_code || !card_code) return;
    lv_obj_update_layout(card_code);
    int32_t max_w = lv_obj_get_content_width(card_code);
    /* leave room for caption + hint (+ the duration line on check-out) */
    bool detail = detail_visible;
    int32_t max_h = lv_obj_get_content_height(card_code) - (detail ? K(150) : K(96));
    if (card_icon && !kiosk_is_hidden(card_icon)) max_h -= lv_obj_get_height(card_icon) + K(16);
    if (max_h < K(24)) max_h = K(24);
    uint8_t size_dp = scanner_cfg_ctx.ui_style.text_size_px;
    int32_t want = size_dp ? K(size_dp) : 10000;                 /* 0 = Auto: biggest that fits */
    if (kiosk_state != KIOSK_SCANNED) want = LV_MIN(want, K(card_text_dp ? card_text_dp : 28)); /* placeholder text stays modest */

    const char * txt = lv_label_get_text(lbl_code);
    const lv_font_t * font = scanner_config_fit_font(txt, LV_MIN(want, 255), max_w, max_h);
    lv_obj_set_style_text_font(lbl_code, font, 0);

    /* Reset any zoom from the previous code */
    lv_obj_set_width(lbl_code, lv_pct(100));
    lv_obj_set_style_transform_scale(lbl_code, LV_SCALE_NONE, 0);
    lv_obj_set_style_pad_ver(lbl_code, 0, 0);

    /* Zoom only a single-line code, and only past the largest font */
    lv_point_t sz;
    lv_text_get_size(&sz, txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t font_px = lv_font_get_line_height(font);
    if (sz.x <= 0 || sz.y <= 0 || sz.x > max_w || want <= font_px) return;
    float zoom = (float)max_w * 0.9f / (float)sz.x;
    float zh = (float)max_h / (float)sz.y;
    float zw = (float)want / (float)font_px;
    if (zh < zoom) zoom = zh;
    if (zw < zoom) zoom = zw;
    if (zoom > 2.5f) zoom = 2.5f;
    if (zoom < 1.1f) return;

    lv_obj_set_width(lbl_code, LV_SIZE_CONTENT);
    lv_obj_set_style_transform_pivot_x(lbl_code, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(lbl_code, lv_pct(50), 0);
    lv_obj_set_style_transform_scale(lbl_code, (int32_t)(zoom * LV_SCALE_NONE), 0);
    /* Zoom doesn't change layout size, so pad the label to keep space for the bigger text */
    lv_obj_set_style_pad_ver(lbl_code, (int32_t)((float)sz.y * (zoom - 1.0f) / 2.0f) + 1, 0);
}

/* Apply colours and text for the current state */
/* "07 Dec 2026, 14:32:05" from ms since 1970 (month as a word: no 07/12 vs 12/07 mix-up) */
static void fmt_clock(long long ms, char * out, size_t n) {
    static const char * const MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    time_t t = (time_t)(ms / 1000);
    struct tm lt;
    localtime_r(&t, &lt);
    snprintf(out, n, "%02d %s %04d, %02d:%02d:%02d", lt.tm_mday, MON[lt.tm_mon % 12], lt.tm_year + 1900,
             lt.tm_hour, lt.tm_min, lt.tm_sec);
}

/* "45s", "12m 05s", "2h 15m", "3d 4h 12m" (no seconds from 1 hour up) */
static void fmt_duration(long long ms, char * out, size_t n) {
    long long s = ms / 1000;
    if (s < 0) s = 0;
    long long d = s / 86400, h = (s / 3600) % 24, m = (s / 60) % 60, sec = s % 60;
    if (d > 0) snprintf(out, n, "%lldd %lldh %02lldm", d, h, m);
    else if (h > 0) snprintf(out, n, "%lldh %02lldm", h, m);
    else if (m > 0) snprintf(out, n, "%lldm %02llds", m, sec);
    else snprintf(out, n, "%llds", sec);
}

static void card_pulse_exec(void * obj, int32_t v) {
    lv_obj_set_style_border_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

/* Largest font (up to want_px) that shows `text` on one line within `avail` px */
static int32_t fit_one_line(lv_obj_t * lbl, const char * text, int32_t want_px, int32_t avail) {
    const lv_font_t * f = scanner_config_get_font(12);
    int32_t px;
    for (px = want_px; px >= 12; px--) {
        f = scanner_config_get_font((uint8_t)LV_MIN(px, 255));
        lv_point_t sz;
        lv_text_get_size(&sz, text, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x <= avail) break;
    }
    lv_obj_set_style_text_font(lbl, f, 0);
    lv_obj_set_height(lbl, lv_font_get_line_height(f)); /* never more than one line */
    return LV_MAX(px, 12);
}

/* Title and clock each on one line: shrink their fonts to the room left
 * next to the settings button and the status chip (whose text changes) */
static void fit_header(void) {
    if (!lbl_title || !lbl_clock) return;
    lv_obj_t * col = lv_obj_get_parent(lbl_title);
    lv_obj_update_layout(lv_obj_get_parent(col));
    int32_t avail = lv_obj_get_content_width(col);
    if (avail <= 0) return;
    bool narrow = (float)lv_display_get_horizontal_resolution(lv_display_get_default()) / ui_k < 600.0f;
    /* measure the real title: a shortened label returns its "..." text */
    int32_t title_px = fit_one_line(lbl_title, KIOSK_TITLE, K(narrow ? 16 : 20), avail);
    /* clock: never bigger than the title */
    fit_one_line(lbl_clock, "28 Sep 2026, 23:59:59", LV_MIN(K(narrow ? 13 : 14), title_px), avail);
}

static void render_state(void) {
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    uint32_t caption_hex = st->accent_color_hex;
    uint32_t border_hex = st->accent_color_hex;
    lv_opa_t code_opa = LV_OPA_50;
    bool cards = scanner_cfg_ctx.card_reader_enabled;
    bool in_visit = cards && visit_active;
    bool card_wait = false;                 /* between visits: the card picture is shown */
    card_text_dp = 0;

    bool show_detail = false;
    switch (kiosk_state) {
        case KIOSK_SCANNED: {
            const scan_result_t * r = &last_result;
            char tin[32], tout[32], dur[48];
            fmt_clock(r->out_ms, tout, sizeof(tout));
            lv_label_set_text(lbl_code, last_code);
            code_opa = LV_OPA_COVER;
            /* A repeat (scanned again too soon) shows the same times as the scan
             * before it, with an "ALREADY ..." heading */
            bool repeat = (r->action == SCAN_ACTION_REPEAT);
            scan_action_t shown = repeat ? r->repeat_of : r->action;
            const char * note = (repeat || r->saved) ? "" : "  (not saved)"; /* a repeat says ALREADY in the heading */
            if (shown == SCAN_ACTION_CHECK_IN) { /* back in stock: show how long it was out */
                fmt_clock(r->in_ms, tin, sizeof(tin));
                /* the gap between the two whole-second times shown below, so it always
                 * matches them: 14:11:13 -> 14:11:18 reads 5s, 14:11:28 -> 14:11:34 reads 6s */
                fmt_duration((r->in_ms / 1000 - r->out_ms / 1000) * 1000, dur, sizeof(dur));
                lv_label_set_text(lbl_caption, repeat ? LV_SYMBOL_DOWNLOAD "  ALREADY CHECKED IN"
                                                      : LV_SYMBOL_DOWNLOAD "  CHECKED IN");
                lv_label_set_text_fmt(lbl_detail, "Out for %s", dur);
                lv_label_set_text_fmt(lbl_hint, "Out %s  ->  In %s%s", tout, tin, note);
                lv_obj_set_style_text_color(lbl_detail, lv_color_hex(COLOR_IN), 0);
                show_detail = true;
                caption_hex = border_hex = COLOR_IN;
            } else {                             /* leaving */
                lv_label_set_text(lbl_caption, repeat ? LV_SYMBOL_UPLOAD "  ALREADY CHECKED OUT"
                                                      : LV_SYMBOL_UPLOAD "  CHECKED OUT");
                lv_label_set_text_fmt(lbl_hint, "Out at %s%s", tout, note);
                caption_hex = border_hex = COLOR_OUT;
            }
            break;
        }
        case KIOSK_OFFLINE:
            lv_label_set_text(lbl_caption, "SCANNER DISCONNECTED");
            lv_label_set_text(lbl_code, "Not connected");
            lv_label_set_text_fmt(lbl_hint, "Plug the scanner in (%s). It reconnects by itself.", offline_port);
            caption_hex = border_hex = COLOR_ERR;
            break;
        case KIOSK_NO_RESPONSE:
            lv_label_set_text(lbl_caption, "SCANNER NOT RESPONDING");
            lv_label_set_text(lbl_code, "No response");
            lv_label_set_text(lbl_hint, "Check the scanner's cable and power.");
            caption_hex = border_hex = COLOR_ERR;
            break;
        case KIOSK_SCANNING:
            lv_label_set_text(lbl_caption, "SCANNING...");
            lv_label_set_text(lbl_code, "Hold the code in front of the scanner");
            lv_label_set_text(lbl_hint, "Tap again to stop");
            code_opa = LV_OPA_COVER;
            break;
        case KIOSK_IDLE:
        default:
            if (cards) {                     /* card reader: a visit starts with a card */
                card_wait = true;
                code_opa = LV_OPA_COVER;
                card_text_dp = 44;
                if (summary_shown) {
                    bool any = visit_outs + visit_ins > 0;
                    lv_label_set_text(lbl_caption, any ? LV_SYMBOL_OK "  ALL DONE" : "VISIT ENDED");
                    if (!any) lv_label_set_text(lbl_code, "Nothing scanned");
                    else if (visit_ins == 0) lv_label_set_text_fmt(lbl_code, "%d out", visit_outs);
                    else if (visit_outs == 0) lv_label_set_text_fmt(lbl_code, "%d in", visit_ins);
                    else lv_label_set_text_fmt(lbl_code, "%d out, %d in", visit_outs, visit_ins);
                    lv_label_set_text_fmt(lbl_hint, "Card %s. Tap a card to start again.", visit_card);
                    caption_hex = border_hex = COLOR_OK;
                    card_text_dp = 56;
                } else if (card_first) {
                    lv_label_set_text(lbl_caption, "CARD FIRST");
                    lv_label_set_text(lbl_code, "Tap your card first");
                    lv_label_set_text_fmt(lbl_hint, "%s was not recorded. Tap your card, then scan it again.",
                                          card_first_code);
                    caption_hex = border_hex = COLOR_IN;
                } else if (card_fd < 0) {
                    lv_label_set_text(lbl_caption, "CARD READER NOT FOUND");
                    lv_label_set_text(lbl_code, "No card reader");
                    lv_label_set_text(lbl_hint, "Plug in the card reader. It is found by itself.");
                    caption_hex = border_hex = COLOR_ERR;
                } else {
                    lv_label_set_text(lbl_caption, "TAP YOUR CARD");
                    lv_label_set_text(lbl_code, "Tap your card");
                    lv_label_set_text(lbl_hint, "Then scan the items you take or return");
                }
            } else if (touch_mode()) {
                lv_label_set_text(lbl_caption, "TAP TO SCAN");
                lv_label_set_text(lbl_code, "Tap here to start scanning");
                lv_label_set_text(lbl_hint, last_scan_missed ? "No code was read. Tap to try again."
                                                             : "Then hold the code in front of the scanner");
            } else {
                lv_label_set_text(lbl_caption, "READY TO SCAN");
                lv_label_set_text(lbl_code, "Waiting for a code");
                lv_label_set_text(lbl_hint, "Hold a barcode in front of the scanner");
            }
            break;
    }
    if (in_visit && !visit_card_ok) border_hex = COLOR_ERR; /* card not authorized */
    lv_obj_set_style_text_color(lbl_caption, lv_color_hex(caption_hex), 0);
    lv_obj_set_style_border_color(card_code, lv_color_hex(border_hex), 0);
    if (hold_bar) lv_obj_set_style_bg_color(hold_bar, lv_color_hex(border_hex), LV_PART_INDICATOR); /* bar matches the card */
    lv_obj_set_style_text_color(lbl_code, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_style_text_opa(lbl_code, code_opa, 0);
    lv_obj_set_style_text_color(lbl_hint, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_style_text_opa(lbl_hint, LV_OPA_60, 0);
    kiosk_set_hidden(lbl_detail, !show_detail || in_visit);
    detail_visible = show_detail;

    /* Card reader: the visit view replaces the labels; the type button lives in it */
    kiosk_set_hidden(lbl_caption, in_visit);
    kiosk_set_hidden(lbl_code, in_visit);
    kiosk_set_hidden(lbl_hint, in_visit);
    if (card_icon) {
        kiosk_set_hidden(card_icon, !card_wait || in_visit);
        set_card_icon_color(card_icon, caption_hex);
    }
    if (type_btn) kiosk_set_hidden(type_btn, cards);
    lv_obj_set_style_pad_bottom(card_code, cards ? card_pad : card_pad_btn, 0);
    if (visit_view) kiosk_set_hidden(visit_view, !in_visit);
    if (in_visit) visit_render();

    bool online = serial_fd >= 0 && !scanner_silent;
    lv_led_set_color(status_led, lv_color_hex(online ? COLOR_OK : COLOR_ERR));
    kiosk_set_hidden(status_led, checking_link);
    kiosk_set_hidden(status_spin, !checking_link);
    /* Short words on narrow screens, so the title and clock keep their room */
    bool narrow_hdr = (float)lv_display_get_horizontal_resolution(lv_display_get_default()) / ui_k < 600.0f;
    bool no_reader = cards && card_fd < 0;
    if (online && no_reader) lv_led_set_color(status_led, lv_color_hex(COLOR_ERR));
    const char * status = checking_link ? "Checking..."
                          : serial_fd < 0 ? (narrow_hdr ? "Disconnected" : "Scanner disconnected")
                          : scanner_silent ? "No response"
                          : no_reader ? (narrow_hdr ? "No reader" : "No card reader")
                          : (narrow_hdr ? "Ready" : (cards ? "Ready" : "Scanner ready"));
    if (strcmp(lv_label_get_text(lbl_status), status) != 0) {
        lv_label_set_text(lbl_status, status);
        fit_header(); /* the chip changed width */
    }

    /* Touch mode: the card is the scan button; it pulses while scanning */
    lv_anim_delete(card_code, card_pulse_exec);
    lv_obj_set_style_border_opa(card_code, LV_OPA_COVER, 0);
    if (kiosk_state == KIOSK_SCANNING) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, card_code);
        lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_20);
        lv_anim_set_duration(&a, 600);
        lv_anim_set_playback_duration(&a, 600);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_exec_cb(&a, card_pulse_exec);
        lv_anim_start(&a);
    }

    fit_code_font();
}

static uint32_t type_key_color(void);

static void yonukiosk_apply_display_config(void) {
    /* Always style the kiosk screen, even while the settings screen is in front */
    lv_obj_t * screen = main_screen ? main_screen : lv_screen_active();
    if (!screen || !card_code) return;
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;

    lv_obj_set_style_bg_color(screen, lv_color_hex(st->bg_color_hex), 0);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(st->text_color_hex), 0);
    if (lbl_clock) lv_obj_set_style_text_color(lbl_clock, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_style_text_color(lbl_status, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_style_bg_color(status_chip, lv_color_hex(st->surface_color_hex), 0);
    lv_obj_set_style_bg_color(cfg_btn, lv_color_hex(st->surface_color_hex), 0);
    lv_obj_set_style_text_color(cfg_btn, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_style_bg_color(card_code, lv_color_hex(st->surface_color_hex), 0);
    if (type_btn) {
        lv_obj_set_style_bg_color(type_btn, lv_color_hex(type_key_color()), 0);
        lv_obj_set_style_text_color(type_btn, lv_color_hex(st->text_color_hex), 0);
    }
    lv_obj_set_style_bg_color(hold_bar, lv_color_hex(st->text_color_hex), LV_PART_MAIN);
    lv_obj_set_style_bg_color(hold_bar, lv_color_hex(COLOR_OK), LV_PART_INDICATOR);
    visit_apply_style();
    render_state();
}

/* Called by the settings screen when a display setting changes, and when it closes */
static void kiosk_build_ui(void);
static void hold_bar_stop(void);
static void spin_exec(void * obj, int32_t v) {
    lv_obj_set_style_transform_rotation((lv_obj_t *)obj, v, 0);
}

static void on_cfg_style_changed(scanner_config_ctx_t * ctx) {
    /* Interface size changed: rebuild the layout. Otherwise just restyle. */
    float k = scanner_config_screen_scale(ctx);
    if (main_screen && (k > ui_k + 0.01f || k < ui_k - 0.01f)) {
        hold_bar_stop();
        kiosk_build_ui();
        return;
    }
    yonukiosk_apply_display_config();
}

static void hold_bar_exec(void * bar, int32_t v) {
    lv_bar_set_value((lv_obj_t *)bar, v, LV_ANIM_OFF);
}

static void hold_bar_stop(void) {
    if (!hold_bar) return;
    lv_anim_delete(hold_bar, hold_bar_exec);
    kiosk_set_hidden(hold_bar, true);
}

static void stop_scan_timeout(void) {
    if (scan_timeout_timer) { lv_timer_delete(scan_timeout_timer); scan_timeout_timer = NULL; }
}

static void reset_code_display(void) {
    stop_scan_timeout();
    kiosk_state = (serial_fd < 0) ? KIOSK_OFFLINE : scanner_silent ? KIOSK_NO_RESPONSE : KIOSK_IDLE;
    hold_bar_stop();
    render_state();
}

static void auto_clear_timer_cb(lv_timer_t * timer) {
    LV_UNUSED(timer);
    reset_code_display();
    if (clear_code_timer) {
        lv_timer_delete(clear_code_timer);
        clear_code_timer = NULL;
    }
}

/* ---- Typing a code by hand (for a code that can't be scanned) ----
 * A button in the card opens a full-screen page with a code box and an
 * on-screen keyboard: 0-9 and a-z only, square keys. Enter handles the code
 * exactly like a scan. A real scan while it's open still works and closes it;
 * it also closes by itself after 30 s untouched. */
#define TYPE_MAX_LEN   48
#define TYPE_IDLE_MS   30000
static lv_obj_t * type_page = NULL;
static lv_obj_t * type_lbl, * type_cursor, * type_enter, * type_box;
static lv_timer_t * type_timer = NULL;
static char type_buf[TYPE_MAX_LEN + 1];
static int type_len = 0;
static void show_scanned_code(const char * barcode_text);

static uint32_t type_key_color(void) {
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    lv_color_t c = lv_color_mix(lv_color_hex(st->text_color_hex), lv_color_hex(st->surface_color_hex), 28);
    return lv_color_to_u32(c) & 0xFFFFFF;
}

static void type_close(void) {
    if (type_timer) { lv_timer_delete(type_timer); type_timer = NULL; }
    if (type_page) { lv_obj_delete_async(type_page); type_page = NULL; }
}

/* Show the typed code; if it's too long for the box, show its end */
static void type_refresh(void) {
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    if (type_len == 0) {
        lv_label_set_text(type_lbl, "Code");
        lv_obj_set_style_text_color(type_lbl, lv_color_hex(st->text_color_hex), 0);
        lv_obj_set_style_text_opa(type_lbl, LV_OPA_50, 0);
        lv_obj_move_to_index(type_cursor, 0);
        lv_obj_add_state(type_enter, LV_STATE_DISABLED);
        return;
    }
    lv_obj_set_style_text_opa(type_lbl, LV_OPA_COVER, 0);
    lv_obj_move_to_index(type_cursor, -1);
    lv_obj_remove_state(type_enter, LV_STATE_DISABLED);
    lv_obj_update_layout(type_box);
    int32_t max_w = lv_obj_get_content_width(type_box) - K(12);
    const lv_font_t * f = lv_obj_get_style_text_font(type_lbl, 0);
    int32_t ls = lv_obj_get_style_text_letter_space(type_lbl, 0);
    const char * shown = type_buf;
    char tmp[TYPE_MAX_LEN + 8];
    for (int start = 0; start < type_len; start++) {
        snprintf(tmp, sizeof(tmp), "%s%s", start ? "..." : "", type_buf + start);
        lv_point_t sz;
        lv_text_get_size(&sz, tmp, f, ls, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x <= max_w) { shown = tmp; break; }
    }
    lv_label_set_text(type_lbl, shown);
}

static void type_key_cb(lv_event_t * e) {
    const char * k = (const char *)lv_event_get_user_data(e);
    if (!type_page || !k) return;
    if (strcmp(k, LV_SYMBOL_BACKSPACE) == 0) {
        if (type_len > 0) type_buf[--type_len] = '\0';
    } else if (strcmp(k, "Clear") == 0) {
        type_len = 0;
        type_buf[0] = '\0';
    } else if (k[1] == '\0' && type_len < TYPE_MAX_LEN) {
        type_buf[type_len++] = k[0];
        type_buf[type_len] = '\0';
    }
    type_refresh();
}

static void type_enter_cb(lv_event_t * e) {
    LV_UNUSED(e);
    if (type_len == 0) return;
    char code[TYPE_MAX_LEN + 1];
    memcpy(code, type_buf, sizeof(code));
    type_close();
    show_scanned_code(code); /* same as a scan: check out / in, save, show */
}

static void type_cancel_cb(lv_event_t * e) {
    LV_UNUSED(e);
    type_close();
}

/* Close by itself when nobody touches it for a while */
static void type_idle_cb(lv_timer_t * t) {
    LV_UNUSED(t);
    if (type_page && lv_display_get_inactive_time(lv_display_get_default()) >= TYPE_IDLE_MS) type_close();
}

static void cursor_blink_exec(void * obj, int32_t v) {
    lv_obj_set_style_opa((lv_obj_t *)obj, v > 50 ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
}

static lv_obj_t * type_key(lv_obj_t * parent, int32_t x, int32_t y, int32_t w, int32_t h, const char * txt,
                           const lv_font_t * f, bool accent) {
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    lv_obj_t * b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, K(10), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(accent ? st->accent_color_hex : type_key_color()), 0);
    lv_obj_set_style_text_color(b, lv_color_hex(accent ? st->bg_color_hex : st->text_color_hex), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(accent ? st->text_color_hex : st->accent_color_hex), LV_STATE_PRESSED);
    lv_obj_set_style_text_color(b, lv_color_hex(st->bg_color_hex), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_text_opa(b, LV_OPA_50, LV_STATE_DISABLED);
    if (accent) lv_obj_set_style_bg_color(b, lv_color_hex(type_key_color()), LV_STATE_DISABLED);
    if (accent) lv_obj_set_style_text_color(b, lv_color_hex(st->text_color_hex), LV_STATE_DISABLED);
    kiosk_set_clickable(b, true);
    lv_obj_t * l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_center(l);
    return b;
}

static void type_open(void) {
    if (type_page) return;
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    lv_display_t * disp = lv_display_get_default();
    int32_t w = lv_display_get_horizontal_resolution(disp), h = lv_display_get_vertical_resolution(disp);
    bool short_scr = (float)h / ui_k < 400.0f;
    int32_t m = short_scr ? K(8) : K(16);
    type_len = 0;
    type_buf[0] = '\0';

    type_page = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(type_page);
    lv_obj_set_size(type_page, w, h);
    lv_obj_set_style_bg_opa(type_page, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(type_page, lv_color_hex(st->bg_color_hex), 0);
    lv_obj_set_style_text_color(type_page, lv_color_hex(st->text_color_hex), 0);
    kiosk_set_clickable(type_page, true); /* nothing under it can be tapped */
    lv_obj_set_scrollable(type_page, false);

    /* Top bar: [x Cancel]  Type the code */
    int32_t bar_h = short_scr ? K(52) : K(68);
    lv_obj_t * bar = lv_obj_create(type_page);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, w, bar_h);
    lv_obj_set_style_pad_hor(bar, m, 0);
    lv_obj_set_style_pad_column(bar, K(12), 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(bar, false);
    lv_obj_t * cancel = lv_button_create(bar);
    lv_obj_set_height(cancel, K(44));
    lv_obj_set_style_pad_hor(cancel, K(14), 0);
    lv_obj_set_style_radius(cancel, K(14), 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(st->surface_color_hex), 0);
    lv_obj_set_style_text_color(cancel, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_ext_click_area(cancel, K(6));
    lv_obj_add_event_cb(cancel, type_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t * cl = lv_label_create(cancel);
    lv_label_set_text(cl, LV_SYMBOL_CLOSE "  Cancel");
    lv_obj_set_style_text_font(cl, font_dp(16), 0);
    lv_obj_center(cl);
    lv_obj_t * col = lv_obj_create(bar);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_t * t = lv_label_create(col);
    lv_label_set_text(t, "Type the code");
    lv_obj_set_style_text_font(t, font_dp(20), 0);
    if (!short_scr) {
        lv_obj_t * sub = lv_label_create(col);
        lv_label_set_text(sub, "For a code that can't be scanned");
        lv_obj_set_style_text_font(sub, font_dp(14), 0);
        lv_obj_set_style_text_opa(sub, LV_OPA_60, 0);
    }

    /* Code box */
    int32_t box_h = short_scr ? K(48) : K(72);
    type_box = lv_obj_create(type_page);
    lv_obj_remove_style_all(type_box);
    lv_obj_set_size(type_box, w - 2 * m, box_h);
    lv_obj_set_pos(type_box, m, bar_h);
    lv_obj_set_style_bg_opa(type_box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(type_box, lv_color_hex(st->surface_color_hex), 0);
    lv_obj_set_style_border_color(type_box, lv_color_hex(st->accent_color_hex), 0);
    lv_obj_set_style_border_width(type_box, K(2), 0);
    lv_obj_set_style_radius(type_box, K(14), 0);
    lv_obj_set_style_pad_hor(type_box, K(16), 0);
    lv_obj_set_style_pad_column(type_box, K(2), 0);
    lv_obj_set_flex_flow(type_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(type_box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(type_box, false);
    type_lbl = lv_label_create(type_box);
    lv_obj_set_style_text_font(type_lbl, font_dp(short_scr ? 24 : 32), 0);
    lv_obj_set_style_text_letter_space(type_lbl, K(2), 0);
    type_cursor = lv_obj_create(type_box);
    lv_obj_remove_style_all(type_cursor);
    lv_obj_set_size(type_cursor, LV_MAX(2, K(2)), lv_font_get_line_height(lv_obj_get_style_text_font(type_lbl, 0)));
    lv_obj_set_style_bg_opa(type_cursor, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(type_cursor, lv_color_hex(st->accent_color_hex), 0);
    {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, type_cursor);
        lv_anim_set_values(&a, 0, 100);
        lv_anim_set_duration(&a, 1000);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_exec_cb(&a, cursor_blink_exec);
        lv_anim_start(&a);
    }

    /* Keyboard: square keys, as big as fit (at most ~84 dp), centred at the bottom */
    int32_t g = short_scr ? K(5) : K(8);
    int32_t top = bar_h + box_h + m;
    int32_t k = LV_MIN((w - 2 * m - 9 * g) / 10, (h - top - m - 4 * g) / 5);
    k = LV_MIN(k, K(84));
    lv_obj_t * kb = lv_obj_create(type_page);
    lv_obj_remove_style_all(kb);
    lv_obj_set_size(kb, 10 * k + 9 * g, 5 * k + 4 * g);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, -m);
    lv_obj_set_scrollable(kb, false);
    static const char * const ROWS[4][10] = {
        { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0" },
        { "q", "w", "e", "r", "t", "y", "u", "i", "o", "p" },
        { "a", "s", "d", "f", "g", "h", "j", "k", "l", NULL },
        { "z", "x", "c", "v", "b", "n", "m", NULL },
    };
    const lv_font_t * kf = font_dp(short_scr ? 18 : 22);
    int32_t step = k + g;
    for (int r = 0; r < 4; r++) {
        int32_t x0 = (r == 2) ? step / 2 : 0; /* a-l row half a key in, like a real keyboard */
        for (int c = 0; c < 10 && ROWS[r][c]; c++) {
            lv_obj_t * b = type_key(kb, x0 + c * step, r * step, k, k, ROWS[r][c], kf, false);
            lv_obj_add_event_cb(b, type_key_cb, LV_EVENT_CLICKED, (void *)ROWS[r][c]);
        }
    }
    lv_obj_t * bs = type_key(kb, 7 * step, 3 * step, 3 * k + 2 * g, k, LV_SYMBOL_BACKSPACE, kf, false);
    lv_obj_add_event_cb(bs, type_key_cb, LV_EVENT_CLICKED, (void *)LV_SYMBOL_BACKSPACE);
    lv_obj_add_event_cb(bs, type_key_cb, LV_EVENT_LONG_PRESSED_REPEAT, (void *)LV_SYMBOL_BACKSPACE);
    lv_obj_t * clr = type_key(kb, 0, 4 * step, 3 * k + 2 * g, k, "Clear", kf, false);
    lv_obj_add_event_cb(clr, type_key_cb, LV_EVENT_CLICKED, (void *)"Clear");
    type_enter = type_key(kb, 3 * step, 4 * step, 7 * k + 6 * g, k, LV_SYMBOL_OK "  Enter", kf, true);
    lv_obj_add_event_cb(type_enter, type_enter_cb, LV_EVENT_CLICKED, NULL);

    type_refresh();
    type_timer = lv_timer_create(type_idle_cb, 1000, NULL);
}

static void type_btn_cb(lv_event_t * e) {
    LV_UNUSED(e);
    type_open();
}

/* ---- Screen saver: drifting clock after a while with no scan or touch ---- */
static lv_obj_t * saver = NULL;
static lv_obj_t * saver_box, * saver_time, * saver_date;
static uint32_t saver_moved_tick = 0;

static void saver_hide(void) {
    if (!saver) return;
    lv_obj_delete_async(saver);
    saver = NULL;
    lv_display_trigger_activity(lv_display_get_default()); /* restart the idle count */
}

/* A touch only wakes the screen: the saver takes the press, so nothing under it is tapped */
static void saver_touch_cb(lv_event_t * e) {
    LV_UNUSED(e);
    saver_hide();
}

static void saver_update(void) {
    lv_obj_move_foreground(saver); /* stay above any message or dialog opened meanwhile */
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    static const char * const MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    static const char * const DAY[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    char t[16], d[40];
    snprintf(t, sizeof(t), "%02d:%02d", lt.tm_hour, lt.tm_min);
    snprintf(d, sizeof(d), "%s, %02d %s %04d", DAY[lt.tm_wday % 7], lt.tm_mday, MON[lt.tm_mon % 12], lt.tm_year + 1900);
    if (strcmp(lv_label_get_text(saver_time), t) != 0) lv_label_set_text(saver_time, t);
    if (strcmp(lv_label_get_text(saver_date), d) != 0) lv_label_set_text(saver_date, d);

    /* Move to a new random spot every minute so no pixels stay lit all day */
    if (saver_moved_tick == 0 || lv_tick_elaps(saver_moved_tick) >= 60000) {
        saver_moved_tick = lv_tick_get();
        lv_obj_update_layout(saver);
        int32_t free_w = lv_obj_get_width(saver) - lv_obj_get_width(saver_box);
        int32_t free_h = lv_obj_get_height(saver) - lv_obj_get_height(saver_box);
        lv_obj_set_pos(saver_box, free_w > 0 ? (int32_t)lv_rand(0, (uint32_t)free_w) : 0,
                       free_h > 0 ? (int32_t)lv_rand(0, (uint32_t)free_h) : 0);
    }
}

static void saver_show(void) {
    if (saver) return;
    lv_display_t * disp = lv_display_get_default();
    saver = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(saver);
    lv_obj_set_size(saver, lv_display_get_horizontal_resolution(disp), lv_display_get_vertical_resolution(disp));
    lv_obj_set_style_bg_opa(saver, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(saver, lv_color_hex(0x000000), 0);
    kiosk_set_clickable(saver, true);
    lv_obj_add_event_cb(saver, saver_touch_cb, LV_EVENT_PRESSED, NULL);

    saver_box = lv_obj_create(saver);
    lv_obj_remove_style_all(saver_box);
    lv_obj_set_size(saver_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(saver_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(saver_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(saver_box, K(6), 0);
    kiosk_set_clickable(saver_box, false);
    uint32_t dim = 0x9CA3AF; /* soft grey: readable, not glaring */
    saver_time = lv_label_create(saver_box);
    lv_label_set_text(saver_time, "");
    /* Big, sharp digits: the biggest clock font that fits about a quarter of the
     * screen height and half its width (never zoomed) */
    {
        int32_t sw = lv_display_get_horizontal_resolution(disp), sh = lv_display_get_vertical_resolution(disp);
        const lv_font_t * tf = CLOCK_FONTS[CLOCK_FONT_COUNT - 1];
        for (int i = 0; i < CLOCK_FONT_COUNT; i++) {
            lv_point_t ts;
            lv_text_get_size(&ts, "88:88", CLOCK_FONTS[i], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (ts.y <= sh * 28 / 100 && ts.x <= sw * 55 / 100) { tf = CLOCK_FONTS[i]; break; }
        }
        lv_obj_set_style_text_font(saver_time, tf, 0);
    }
    lv_obj_set_style_text_color(saver_time, lv_color_hex(dim), 0);
    saver_date = lv_label_create(saver_box);
    lv_label_set_text(saver_date, "");
    lv_obj_set_style_text_font(saver_date, font_dp(18), 0);
    lv_obj_set_style_text_color(saver_date, lv_color_hex(dim), 0);
    lv_obj_t * hint = lv_label_create(saver_box);
    lv_label_set_text(hint, "Scan or tap to wake");
    lv_obj_set_style_text_font(hint, font_dp(14), 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x6B7280), 0);
    lv_obj_set_style_margin_top(hint, K(10), 0);

    saver_moved_tick = 0;
    saver_update();
}

static void saver_timer_cb(lv_timer_t * t) {
    LV_UNUSED(t);
    if (saver) { saver_update(); return; }
    const scanner_config_ctx_t * c = &scanner_cfg_ctx;
    if (!c->screensaver_enabled || type_page || visit_active) return; /* not while typing or during a visit */
    if (lv_display_get_inactive_time(lv_display_get_default()) >= c->screensaver_ms) saver_show();
}


/* =========================================================================
 *  Card reader
 *  An RFID reader that works as a USB keyboard (CARD_READER_NAME): it "types"
 *  the card number and Enter. The app reads it straight from /dev/input and
 *  grabs it, so the number goes nowhere else. Found by name, so the event
 *  number may change between boots.
 *  Visit: tap a card, then scan items. An item that is in is checked out to the
 *  card; an item that is out is checked back in, whoever has it. The visit ends
 *  with Done, after visit_s without a scan, or when another card is tapped.
 * ========================================================================= */
static char card_buf[40];
static int card_len = 0;
static uint32_t card_key_tick = 0, card_try_tick = 0;
static lv_timer_t * card_msg_timer = NULL;  /* clears "CARD FIRST" / "ALL DONE" */

static bool name_has(const char * name, const char * part) {
    size_t n = strlen(part);
    for (; *name; name++) {
        size_t i = 0;
        while (i < n && name[i] && tolower((unsigned char)name[i]) == tolower((unsigned char)part[i])) i++;
        if (i == n) return true;
    }
    return n == 0;
}

#define KC_BIT(arr, bit) ((arr[(bit) / (8 * sizeof(long))] >> ((bit) % (8 * sizeof(long)))) & 1UL)

static void card_reader_open(void) {
    char path[64] = "", name[64] = "";
    const char * forced = getenv("YONUKIOSK_CARD_DEVICE"); /* a fixed device path, e.g. for testing */
    if (forced && forced[0]) {
        if (access(forced, F_OK) != 0) return;
        snprintf(path, sizeof(path), "%s", forced);
        snprintf(name, sizeof(name), "%s", forced);
    } else {
        DIR * d = opendir("/dev/input");
        if (!d) return;
        int best = -1;
        struct dirent * e;
        while ((e = readdir(d)) != NULL) {
            int num;
            if (sscanf(e->d_name, "event%d", &num) != 1) continue;
            char p2[64], n2[64] = "";
            snprintf(p2, sizeof(p2), "/dev/input/event%d", num);
            int fd = open(p2, O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;
            ioctl(fd, EVIOCGNAME(sizeof(n2) - 1), n2);
            unsigned long key[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = { 0 };
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
            close(fd);
            /* the reader can show up as several devices: take the one that types digits */
            if (!name_has(n2, CARD_READER_NAME) || !KC_BIT(key, KEY_1)) continue;
            if (best < 0 || num < best) {
                best = num;
                snprintf(path, sizeof(path), "%s", p2);
                snprintf(name, sizeof(name), "%s", n2);
            }
        }
        closedir(d);
        if (!path[0]) return;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return;
    ioctl(fd, EVIOCGRAB, 1);                  /* card numbers go only to this app */
    card_fd = fd;
    card_len = 0;
    scanner_cfg_ctx.card_reader_found = true;
    snprintf(scanner_cfg_ctx.card_reader_name, sizeof(scanner_cfg_ctx.card_reader_name), "%s", name);
    SCANNER_LOG("[card] reader found: %s (%s)\n", name, path);
    scanner_config_card_reader_changed();
    render_state();
}

static void card_reader_close(void) {
    if (card_fd < 0) return;
    ioctl(card_fd, EVIOCGRAB, 0);
    close(card_fd);
    card_fd = -1;
    card_len = 0;
    scanner_cfg_ctx.card_reader_found = false;
    SCANNER_LOG("[card] reader gone\n");
    scanner_config_card_reader_changed();
    render_state();
}

static char card_key_char(int code) {
    static const struct { int code; char c; } MAP[] = {
        { KEY_1, '1' }, { KEY_2, '2' }, { KEY_3, '3' }, { KEY_4, '4' }, { KEY_5, '5' },
        { KEY_6, '6' }, { KEY_7, '7' }, { KEY_8, '8' }, { KEY_9, '9' }, { KEY_0, '0' },
        { KEY_KP1, '1' }, { KEY_KP2, '2' }, { KEY_KP3, '3' }, { KEY_KP4, '4' }, { KEY_KP5, '5' },
        { KEY_KP6, '6' }, { KEY_KP7, '7' }, { KEY_KP8, '8' }, { KEY_KP9, '9' }, { KEY_KP0, '0' },
        { KEY_A, 'A' }, { KEY_B, 'B' }, { KEY_C, 'C' }, { KEY_D, 'D' }, { KEY_E, 'E' }, { KEY_F, 'F' },
        { KEY_G, 'G' }, { KEY_H, 'H' }, { KEY_I, 'I' }, { KEY_J, 'J' }, { KEY_K, 'K' }, { KEY_L, 'L' },
        { KEY_M, 'M' }, { KEY_N, 'N' }, { KEY_O, 'O' }, { KEY_P, 'P' }, { KEY_Q, 'Q' }, { KEY_R, 'R' },
        { KEY_S, 'S' }, { KEY_T, 'T' }, { KEY_U, 'U' }, { KEY_V, 'V' }, { KEY_W, 'W' }, { KEY_X, 'X' },
        { KEY_Y, 'Y' }, { KEY_Z, 'Z' },
    };
    for (size_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i++) if (MAP[i].code == code) return MAP[i].c;
    return 0;
}

static void card_tapped(const char * card);
static void visit_end(bool summary);

/* ---- Card check ("is this card allowed?") ----
 * One function type for the check, so the mock below and a real server call
 * can be swapped with one line (card_api_check). The answer: authorized or not,
 * and if not, why (err). A failed check never stops the person: the items are
 * still checked out/in, and the error is saved with each scan. */
typedef bool (*card_api_fn)(const char * card, char * err, size_t err_size);

/* The one card the mock accepts: put your card's number here */
#ifndef CARD_API_VALID_CARD
#define CARD_API_VALID_CARD "0000000000"
#endif

/* MOCK: instant, offline. Your card is valid, every other card is not. */
static bool mock_card_api(const char * card, char * err, size_t err_size) {
    if (strcmp(card, CARD_API_VALID_CARD) == 0) { if (err_size) err[0] = '\0'; return true; }
    snprintf(err, err_size, "invalid card");
    return false;
}

/* REAL: later, a function with the same shape that asks the server (libcurl),
 * e.g. returning false with err "no response" or "server error 500". Point
 * card_api_check at it then; a network call should run off the UI thread. */
static card_api_fn card_api_check = mock_card_api;

static void card_done(void) {
    if (card_len == 0) return;
    card_buf[card_len] = '\0';
    card_len = 0;
    card_tapped(card_buf);
}

/* Every 20 ms: read key presses from the reader; look for it every 2 s while missing */
static void card_poll_timer(lv_timer_t * t) {
    LV_UNUSED(t);
    if (!scanner_cfg_ctx.card_reader_enabled) {   /* switched off in Settings */
        visit_end(false);
        card_reader_close();
        return;
    }
    if (card_fd < 0) {
        if (card_try_tick != 0 && lv_tick_elaps(card_try_tick) < 2000) return;
        card_try_tick = lv_tick_get();
        card_reader_open();
        return;
    }
    struct input_event ev[32];
    for (;;) {
        ssize_t n = read(card_fd, ev, sizeof(ev));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
        if (n <= 0) { card_reader_close(); return; }  /* unplugged */
        for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
            if (ev[i].type != EV_KEY || ev[i].value != 1) continue; /* key presses only */
            if (ev[i].code == KEY_ENTER || ev[i].code == KEY_KPENTER) { card_done(); continue; }
            char c = card_key_char(ev[i].code);
            if (c && card_len < (int)sizeof(card_buf) - 1) card_buf[card_len++] = c;
            card_key_tick = lv_tick_get();
        }
    }
    /* A reader set up to send no Enter: the number ends when the keys stop */
    if (card_len > 0 && lv_tick_elaps(card_key_tick) > 300) card_done();
}

/* ---- Visit screen ---- */
static void set_card_icon_color(lv_obj_t * icon, uint32_t col) {
    if (!icon) return;
    lv_obj_set_style_border_color(icon, lv_color_hex(col), 0);
    for (uint32_t i = 0; i < lv_obj_get_child_count(icon); i++) {
        lv_obj_t * c = lv_obj_get_child(icon, (int32_t)i);
        if (lv_obj_check_type(c, &lv_label_class)) lv_obj_set_style_text_color(c, lv_color_hex(col), 0);
        else lv_obj_set_style_bg_color(c, lv_color_hex(col), 0);
    }
}

/* A card drawn with shapes: outline, chip, stripe and (if big enough) contactless waves */
static lv_obj_t * make_card_icon(lv_obj_t * parent, int32_t w) {
    lv_obj_t * c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, w, w * 63 / 100);
    lv_obj_set_scrollable(c, false);
    lv_obj_set_style_radius(c, w / 12, 0);
    lv_obj_set_style_border_width(c, LV_MAX(2, w / 40), 0);
    lv_obj_t * chip = lv_obj_create(c);
    lv_obj_remove_style_all(chip);
    lv_obj_set_size(chip, w / 5, w / 6);
    lv_obj_set_style_radius(chip, LV_MAX(2, w / 30), 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
    lv_obj_align(chip, LV_ALIGN_LEFT_MID, w / 7, -w / 20);
    lv_obj_t * ln = lv_obj_create(c);
    lv_obj_remove_style_all(ln);
    lv_obj_set_size(ln, w * 55 / 100, LV_MAX(2, w / 30));
    lv_obj_set_style_radius(ln, 2, 0);
    lv_obj_set_style_bg_opa(ln, LV_OPA_60, 0);
    lv_obj_align(ln, LV_ALIGN_BOTTOM_LEFT, w / 7, -w / 9);
    if (w >= K(70)) {
        lv_obj_t * wv = lv_label_create(c);
        lv_label_set_text(wv, LV_SYMBOL_WIFI);
        lv_obj_set_style_text_font(wv, font_dp(20), 0);
        lv_obj_update_layout(wv);
        lv_obj_set_style_transform_pivot_x(wv, lv_obj_get_width(wv) / 2, 0);
        lv_obj_set_style_transform_pivot_y(wv, lv_obj_get_height(wv) / 2, 0);
        lv_obj_set_style_transform_rotation(wv, 900, 0);
        lv_obj_align(wv, LV_ALIGN_RIGHT_MID, -w / 8, -w / 20);
    }
    kiosk_set_clickable(c, false);
    return c;
}

static void visit_update_countdown(void) {
    if (!visit_bar || !visit_active) return;
    int32_t total = (int32_t)scanner_cfg_ctx.visit_s * 1000;
    int32_t left = total - (int32_t)lv_tick_elaps(visit_last_tick);
    if (left < 0) left = 0;
    lv_bar_set_range(visit_bar, 0, total > 0 ? total : 1);
    lv_bar_set_value(visit_bar, left, LV_ANIM_OFF);
    char t[40];
    snprintf(t, sizeof(t), "Finishing in %d s", (int)((left + 999) / 1000));
    if (strcmp(lv_label_get_text(visit_left), t) != 0) lv_label_set_text(visit_left, t);
}

static void visit_render(void) {
    if (!visit_view) return;
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    bool sh = lv_display_get_vertical_resolution(lv_display_get_default()) < K(400);
    bool portrait = lv_display_get_horizontal_resolution(lv_display_get_default()) <
                    lv_display_get_vertical_resolution(lv_display_get_default());
    set_card_icon_color(visit_icon, visit_card_ok ? st->accent_color_hex : COLOR_ERR);
    lv_label_set_text_fmt(visit_who, "Card %s", visit_card);
    lv_obj_set_style_text_color(visit_who, lv_color_hex(visit_card_ok ? st->text_color_hex : COLOR_ERR), 0);
    uint32_t sub_col = st->text_color_hex;
    lv_opa_t sub_opa = LV_OPA_60;
    const char * sub = "Scan items to take or return";
    if (kiosk_state == KIOSK_SCANNING) { sub = "Scanning... hold the code in front of the scanner"; sub_col = st->accent_color_hex; sub_opa = LV_OPA_COVER; }
    else if (serial_fd < 0) { sub = "Scanner disconnected. Type the code, or plug the scanner in."; sub_col = COLOR_ERR; sub_opa = LV_OPA_COVER; }
    else if (scanner_silent) { sub = "The scanner isn't responding. Type the code instead."; sub_col = COLOR_ERR; sub_opa = LV_OPA_COVER; }
    else if (touch_mode()) sub = last_scan_missed ? "No code was read. Tap here to try again." : "Tap here, then hold the code to the scanner";
    char not_ok[96];
    if (!visit_card_ok && kiosk_state != KIOSK_SCANNING && serial_fd >= 0 && !scanner_silent) {
        snprintf(not_ok, sizeof(not_ok), LV_SYMBOL_WARNING " Not authorized: %s", visit_card_err);
        sub = not_ok;                       /* items can still be scanned */
        sub_col = COLOR_ERR;
        sub_opa = LV_OPA_COVER;
    }
    lv_label_set_text(visit_sub, sub);
    lv_obj_set_style_text_color(visit_sub, lv_color_hex(sub_col), 0);
    lv_obj_set_style_text_opa(visit_sub, sub_opa, 0);

    /* The list, newest first */
    lv_obj_clean(visit_list);
    if (visit_n == 0) {
        lv_obj_t * e = lv_label_create(visit_list);
        lv_label_set_text(e, "Nothing scanned yet");
        lv_obj_set_style_text_font(e, font_dp(16), 0);
        lv_obj_set_style_text_color(e, lv_color_hex(st->text_color_hex), 0);
        lv_obj_set_style_text_opa(e, LV_OPA_60, 0);
        lv_obj_set_style_pad_top(e, K(8), 0);
    }
    for (int i = visit_n - 1; i >= 0; i--) {
        const visit_row_t * v = &visit_rows[i];
        bool grey = v->kind == ROW_ALREADY || v->kind == ROW_REPEAT;
        uint32_t col = v->kind == ROW_OUT ? COLOR_OUT : v->kind == ROW_IN ? COLOR_IN : st->text_color_hex;
        char detail[96], dur[48];
        switch (v->kind) {
            case ROW_OUT: snprintf(detail, sizeof(detail), "checked out to you%s", v->saved ? "" : " (not saved)"); break;
            case ROW_IN:
                fmt_duration((v->in_ms / 1000 - v->out_ms / 1000) * 1000, dur, sizeof(dur));
                snprintf(detail, sizeof(detail), "returned, was out %s%s", dur, v->saved ? "" : " (not saved)");
                break;
            case ROW_ALREADY: snprintf(detail, sizeof(detail), "already in this list"); break;
            default: snprintf(detail, sizeof(detail), "just scanned, not counted"); break;
        }
        lv_obj_t * r = lv_obj_create(visit_list);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_scrollable(r, false);
        kiosk_set_clickable(r, false);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(r, lv_color_hex(type_key_color()), 0);
        lv_obj_set_style_radius(r, K(10), 0);
        lv_obj_set_style_pad_hor(r, K(10), 0);
        lv_obj_set_style_pad_ver(r, sh ? K(5) : K(8), 0);
        lv_obj_set_style_pad_column(r, K(10), 0);
        lv_obj_set_flex_flow(r, portrait ? LV_FLEX_FLOW_ROW_WRAP : LV_FLEX_FLOW_ROW); /* narrow: detail drops below */
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(r, K(2), 0);
        lv_obj_t * tag = lv_obj_create(r);
        lv_obj_remove_style_all(tag);
        lv_obj_set_size(tag, K(48), LV_SIZE_CONTENT);
        lv_obj_set_style_radius(tag, K(6), 0);
        lv_obj_set_style_pad_ver(tag, K(2), 0);
        lv_obj_set_style_bg_opa(tag, grey ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(tag, lv_color_hex(col), 0);
        kiosk_set_clickable(tag, false);
        lv_obj_t * tl = lv_label_create(tag);
        lv_label_set_text(tl, v->kind == ROW_OUT ? "OUT" : v->kind == ROW_IN ? "IN" : "-");
        lv_obj_set_style_text_font(tl, font_dp(13), 0);
        lv_obj_set_style_text_color(tl, lv_color_hex(grey ? st->text_color_hex : st->surface_color_hex), 0);
        lv_obj_center(tl);
        lv_obj_t * cl = lv_label_create(r);
        lv_label_set_text(cl, v->code);
        lv_label_set_long_mode(cl, LV_LABEL_LONG_DOT);
        if (portrait) lv_obj_set_flex_grow(cl, 1);      /* the code has the line to itself */
        else lv_obj_set_style_max_width(cl, lv_pct(50), 0);
        lv_obj_set_style_text_font(cl, font_dp(sh ? 16 : 20), 0);
        lv_obj_set_style_text_color(cl, lv_color_hex(st->text_color_hex), 0);
        lv_obj_set_style_text_opa(cl, grey ? LV_OPA_60 : LV_OPA_COVER, 0);
        lv_obj_t * dl = lv_label_create(r);
        lv_label_set_text(dl, detail);
        lv_label_set_long_mode(dl, LV_LABEL_LONG_DOT);
        if (portrait) {                    /* own line under the code, lined up with it */
            lv_obj_set_width(dl, lv_pct(100));
            lv_obj_set_height(dl, lv_font_get_line_height(font_dp(sh ? 13 : 15)));
            if ((float)lv_display_get_horizontal_resolution(lv_display_get_default()) / ui_k >= 420.0f)
                lv_obj_set_style_pad_left(dl, K(48) + K(10), 0);  /* narrow: use the whole width */
        } else {
            lv_obj_set_flex_grow(dl, 1);
            lv_obj_set_style_text_align(dl, LV_TEXT_ALIGN_RIGHT, 0);
        }
        lv_obj_set_style_text_font(dl, font_dp(sh ? 13 : 15), 0);
        lv_obj_set_style_text_color(dl, lv_color_hex(col), 0);
        lv_obj_set_style_text_opa(dl, grey ? LV_OPA_60 : LV_OPA_COVER, 0);
    }
    /* Only whole rows: drop the ones that don't fit */
    lv_obj_update_layout(visit_view);
    lv_area_t la;
    lv_obj_get_coords(visit_list, &la);
    for (uint32_t i = 0; i < lv_obj_get_child_count(visit_list); i++) {
        lv_obj_t * r = lv_obj_get_child(visit_list, (int32_t)i);
        lv_area_t ra;
        lv_obj_get_coords(r, &ra);
        if (ra.y2 > la.y2) kiosk_set_hidden(r, true);
    }
    visit_update_countdown();
}

static void card_msg_clear_cb(lv_timer_t * t) {
    LV_UNUSED(t);
    card_msg_timer = NULL;
    card_first = false;
    summary_shown = false;
    render_state();
}

static void card_msg_show(uint32_t ms) {
    if (card_msg_timer) lv_timer_delete(card_msg_timer);
    card_msg_timer = lv_timer_create(card_msg_clear_cb, ms, NULL);
    lv_timer_set_repeat_count(card_msg_timer, 1);
}

static void type_open(void);

static void visit_end(bool summary) {
    if (!visit_active) return;
    visit_active = false;
    type_close();
    if (kiosk_state == KIOSK_SCANNING) {     /* touch mode: stop the scanner */
        scanner_config_stop_decode(&scanner_cfg_ctx);
        stop_scan_timeout();
        kiosk_state = (serial_fd < 0) ? KIOSK_OFFLINE : scanner_silent ? KIOSK_NO_RESPONSE : KIOSK_IDLE;
    }
    SCANNER_LOG("[card] visit of %s ended: %d out, %d in\n", visit_card, visit_outs, visit_ins);
    if (summary) {
        summary_shown = true;
        card_msg_show(3000);
    }
    render_state();
}

static void card_tapped(const char * card) {
    lv_display_trigger_activity(lv_display_get_default());
    saver_hide();
    SCANNER_LOG("[card] %s\n", card);
    scanner_config_notify_card(card);          /* Settings says "Card read", as a test */
    if (!scanner_cfg_ctx.card_reader_enabled || scanner_config_is_open()) return;
    if (visit_active && strcmp(card, visit_card) == 0) { /* same card again: more time */
        visit_last_tick = lv_tick_get();
        visit_update_countdown();
        return;
    }
    if (visit_active) visit_end(false);        /* another person: switch straight away */
    if (card_msg_timer) { lv_timer_delete(card_msg_timer); card_msg_timer = NULL; }
    card_first = summary_shown = false;
    visit_active = true;
    snprintf(visit_card, sizeof(visit_card), "%s", card);
    visit_card_err[0] = '\0';
    visit_card_ok = card_api_check(card, visit_card_err, sizeof(visit_card_err));
    if (!visit_card_ok && !visit_card_err[0]) snprintf(visit_card_err, sizeof(visit_card_err), "not authorized");
    SCANNER_LOG("[card] %s: %s\n", card, visit_card_ok ? "authorized" : visit_card_err);
    visit_n = visit_outs = visit_ins = 0;
    visit_last_tick = lv_tick_get();
    last_scan_missed = false;
    render_state();
}

/* An item scanned (or typed) with the card reader on */
static void visit_item(const char * code) {
    if (!visit_active) {                       /* no card yet: nothing is recorded */
        summary_shown = false;
        card_first = true;
        snprintf(card_first_code, sizeof(card_first_code), "%s", code);
        card_msg_show(4000);
        render_state();
        return;
    }
    visit_last_tick = lv_tick_get();
    visit_row_t v;
    memset(&v, 0, sizeof(v));
    snprintf(v.code, sizeof(v.code), "%s", code);
    bool seen = false;
    for (int i = 0; i < visit_n; i++) {
        if ((visit_rows[i].kind == ROW_OUT || visit_rows[i].kind == ROW_IN) && strcmp(visit_rows[i].code, code) == 0) seen = true;
    }
    if (seen) {
        v.kind = ROW_ALREADY;                  /* scanned twice in one visit: not flipped back */
        if (visit_n > 0 && visit_rows[visit_n - 1].kind == ROW_ALREADY && strcmp(visit_rows[visit_n - 1].code, code) == 0) {
            render_state();
            return;                            /* already the newest line */
        }
    } else {
        scan_result_t r;
        scan_log_record(code, visit_card, visit_card_ok ? NULL : visit_card_err, &r);
        v.out_ms = r.out_ms;
        v.in_ms = r.in_ms;
        v.saved = r.saved;
        if (r.action == SCAN_ACTION_CHECK_IN) { v.kind = ROW_IN; visit_ins++; }
        else if (r.action == SCAN_ACTION_CHECK_OUT) { v.kind = ROW_OUT; visit_outs++; }
        else v.kind = ROW_REPEAT;
    }
    if (visit_n == VISIT_MAX) { memmove(visit_rows, visit_rows + 1, (VISIT_MAX - 1) * sizeof(visit_rows[0])); visit_n--; }
    visit_rows[visit_n++] = v;
    render_state();
}

/* 4x a second: the countdown, and the end of a visit nobody finished */
static void visit_timer_cb(lv_timer_t * t) {
    LV_UNUSED(t);
    if (!visit_active) return;
    if (type_page || kiosk_state == KIOSK_SCANNING) visit_last_tick = lv_tick_get(); /* still busy */
    if (lv_tick_elaps(visit_last_tick) >= (uint32_t)scanner_cfg_ctx.visit_s * 1000u) { visit_end(true); return; }
    visit_update_countdown();
}

static void visit_done_cb(lv_event_t * e) {
    LV_UNUSED(e);
    visit_end(true);
}

static void visit_type_cb(lv_event_t * e) {
    LV_UNUSED(e);
    visit_last_tick = lv_tick_get();
    type_open();
}

static lv_obj_t * visit_button(lv_obj_t * parent, const char * text, bool accent, int32_t h, lv_event_cb_t cb) {
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    lv_obj_t * b = lv_button_create(parent);
    lv_obj_set_height(b, h);
    lv_obj_set_style_pad_hor(b, K(16), 0);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_ext_click_area(b, K(6));
    lv_obj_set_style_bg_color(b, lv_color_hex(accent ? st->accent_color_hex : type_key_color()), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t * l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font_dp(16), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(accent ? st->surface_color_hex : st->text_color_hex), 0);
    lv_obj_center(l);
    return b;
}

/* Built with the rest of the kiosk screen; shown only during a visit */
static void visit_build(lv_obj_t * card, bool short_scr) {
    int32_t w = lv_display_get_horizontal_resolution(lv_display_get_default());
    int32_t h = lv_display_get_vertical_resolution(lv_display_get_default());
    bool portrait = w < h;
    bool narrow = (float)w / ui_k < 420.0f;          /* small portrait screens */
    visit_view = lv_obj_create(card);
    lv_obj_remove_style_all(visit_view);
    kiosk_set_ignore_layout(visit_view, true);
    lv_obj_set_size(visit_view, lv_pct(100), lv_pct(100));
    lv_obj_set_scrollable(visit_view, false);
    kiosk_set_clickable(visit_view, false);       /* taps reach the card (touch mode: scan) */
    lv_obj_set_flex_flow(visit_view, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(visit_view, short_scr ? K(6) : K(12), 0);

    lv_obj_t * top = lv_obj_create(visit_view);
    lv_obj_remove_style_all(top);
    lv_obj_set_size(top, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_scrollable(top, false);
    kiosk_set_clickable(top, false);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top, K(10), 0);
    visit_icon = make_card_icon(top, (short_scr || narrow) ? K(44) : K(60));
    if (narrow) kiosk_set_hidden(visit_icon, true);  /* room for the whole card number */
    lv_obj_t * who = lv_obj_create(top);
    lv_obj_remove_style_all(who);
    lv_obj_set_height(who, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(who, 1);
    lv_obj_set_scrollable(who, false);
    kiosk_set_clickable(who, false);
    lv_obj_set_flex_flow(who, LV_FLEX_FLOW_COLUMN);
    visit_who = lv_label_create(who);
    lv_obj_set_width(visit_who, lv_pct(100));
    lv_label_set_long_mode(visit_who, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(visit_who, font_dp((short_scr || narrow) ? 20 : 26), 0);
    lv_obj_set_height(visit_who, lv_font_get_line_height(font_dp((short_scr || narrow) ? 20 : 26))); /* one line */
    visit_sub = lv_label_create(who);
    lv_obj_set_width(visit_sub, lv_pct(100));
    lv_label_set_long_mode(visit_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(visit_sub, font_dp((short_scr || narrow) ? 13 : 15), 0);
    lv_obj_set_height(visit_sub, lv_font_get_line_height(font_dp((short_scr || narrow) ? 13 : 15)));
    int32_t bh = short_scr ? K(40) : K(48);
    if (!portrait) {
        visit_type_btn = visit_button(top, short_scr ? LV_SYMBOL_KEYBOARD : LV_SYMBOL_KEYBOARD "  Type code", false, bh, visit_type_cb);
        visit_done_btn = visit_button(top, LV_SYMBOL_OK "  Done", true, bh, visit_done_cb);
    }

    visit_list = lv_obj_create(visit_view);
    lv_obj_remove_style_all(visit_list);
    lv_obj_set_width(visit_list, lv_pct(100));
    lv_obj_set_flex_grow(visit_list, 1);
    lv_obj_set_scrollable(visit_list, false);
    kiosk_set_clickable(visit_list, false);
    lv_obj_set_style_clip_corner(visit_list, true, 0);
    lv_obj_set_flex_flow(visit_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(visit_list, short_scr ? K(4) : K(8), 0);

    if (portrait) {                               /* big buttons at the bottom, easy to reach */
        lv_obj_t * row = lv_obj_create(visit_view);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_scrollable(row, false);
        kiosk_set_clickable(row, false);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, K(12), 0);
        visit_type_btn = visit_button(row, narrow ? LV_SYMBOL_KEYBOARD "  Type" : LV_SYMBOL_KEYBOARD "  Type code", false, K(56), visit_type_cb);
        visit_done_btn = visit_button(row, LV_SYMBOL_OK "  Done", true, K(56), visit_done_cb);
        lv_obj_set_flex_grow(visit_type_btn, 1);
        lv_obj_set_flex_grow(visit_done_btn, 1);
    }

    lv_obj_t * bot = lv_obj_create(visit_view);
    lv_obj_remove_style_all(bot);
    lv_obj_set_size(bot, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_scrollable(bot, false);
    kiosk_set_clickable(bot, false);
    lv_obj_set_flex_flow(bot, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bot, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bot, K(10), 0);
    visit_bar = lv_bar_create(bot);
    lv_obj_set_height(visit_bar, K(6));
    lv_obj_set_flex_grow(visit_bar, 1);
    kiosk_set_clickable(visit_bar, false);
    visit_left = lv_label_create(bot);
    lv_label_set_text(visit_left, "");
    lv_obj_set_style_text_font(visit_left, font_dp(14), 0);
    kiosk_set_hidden(visit_view, true);
}

/* Colours that follow the theme (called from yonukiosk_apply_display_config) */
static void visit_apply_style(void) {
    if (!visit_view) return;
    const scanner_ui_style_t * st = &scanner_cfg_ctx.ui_style;
    lv_obj_set_style_bg_color(visit_bar, lv_color_hex(type_key_color()), LV_PART_MAIN);
    lv_obj_set_style_bg_color(visit_bar, lv_color_hex(st->accent_color_hex), LV_PART_INDICATOR);
    lv_obj_set_style_text_color(visit_left, lv_color_hex(st->text_color_hex), 0);
    lv_obj_set_style_text_opa(visit_left, LV_OPA_60, 0);
    if (visit_type_btn) {
        lv_obj_set_style_bg_color(visit_type_btn, lv_color_hex(type_key_color()), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(visit_type_btn, 0), lv_color_hex(st->text_color_hex), 0);
    }
    if (visit_done_btn) {
        lv_obj_set_style_bg_color(visit_done_btn, lv_color_hex(st->accent_color_hex), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(visit_done_btn, 0), lv_color_hex(st->surface_color_hex), 0);
    }
}

static void show_scanned_code(const char * barcode_text) {
    if (strlen(barcode_text) == 0) return;
    /* A scan counts as activity, and wakes the screen saver: the code is still processed */
    lv_display_trigger_activity(lv_display_get_default());
    saver_hide();
    type_close(); /* a real scan while typing: the scan wins */

    if (scanner_cfg_ctx.card_reader_enabled) {   /* card reader: items belong to a visit */
        stop_scan_timeout();
        last_scan_missed = false;
        if (kiosk_state == KIOSK_SCANNING) kiosk_state = KIOSK_IDLE;
        scanner_config_notify_scan(barcode_text);
        visit_item(barcode_text);
        return;
    }

    /* A new code always replaces the one on screen straight away and restarts
     * the hold countdown */
    snprintf(last_code, sizeof(last_code), "%s", barcode_text);
    stop_scan_timeout();          /* touch mode: the scanner stops by itself after a read */
    last_scan_missed = false;
    /* Check the item in or out (saved to SQLite, ~1 ms), then show what happened */
    scan_log_record(barcode_text, NULL, NULL, &last_result);
    kiosk_state = KIOSK_SCANNED;
    render_state();
    lv_refr_now(NULL);            /* draw it now */

    /* Lets you test scanner settings while the settings screen is open */
    scanner_config_notify_scan(barcode_text);

    uint32_t hold_ms = scanner_cfg_ctx.result_hold_ms; /* 0 = keep until the next scan */
    if (clear_code_timer) {
        lv_timer_delete(clear_code_timer);
        clear_code_timer = NULL;
    }
    hold_bar_stop();
    if (hold_ms > 0) {
        clear_code_timer = lv_timer_create(auto_clear_timer_cb, hold_ms, NULL);
        lv_timer_set_repeat_count(clear_code_timer, 1);

        /* Bar along the bottom of the card shrinks until the result clears */
        kiosk_set_hidden(hold_bar, false);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, hold_bar);
        lv_anim_set_values(&a, 1000, 0);
        lv_anim_set_duration(&a, hold_ms);
        lv_anim_set_exec_cb(&a, hold_bar_exec);
        lv_anim_start(&a);
    }
}

/* ---- Touch screen mode: tap the card to start / stop scanning ---- */
static void scan_timeout_cb(lv_timer_t * t) {
    LV_UNUSED(t);
    scan_timeout_timer = NULL;
    if (kiosk_state != KIOSK_SCANNING) return;
    last_scan_missed = true;      /* the scanner gave up: say so */
    reset_code_display();
}

static void card_tap_cb(lv_event_t * e) {
    LV_UNUSED(e);
    if (!touch_mode() || serial_fd < 0 || scanner_silent) return;
    if (scanner_cfg_ctx.card_reader_enabled && !visit_active) return; /* tap a card first */
    if (kiosk_state == KIOSK_SCANNING) {
        scanner_config_stop_decode(&scanner_cfg_ctx);
        last_scan_missed = false;
        reset_code_display();
        return;
    }
    if (!scanner_config_start_decode(&scanner_cfg_ctx)) return;
    if (clear_code_timer) { lv_timer_delete(clear_code_timer); clear_code_timer = NULL; }
    hold_bar_stop();
    kiosk_state = KIOSK_SCANNING;
    render_state();
    stop_scan_timeout();
    uint32_t ms = scanner_config_scan_timeout_ms(&scanner_cfg_ctx); /* scanner stops after this */
    if (ms > 0) {
        scan_timeout_timer = lv_timer_create(scan_timeout_cb, ms + 300, NULL);
        lv_timer_set_repeat_count(scan_timeout_timer, 1);
    }
}

/* ---- Status chip: tap to check the connection again ---- */
static void link_monitor_timer(lv_timer_t * timer);

static void check_done_timer(lv_timer_t * t) {
    /* Wait for the scanner's answer (or the 2 s timeout), then show the result */
    if (serial_fd >= 0 && scanner_config_sync_state() == SCANNER_SYNC_WAITING) return;
    lv_timer_delete(t);
    checking_link = false;
    if (serial_fd >= 0) {
        bool silent = scanner_config_link_check(&scanner_cfg_ctx) == SCANNER_LINK_NO_RESPONSE;
        if (silent != scanner_silent) { scanner_silent = silent; reset_code_display(); return; }
    }
    render_state();
}

static void status_chip_cb(lv_event_t * e) {
    LV_UNUSED(e);
    if (checking_link) return;
    checking_link = true;
    render_state();
    if (serial_fd < 0) link_monitor_timer(NULL);                 /* try to reopen the port now */
    if (scanner_cfg_ctx.card_reader_enabled && card_fd < 0) card_reader_open(); /* and the card reader */
    if (serial_fd >= 0) scanner_config_check_scanner(&scanner_cfg_ctx);
    /* Keep the spinner for at least 0.6 s so the check is visible */
    lv_timer_t * t = lv_timer_create(check_done_timer, 600, NULL);
    LV_UNUSED(t);
}

static void cfg_button_event_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        visit_end(false);                        /* a visit doesn't carry on behind Settings */
        scanner_config_set_serial_fd(&scanner_cfg_ctx, serial_fd);
        scanner_config_open(&scanner_cfg_ctx, main_screen);
    }
}

// Signal handler when switching AWAY from this TTY (e.g., Ctrl+Alt+F2)
static void sig_vt_release(int signo) {
    (void)signo;
    ioctl(tty_fd, VT_RELDISP, 1);
}

// Signal handler when switching BACK to this TTY (e.g., Ctrl+Alt+F1)
static void sig_vt_acquire(int signo) {
    (void)signo;
    ioctl(tty_fd, VT_RELDISP, VT_ACKACQ);
    if (lv_screen_active()) {
        lv_obj_invalidate(lv_screen_active());
    }
}

void init_tty_graphics(const char * tty_path) {
    tty_fd = open(tty_path, O_RDWR | O_NOCTTY);
    if (tty_fd < 0) {
        SCANNER_LOG("Failed to open TTY: %s\n", strerror(errno));
        return;
    }

    int vt_num = 2;
    sscanf(tty_path, "/dev/tty%d", &vt_num);

    if (ioctl(tty_fd, VT_ACTIVATE, vt_num) < 0) {
        SCANNER_LOG("Failed to activate VT: %s\n", strerror(errno));
    }
    if (ioctl(tty_fd, VT_WAITACTIVE, vt_num) < 0) {
        SCANNER_LOG("Failed to wait for active VT: %s\n", strerror(errno));
    }
    if (ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) < 0) {
        SCANNER_LOG("Failed to set KD_GRAPHICS: %s\n", strerror(errno));
    }

    struct vt_mode vtm;
    if (ioctl(tty_fd, VT_GETMODE, &vtm) >= 0) {
        vtm.mode = VT_PROCESS;
        vtm.relsig = SIGUSR1;
        vtm.acqsig = SIGUSR2;
        ioctl(tty_fd, VT_SETMODE, &vtm);
    }

    signal(SIGUSR1, sig_vt_release);
    signal(SIGUSR2, sig_vt_acquire);
}

// Call this when your application shuts down cleanly
void cleanup_tty_graphics(void) {
    if (tty_fd >= 0) {
        ioctl(tty_fd, KDSETMODE, KD_TEXT);
        close(tty_fd);
        tty_fd = -1;
    }
}

// Find active item in memory
// static yonueye_tracked_item_t* yonueye_find_active_item(const char * barcode) {
//     for(int i = 0; i < YONUEYE_MAX_ITEMS; i++) {
//         if(item_database[i].active && strcmp(item_database[i].barcode, barcode) == 0) {
//             return &item_database[i];
//         }
//     }
//     return NULL;
// }

// Register a new check-in item and shift rows down in memory/table
// static yonueye_tracked_item_t* yonueye_register_item(const char * barcode, const char * time_str, time_t now) {
//     for(int i = 0; i < YONUEYE_MAX_ITEMS; i++) {
//         if(!item_database[i].active) {
//             item_database[i].active = 1;
//             snprintf(item_database[i].barcode, sizeof(item_database[i].barcode), "%s", barcode);
//             item_database[i].checkin_time = now;
            
//             if(active_row_count < MAX_TABLE_ROWS) {
//                 active_row_count++;
//             }
            
//             // Shift table contents down from row 1 to make room at top
//             for(int r = active_row_count; r > 1; r--) {
//                 if(r > MAX_TABLE_ROWS) continue;
//                 const char * col0 = lv_table_get_cell_value(table_log, r - 1, 0);
//                 const char * col1 = lv_table_get_cell_value(table_log, r - 1, 1);
//                 const char * col2 = lv_table_get_cell_value(table_log, r - 1, 2);
//                 const char * col3 = lv_table_get_cell_value(table_log, r - 1, 3);
//                 const char * col4 = lv_table_get_cell_value(table_log, r - 1, 4);

//                 lv_table_set_cell_value(table_log, r, 0, col0 ? col0 : "");
//                 lv_table_set_cell_value(table_log, r, 1, col1 ? col1 : "");
//                 lv_table_set_cell_value(table_log, r, 2, col2 ? col2 : "");
//                 lv_table_set_cell_value(table_log, r, 3, col3 ? col3 : "");
//                 lv_table_set_cell_value(table_log, r, 4, col4 ? col4 : "");
//             }

//             // Update row index references for shifted items
//             for(int j = 0; j < YONUEYE_MAX_ITEMS; j++) {
//                 if(item_database[j].active && item_database[j].row_index > 0 && &item_database[j] != &item_database[i]) {
//                     if(item_database[j].row_index < MAX_TABLE_ROWS) {
//                         item_database[j].row_index++;
//                     }
//                 }
//             }

//             // Place new item at Row 1 (Top)
//             item_database[i].row_index = 1;
//             lv_table_set_cell_value(table_log, 1, 0, barcode);
//             lv_table_set_cell_value(table_log, 1, 1, "CHECKED IN");
//             lv_table_set_cell_value(table_log, 1, 2, time_str);
//             lv_table_set_cell_value(table_log, 1, 3, "-");
//             lv_table_set_cell_value(table_log, 1, 4, "In Use...");

//             return &item_database[i];
//         }
//     }
//     return NULL;
// }

// Process scanned strings coming from serial port
// static void process_scanned_barcode(const char * barcode_text) {
//     if(strlen(barcode_text) == 0) return;

//     // Standard Check-In / Check-Out Logic
//     time_t now = time(NULL);
//     struct tm * tinfo = localtime(&now);
//     char time_buf[16];
//     strftime(time_buf, sizeof(time_buf), "%H:%M:%S", tinfo);

//     yonueye_tracked_item_t * item = yonueye_find_active_item(barcode_text);

//     if(item == NULL) {
//         item = yonueye_register_item(barcode_text, time_buf, now);
//         if(item) {
//             lv_label_set_text_fmt(lbl_status, "Checked IN: %s", barcode_text);
//         }
//     } else {
//         double diff_seconds = difftime(now, item->checkin_time);
//         int hours = (int)(diff_seconds / 3600);
//         int mins = (int)((diff_seconds - (hours * 3600)) / 60);
//         int secs = (int)(diff_seconds) % 60;
        
//         char dur_buf[32];
//         if(hours > 0) {
//             snprintf(dur_buf, sizeof(dur_buf), "%dh %dm %ds", hours, mins, secs);
//         } else {
//             snprintf(dur_buf, sizeof(dur_buf), "%dm %ds", mins, secs);
//         }

//         int r = item->row_index;
//         if(r > 0 && r <= MAX_TABLE_ROWS) {
//             lv_table_set_cell_value(table_log, r, 1, "CHECKED OUT");
//             lv_table_set_cell_value(table_log, r, 3, time_buf);
//             lv_table_set_cell_value(table_log, r, 4, dur_buf);
//         }

//         lv_label_set_text_fmt(lbl_status, "Checked OUT: %s | Duration: %s", barcode_text, dur_buf);
//         item->active = 0; 
//     }
// }

static void setup_serial(const char * port_path);

/* The scanner was unplugged: close the port and show it */
static void serial_lost(void) {
    if (serial_fd >= 0) close(serial_fd);
    serial_fd = -1;
    rx_index = 0;
    scanner_silent = false;
    scanner_config_set_serial_fd(&scanner_cfg_ctx, -1);
    if (clear_code_timer) { lv_timer_delete(clear_code_timer); clear_code_timer = NULL; }
    reset_code_display();
}

/* Every few minutes: pick up settings changed on the scanner with a setup barcode,
 * so the app follows them. Not while a touch-mode scan is running. */
#define SCANNER_CHECK_MS (5 * 60 * 1000)
static void scanner_check_timer(lv_timer_t * t) {
    LV_UNUSED(t);
    if (serial_fd < 0 || kiosk_state == KIOSK_SCANNING || checking_link) return;
    scanner_config_check_scanner(&scanner_cfg_ctx);
}

/* Once a second: reconnect when the port comes back, notice when it disappears,
 * and notice when the scanner stops answering (wired link, no power) */
static void link_monitor_timer(lv_timer_t * timer) {
    LV_UNUSED(timer);
    if (serial_fd < 0) {
        if (access(offline_port, F_OK) != 0) return;   /* still unplugged */
        setup_serial(offline_port);
        if (serial_fd < 0) return;
        scanner_config_set_serial_fd(&scanner_cfg_ctx, serial_fd); /* baud rate + re-read settings */
        reset_code_display();
        return;
    }
    if (access(offline_port, F_OK) != 0) {              /* port node removed (USB unplugged) */
        serial_lost();
        return;
    }
    bool silent = scanner_config_link_check(&scanner_cfg_ctx) == SCANNER_LINK_NO_RESPONSE;
    if (silent != scanner_silent) {
        scanner_silent = silent;
        if (silent || kiosk_state == KIOSK_NO_RESPONSE) reset_code_display(); /* keep a shown result when it recovers */
    }
}

// Periodic timer to poll bytes from the hardware serial port
static void serial_poll_timer(lv_timer_t * timer) {
    LV_UNUSED(timer);
    if (serial_fd < 0) return;

    /* Read everything that's waiting (two codes back to back can be > 64 bytes) */
    uint8_t temp_buf[640];
    int n = 0;
    for (;;) {
        int r = read(serial_fd, temp_buf + n, 256);
        if (r > 0) { n += r; if (n + 256 > 512) break; continue; }
        if (r == 0 && n == 0) { n = 0; break; }               /* hang-up, handled below */
        if (r < 0 && n > 0) break;                             /* read all for now */
        if (r < 0) { n = -1; }
        break;
    }
    /* Unplugged: read() fails (EIO/ENODEV), or returns 0 = hang-up (VMIN is 1, so
     * "no data yet" is EAGAIN, never 0) */
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        serial_lost();
        return;
    }
    if (n < 0) n = 0;
    /* Take out the scanner's own replies (ACK/NAK, current settings): only barcode
     * bytes are left. Called even with no new bytes so timeouts are handled. */
    n = (int)scanner_config_rx_filter(&scanner_cfg_ctx, temp_buf, (size_t)n, sizeof(temp_buf));

    if (n > 0) {
        for (int i = 0; i < n; i++) {
            char c = (char)temp_buf[i];

            if (c == 0x02 || c == 0x04 || c == 0x05) continue;
            if (rx_index == 0 && (c == ',' || c == '$')) continue;

            if (c >= 32 && c <= 126) {
                if (rx_index < (int)sizeof(rx_buffer) - 1) {
                    rx_buffer[rx_index++] = c;
                }
            } else if (c == '\n' || c == '\r') {
                if (rx_index > 0) {
                    rx_buffer[rx_index] = '\0';
                    show_scanned_code(rx_buffer);
                    rx_index = 0;
                }
            }
        }
    }
}

// Setup UART Serial Connection
static void setup_serial(const char * port_path) {
    serial_fd = open(port_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (serial_fd < 0) {
        static bool reported = false; /* print once, not on every reconnect attempt */
        if (!reported) SCANNER_LOG("Error opening serial port: %s\n", strerror(errno));
        reported = true;
        return;
    }

    struct termios tty;
    tcgetattr(serial_fd, &tty);

    cfsetispeed(&tty, B9600);
    cfsetospeed(&tty, B9600);

    tty.c_cflag |= (CLOCAL | CREAD);
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;
    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;

    tty.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    tty.c_oflag &= ~OPOST;
    tty.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tty.c_cc[VMIN] = 1;  /* with O_NONBLOCK: no data = EAGAIN, so read() == 0 only means hang-up */
    tty.c_cc[VTIME] = 0;

    tcsetattr(serial_fd, TCSANOW, &tty);
}

static void clock_timer_cb(lv_timer_t * t) {
    LV_UNUSED(t);
    if (!lbl_clock) return;
    char buf[32];
    fmt_clock((long long)time(NULL) * 1000, buf, sizeof(buf));
    if (strcmp(lv_label_get_text(lbl_clock), buf) != 0) lv_label_set_text(lbl_clock, buf); /* redraw only on change */
}

/* Build the kiosk screen for the current size. Called at start, and again
 * when the interface size changes in Settings. */
static void kiosk_build_ui(void) {
    lv_display_t * disp = lv_display_get_default();
    int32_t hor_res = disp ? lv_display_get_horizontal_resolution(disp) : 480;
    int32_t ver_res = disp ? lv_display_get_vertical_resolution(disp) : 320;

    /* Scale (px per dp), shared with the settings screen: grows with the screen */
    ui_k = scanner_config_screen_scale(&scanner_cfg_ctx);
    float w_dp = (float)hor_res / ui_k;
    float h_dp = (float)ver_res / ui_k;
    bool narrow = w_dp < 600.0f;  /* e.g. 3.5" landscape or any portrait screen */
    bool short_scr = h_dp < 400.0f;

    lv_obj_clean(main_screen); /* start from scratch when rebuilding at a new size */
    lv_obj_set_scrollable(main_screen, false);
    lv_obj_set_style_pad_all(main_screen, 0, 0);

    /* ---- Header: [settings] [title ........] [(o) status] ---- */
    int32_t header_h = short_scr ? K(60) : K(72);
    int32_t margin = short_scr ? K(12) : K(20);

    lv_obj_t * header = lv_obj_create(main_screen);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, hor_res, header_h);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_pad_hor(header, margin, 0);
    lv_obj_set_style_pad_column(header, K(12), 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(header, false);

    cfg_btn = lv_button_create(header);
    lv_obj_set_height(cfg_btn, K(48));
    lv_obj_set_style_min_width(cfg_btn, K(48), 0);
    lv_obj_set_style_pad_hor(cfg_btn, narrow ? 0 : K(16), 0);
    lv_obj_set_style_radius(cfg_btn, K(14), 0);
    lv_obj_set_style_shadow_width(cfg_btn, 0, 0);
    lv_obj_set_ext_click_area(cfg_btn, K(6));
    lv_obj_add_event_cb(cfg_btn, cfg_button_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t * cfg_lbl = lv_label_create(cfg_btn);
    lv_label_set_text(cfg_lbl, narrow ? LV_SYMBOL_SETTINGS : LV_SYMBOL_SETTINGS "  Settings");
    lv_obj_set_style_text_font(cfg_lbl, font_dp(16), 0);
    lv_obj_center(cfg_lbl);

    /* Title with the live date and time underneath */
    lv_obj_t * title_col = lv_obj_create(header);
    lv_obj_remove_style_all(title_col);
    lv_obj_set_height(title_col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(title_col, 1);
    lv_obj_set_flex_flow(title_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(title_col, K(2), 0);
    lv_obj_set_scrollable(title_col, false);
    lbl_title = lv_label_create(title_col);
    lv_label_set_text(lbl_title, KIOSK_TITLE);
    lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl_title, lv_pct(100));
    lv_obj_set_style_text_font(lbl_title, font_dp(narrow ? 16 : 20), 0); /* smaller on narrow screens so it fits */
    lbl_clock = lv_label_create(title_col);
    lv_obj_set_style_text_font(lbl_clock, font_dp(narrow ? 13 : 14), 0);
    lv_obj_set_style_text_opa(lbl_clock, LV_OPA_70, 0);
    lv_label_set_long_mode(lbl_clock, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl_clock, lv_pct(100));
    clock_timer_cb(NULL);

    status_chip = lv_obj_create(header);
    lv_obj_remove_style_all(status_chip);
    lv_obj_set_size(status_chip, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(status_chip, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(status_chip, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(status_chip, K(14), 0);
    lv_obj_set_style_pad_ver(status_chip, K(8), 0);
    lv_obj_set_style_pad_column(status_chip, K(8), 0);
    lv_obj_set_flex_flow(status_chip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status_chip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    status_led = lv_led_create(status_chip);
    lv_obj_set_size(status_led, K(10), K(10));
    lv_obj_set_style_shadow_spread(status_led, K(2), 0);
    status_spin = lv_label_create(status_chip);
    lv_label_set_text(status_spin, LV_SYMBOL_REFRESH);
    lv_obj_set_style_text_font(status_spin, font_dp(14), 0);
    {
        int32_t sz = lv_font_get_line_height(font_dp(14));
        lv_obj_set_size(status_spin, sz, sz);
        lv_obj_set_style_text_align(status_spin, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_transform_pivot_x(status_spin, sz / 2, 0);
        lv_obj_set_style_transform_pivot_y(status_spin, sz / 2, 0);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, status_spin);
        lv_anim_set_values(&a, 0, 3600);
        lv_anim_set_duration(&a, 900);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_exec_cb(&a, spin_exec);
        lv_anim_start(&a);
        kiosk_set_hidden(status_spin, true);
    }
    lbl_status = lv_label_create(status_chip);
    lv_obj_set_style_text_font(lbl_status, font_dp(14), 0);
    /* Tap the status to check the connection again */
    kiosk_set_clickable(status_chip, true);
    lv_obj_set_ext_click_area(status_chip, K(8));
    lv_obj_add_event_cb(status_chip, status_chip_cb, LV_EVENT_CLICKED, NULL);

    /* ---- Result card: fills the rest of the screen ---- */
    card_code = lv_obj_create(main_screen);
    lv_obj_set_size(card_code, hor_res - 2 * margin, ver_res - header_h - margin);
    lv_obj_align(card_code, LV_ALIGN_TOP_MID, 0, header_h);
    lv_obj_set_style_border_width(card_code, K(2), 0);
    lv_obj_set_style_radius(card_code, K(24), 0);
    lv_obj_set_style_pad_all(card_code, short_scr ? K(16) : K(32), 0);
    lv_obj_set_style_pad_row(card_code, short_scr ? K(10) : K(16), 0);
    lv_obj_set_style_shadow_width(card_code, 0, 0);
    lv_obj_set_flex_flow(card_code, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card_code, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(card_code, false);
    kiosk_set_clickable(card_code, true);                         /* touch mode: tap to scan */
    lv_obj_add_event_cb(card_code, card_tap_cb, LV_EVENT_CLICKED, NULL);

    card_icon = make_card_icon(card_code, short_scr ? K(76) : K(120));
    lv_obj_set_style_margin_bottom(card_icon, short_scr ? K(2) : K(8), 0);
    kiosk_set_hidden(card_icon, true);

    lbl_caption = lv_label_create(card_code);
    lv_obj_set_style_text_font(lbl_caption, font_dp(14), 0);
    lv_obj_set_style_text_letter_space(lbl_caption, K(2), 0);

    lbl_code = lv_label_create(card_code);
    lv_obj_set_width(lbl_code, lv_pct(100));
    lv_label_set_long_mode(lbl_code, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl_code, LV_TEXT_ALIGN_CENTER, 0);

    lbl_detail = lv_label_create(card_code);
    lv_obj_set_width(lbl_detail, lv_pct(100));
    lv_label_set_long_mode(lbl_detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl_detail, font_dp(24), 0);
    kiosk_set_hidden(lbl_detail, true);

    lbl_hint = lv_label_create(card_code);
    lv_obj_set_width(lbl_hint, lv_pct(100));
    lv_label_set_long_mode(lbl_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl_hint, font_dp(16), 0);

    hold_bar = lv_bar_create(card_code);
    kiosk_set_ignore_layout(hold_bar, true);
    lv_obj_set_size(hold_bar, lv_pct(60), K(4));
    lv_obj_align(hold_bar, LV_ALIGN_BOTTOM_MID, 0, short_scr ? K(6) : K(12));

    /* "Can't scan? Type the code": bottom of the card, above the hold bar. The
     * card keeps room for it so a result never runs under it. */
    {
        int32_t bh = short_scr ? K(40) : K(48);
        int32_t pad = short_scr ? K(16) : K(32);
        int32_t lift = short_scr ? K(8) : K(12);                /* raise the button a little off the card edge */
        lv_obj_set_style_pad_bottom(card_code, pad + bh + lift, 0);
        card_pad = pad;                                        /* card reader on: no type button here */
        card_pad_btn = pad + bh + lift;
        type_btn = lv_button_create(card_code);
        kiosk_set_ignore_layout(type_btn, true);
        lv_obj_set_height(type_btn, bh);
        lv_obj_set_style_pad_hor(type_btn, K(20), 0);
        lv_obj_set_style_radius(type_btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_shadow_width(type_btn, 0, 0);
        lv_obj_set_ext_click_area(type_btn, K(6));
        lv_obj_add_event_cb(type_btn, type_btn_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t * tl = lv_label_create(type_btn);
        lv_label_set_text(tl, LV_SYMBOL_KEYBOARD "  Can't scan? Type the code");
        lv_obj_set_style_text_font(tl, font_dp(16), 0);
        lv_obj_center(tl);
        int32_t below = short_scr ? K(12) : K(24);              /* space under the button, for the hold bar */
        lv_obj_align(type_btn, LV_ALIGN_BOTTOM_MID, 0, pad + bh - below - lift);
        lv_obj_align(hold_bar, LV_ALIGN_BOTTOM_MID, 0, bh + (short_scr ? K(6) : K(12))); /* same place as before */
    }
    lv_bar_set_range(hold_bar, 0, 1000);
    lv_obj_set_style_bg_opa(hold_bar, LV_OPA_10, LV_PART_MAIN);
    kiosk_set_hidden(hold_bar, true);

    visit_build(card_code, short_scr);

    yonukiosk_apply_display_config();
}

void yonukiosk_init(const char *port_path, bool touch_mode) {
    LV_UNUSED(touch_mode);

    /* Show all times in Malaysia time (GMT+8, no daylight saving), whatever the
     * Pi or container is set to. The database keeps plain Unix ms, so it is unaffected. */
    setenv("TZ", "<+08>-8", 1);
    tzset();

    init_tty_graphics("/dev/tty2");
    setup_serial(port_path);
    scanner_config_init(&scanner_cfg_ctx, serial_fd); /* also loads saved settings */
    scan_log_open(SCAN_LOG_FILE);                     /* database of scanned codes */
    scanner_cfg_ctx.on_style_changed = on_cfg_style_changed;

    snprintf(offline_port, sizeof(offline_port), "%s", port_path ? port_path : "serial port");
    kiosk_state = (serial_fd >= 0) ? KIOSK_IDLE : KIOSK_OFFLINE;

    main_screen = lv_screen_active();
    kiosk_build_ui();

    if (is_mpi3511_display()) {
        lv_indev_t * indev = lv_indev_get_next(NULL);
        while (indev != NULL) {
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
                lv_evdev_set_swap_axes(indev, true);
                lv_evdev_set_calibration(indev, 0, 4095, 4095, 0);
            }
            indev = lv_indev_get_next(indev);
        }
    }

    yonukiosk_apply_display_config();
    lv_timer_create(serial_poll_timer, 20, NULL);  /* every 20 ms: scans show without delay */
    lv_timer_create(link_monitor_timer, 1000, NULL);
    lv_timer_create(clock_timer_cb, 250, NULL);
    lv_timer_create(saver_timer_cb, 500, NULL);
    lv_timer_create(card_poll_timer, 20, NULL);   /* card reader: key presses, and finding it */
    lv_timer_create(visit_timer_cb, 250, NULL);   /* visit countdown */
    lv_timer_create(scanner_check_timer, SCANNER_CHECK_MS, NULL); /* follow setup barcodes scanned meanwhile */    /* screen saver: idle check + drifting clock */    /* live clock: checked 4x a second so seconds tick on time */
}
