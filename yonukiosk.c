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
#include <xf86drm.h>
#include "scanner_config.h"

#include "assets/scroll_up_qr.h"
#include "assets/scroll_down_qr.h"

// UI Widgets for Full-Screen Layout (1920x1080)
// static lv_obj_t * ta_barcode;
// static lv_obj_t * table_log;
static lv_obj_t * main_screen = NULL;
static lv_obj_t * lbl_title = NULL;
static lv_obj_t * lbl_status;
static lv_obj_t * card_code;
static lv_obj_t * lbl_code;
static lv_obj_t * lbl_hint;
static lv_timer_t * clear_code_timer = NULL;

// Serial Communication Variables
static int serial_fd = -1;
static char rx_buffer[128];
static int rx_index = 0;
static int tty_fd = -1;
// static int drm_ctrl_fd = -1;

static scanner_config_ctx_t scanner_cfg_ctx;
// static const char *MAIN_CFG_BTN_MAP[] = { LV_SYMBOL_SETTINGS " CFG", NULL };

#define BARCODE_SCROLL_UP   "CMD_SCROLL_UP"
#define BARCODE_SCROLL_DOWN "CMD_SCROLL_DOWN"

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

static void yonukiosk_apply_display_config(void) {
    /* Always style the kiosk screen, even while the settings screen is in front */
    lv_obj_t * screen = main_screen ? main_screen : lv_screen_active();
    if (!screen) return;

    uint32_t bg_hex = scanner_cfg_ctx.ui_style.bg_color_hex;
    uint32_t txt_hex = scanner_cfg_ctx.ui_style.text_color_hex;
    const lv_font_t * font = scanner_config_get_font(scanner_cfg_ctx.ui_style.text_size_px);

    lv_obj_set_style_bg_color(screen, lv_color_hex(bg_hex), 0);
    if (lbl_title) {
        lv_obj_set_style_text_color(lbl_title, lv_color_hex(txt_hex), 0);
    }

    if (card_code) {
        lv_obj_set_style_bg_color(card_code, lv_color_hex(scanner_cfg_ctx.ui_style.surface_color_hex), 0);
        lv_obj_set_style_border_color(card_code, lv_color_hex(scanner_cfg_ctx.ui_style.accent_color_hex), 0);
    }
    if (lbl_hint) {
        lv_obj_set_style_text_color(lbl_hint, lv_color_hex(txt_hex), 0);
        lv_obj_set_style_text_font(lbl_hint, font, 0);
    }
    if (lbl_code) {
        lv_obj_set_style_text_color(lbl_code, lv_color_hex(txt_hex), 0);
        lv_obj_set_style_text_font(lbl_code, font, 0);
    }
}

/* Called by the settings screen when a display setting changes, and when it closes */
static void on_cfg_style_changed(scanner_config_ctx_t * ctx) {
    LV_UNUSED(ctx);
    yonukiosk_apply_display_config();
}

static void reset_code_display(void) {
    uint32_t txt_hex = scanner_cfg_ctx.ui_style.text_color_hex;
    if (lbl_code) {
        lv_label_set_text(lbl_code, "Ready to Scan");
        lv_obj_set_style_text_color(lbl_code, lv_color_hex(txt_hex), 0);
    }
    if (lbl_hint) {
        lv_label_set_text(lbl_hint, "Present a barcode to view code");
        lv_obj_set_style_text_color(lbl_hint, lv_color_hex(txt_hex), 0);
    }
    if (lbl_status && serial_fd >= 0) {
        lv_label_set_text(lbl_status, "Scanner Ready");
        lv_obj_set_style_text_color(lbl_status, lv_color_hex(0xA6E3A1), 0);
    }
}

static void auto_clear_timer_cb(lv_timer_t * timer) {
    LV_UNUSED(timer);
    reset_code_display();
    if (clear_code_timer) {
        lv_timer_delete(clear_code_timer);
        clear_code_timer = NULL;
    }
}

static void show_scanned_code(const char * barcode_text) {
    if (strlen(barcode_text) == 0) return;

    if (lbl_code) {
        lv_label_set_text(lbl_code, barcode_text);
        lv_obj_set_style_text_color(lbl_code, lv_color_hex(scanner_cfg_ctx.ui_style.text_color_hex), 0);
    }
    if (lbl_hint) {
        lv_label_set_text(lbl_hint, "Scanned Code");
    }
    if (lbl_status) {
        lv_label_set_text_fmt(lbl_status, "Read: %s", barcode_text);
        lv_obj_set_style_text_color(lbl_status, lv_color_hex(0xA6E3A1), 0);
    }

    /* Lets you test scanner settings while the settings screen is open */
    scanner_config_notify_scan(barcode_text);

    uint32_t hold_ms = scanner_cfg_ctx.result_hold_ms; /* 0 = keep until the next scan */
    if (clear_code_timer) {
        lv_timer_delete(clear_code_timer);
        clear_code_timer = NULL;
    }
    if (hold_ms > 0) {
        clear_code_timer = lv_timer_create(auto_clear_timer_cb, hold_ms, NULL);
        lv_timer_set_repeat_count(clear_code_timer, 1);
    }
}

static void cfg_button_event_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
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
        perror("Failed to open TTY");
        return;
    }

    int vt_num = 2;
    sscanf(tty_path, "/dev/tty%d", &vt_num);

    if (ioctl(tty_fd, VT_ACTIVATE, vt_num) < 0) {
        perror("Failed to activate VT");
    }
    if (ioctl(tty_fd, VT_WAITACTIVE, vt_num) < 0) {
        perror("Failed to wait for active VT");
    }
    if (ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) < 0) {
        perror("Failed to set KD_GRAPHICS");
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

//     // 1. Check for Special Scroll Commands
//     if(strcmp(barcode_text, BARCODE_SCROLL_UP) == 0) {
//         if(lv_obj_get_scroll_y(table_log) <= 0) {
//             lv_label_set_text(lbl_status, "Already at the top!");
//         } else {
//             lv_obj_scroll_by(table_log, 0, 200, LV_ANIM_ON);
//             lv_label_set_text(lbl_status, "Command: Scrolled Up");
//         }
//         return;
//     }
//     else if(strcmp(barcode_text, BARCODE_SCROLL_DOWN) == 0) {
//         lv_obj_scroll_by(table_log, 0, -200, LV_ANIM_ON);
//         lv_label_set_text(lbl_status, "Command: Scrolled Down");
//         return;
//     }

//     // 2. Standard Check-In / Check-Out Logic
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

// Periodic timer to poll bytes from the hardware serial port
static void serial_poll_timer(lv_timer_t * timer) {
    LV_UNUSED(timer);
    if (serial_fd < 0) return;

    char temp_buf[32];
    int n = read(serial_fd, temp_buf, sizeof(temp_buf) - 1);

    if (n > 0) {
        for (int i = 0; i < n; i++) {
            char c = temp_buf[i];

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
        perror("Error opening serial port");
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

    tcsetattr(serial_fd, TCSANOW, &tty);
}

void yonukiosk_init(const char *port_path, bool touch_mode) {
    LV_UNUSED(touch_mode);

    init_tty_graphics("/dev/tty2");
    setup_serial(port_path);
    scanner_config_init(&scanner_cfg_ctx, serial_fd); /* also loads saved settings */
    scanner_cfg_ctx.on_style_changed = on_cfg_style_changed;

    lv_display_t * disp = lv_display_get_default();
    int32_t hor_res = disp ? lv_display_get_horizontal_resolution(disp) : 480;
    int32_t ver_res = disp ? lv_display_get_vertical_resolution(disp) : 320;

    float scale_x = (float)hor_res / 480.0f;
    float scale_y = (float)ver_res / 320.0f;

    main_screen = lv_screen_active();
    lv_obj_set_scrollable(main_screen, false);

    lv_obj_t * cfg_btn = lv_button_create(main_screen);
    lv_obj_set_size(cfg_btn, (int32_t)(78 * scale_x), (int32_t)(32 * scale_y));
    lv_obj_align(cfg_btn, LV_ALIGN_TOP_LEFT, (int32_t)(6 * scale_x), (int32_t)(6 * scale_y));
    lv_obj_set_style_bg_color(cfg_btn, lv_color_hex(0x45475A), 0);
    lv_obj_add_event_cb(cfg_btn, cfg_button_event_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t * cfg_lbl = lv_label_create(cfg_btn);
    lv_label_set_text(cfg_lbl, LV_SYMBOL_SETTINGS " CFG");
    lv_obj_set_style_text_font(cfg_lbl, &lv_font_montserrat_10, 0);
    lv_obj_center(cfg_lbl);

    lbl_title = lv_label_create(main_screen);
    lv_label_set_text(lbl_title, "YONUKIOSK BARCODE SCANNER");
    lv_obj_align(lbl_title, LV_ALIGN_TOP_MID, 0, (int32_t)(6 * scale_y));

    lbl_status = lv_label_create(main_screen);
    lv_label_set_text(lbl_status, (serial_fd >= 0) ? "Scanner Ready" : "COM Disconnected");
    lv_obj_align(lbl_status, LV_ALIGN_TOP_MID, 0, (int32_t)(24 * scale_y));

    card_code = lv_obj_create(main_screen);
    lv_obj_set_size(card_code, hor_res - (int32_t)(24 * scale_x), ver_res - (int32_t)(62 * scale_y));
    lv_obj_align(card_code, LV_ALIGN_BOTTOM_MID, 0, (int32_t)(-8 * scale_y));
    lv_obj_set_style_border_width(card_code, 2, 0);
    lv_obj_set_style_radius(card_code, 14, 0);
    lv_obj_set_flex_flow(card_code, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card_code, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(card_code, false);

    lbl_hint = lv_label_create(card_code);
    lv_label_set_text(lbl_hint, "Present a barcode to view code");

    lbl_code = lv_label_create(card_code);
    lv_label_set_text(lbl_code, "Ready to Scan");
    lv_obj_set_style_margin_top(lbl_code, 8, 0);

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
    lv_timer_create(serial_poll_timer, 100, NULL);

    if (serial_fd < 0) {
        lv_label_set_text_fmt(lbl_status, "Failed to open %s", port_path);
        lv_obj_set_style_text_color(lbl_status, lv_color_hex(0xF38BA8), 0);
    }
}
