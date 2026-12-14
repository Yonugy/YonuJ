#include <unistd.h>
#include <pthread.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lvgl/lvgl.h>

#include "lib/driver_backends.h"
#include "lib/simulator_util.h"
#include "lib/simulator_settings.h"

#include "../yonukiosk/yonukiosk.h"
// #include "../lvgl/src/drivers/display/fb/lv_linux_fbdev.h"
// #include "lvgl/src/drivers/display/fbdev/lv_linux_fbdev.h"

/* Internal functions */
static void configure_simulator(int argc, char ** argv);
static void print_lvgl_version(void);
static void print_usage(void);

/* contains the name of the selected backend if user
 * has specified one on the command line */
static char * selected_backend;
static char * selected_serial_port = "/dev/ttyACM0";
static bool touch_mode_enabled = false;
static bool display_is_mpi3511 = false;
static const char * input_arg = NULL;   /* -i: event number or part of the touchscreen's name */
// static bool has_pointer_device = false;

/* Global simulator settings, defined in lv_linux_backend.c */
extern simulator_settings_t settings;

bool is_mpi3511_display(void)
{
    return display_is_mpi3511;
}

#define BIT_SET(arr, bit) ((arr[(bit) / (8 * sizeof(long))] >> ((bit) % (8 * sizeof(long)))) & 1UL)

/* Does text contain part, ignoring upper/lower case? */
static bool contains_nocase(const char *text, const char *part)
{
    size_t n = strlen(part);
    for (; *text; text++) {
        size_t i = 0;
        while (i < n && text[i] && tolower((unsigned char)text[i]) == tolower((unsigned char)part[i])) i++;
        if (i == n) return true;
    }
    return n == 0;
}

/* Find the touchscreen's /dev/input/eventN.
 * name_part: part of the device name (any case), e.g. "ADS7846" or "Touch".
 *            NULL or "" = the first device that looks like a touchscreen.
 * Writes the path into out and returns true when found. */
static bool find_touch_event(const char *name_part, char *out, size_t out_size)
{
    DIR *d = opendir("/dev/input");
    if (!d) { perror("/dev/input"); return false; }
    bool found = false;
    int best = -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        int num;
        if (sscanf(e->d_name, "event%d", &num) != 1) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", num);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        char name[256] = "";
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        unsigned long abs[(ABS_MAX + 1) / (8 * sizeof(long)) + 1] = {0};
        unsigned long key[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = {0};
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
        close(fd);

        bool touch = BIT_SET(abs, ABS_MT_POSITION_X) || (BIT_SET(abs, ABS_X) && BIT_SET(key, BTN_TOUCH));
        bool match = (name_part && name_part[0]) ? contains_nocase(name, name_part) : touch;
        printf("[input] %s: \"%s\"%s\n", path, name, touch ? " (touch)" : "");
        /* Several matches: take the lowest number, so the choice is the same every boot */
        if (match && (best < 0 || num < best)) {
            best = num;
            snprintf(out, out_size, "%s", path);
            found = true;
        }
    }
    closedir(d);
    if (found) printf("[input] using %s\n", out);
    else printf("[input] no touchscreen found%s%s\n", name_part && name_part[0] ? " named " : "", name_part ? name_part : "");
    return found;
}

/* Point LVGL's evdev driver at the touchscreen.
 * -i 4      -> /dev/input/event4 (fixed number, the old way)
 * -i ADS    -> the device whose name contains "ADS" (any case)
 * no -i     -> the first device that looks like a touchscreen
 * The event number can change between boots; the name doesn't. */
static void select_touch_device(void)
{
    char dev_path[64];
    bool is_number = input_arg && input_arg[0] && strspn(input_arg, "0123456789") == strlen(input_arg);
    if (is_number) {
        snprintf(dev_path, sizeof(dev_path), "/dev/input/event%s", input_arg);
    } else if (!find_touch_event(input_arg, dev_path, sizeof(dev_path))) {
        return; /* nothing found: leave LV_LINUX_EVDEV_POINTER_DEVICE as it is */
    }
    setenv("LV_LINUX_EVDEV_POINTER_DEVICE", dev_path, 1);
}

static uint32_t custom_tick_get(void)
{
    struct timespec tv;
    clock_gettime(CLOCK_MONOTONIC, &tv);
    return (tv.tv_sec * 1000U) + (tv.tv_nsec / 1000000U);
}

/**
 * @brief Print LVGL version
 */
static void print_lvgl_version(void)
{
    fprintf(stdout, "%d.%d.%d-%s\n",
            LVGL_VERSION_MAJOR,
            LVGL_VERSION_MINOR,
            LVGL_VERSION_PATCH,
            LVGL_VERSION_INFO);
}

// /**
//  * @brief Print usage information
//  */
static void print_usage(void)
{
    fprintf(stdout,
        "\nlvglsim [-V] [-B] [-f] [-m] [-t] [-C] [-b backend_name] [-W window_width] [-H window_height] [-R rotation] [-u uart/usb] [-i event_number|name]\n\n");    fprintf(stdout, "-V print LVGL version\n");
    fprintf(stdout, "-B list supported backends\n");
    fprintf(stdout, "-f fullscreen\n");
    fprintf(stdout, "-m maximize\n");
    fprintf(stdout, "-t enable touch screen mode (hides on-screen barcode controls)\n");
    fprintf(stdout, "-C indicate display is MPI3511\n");
    fprintf(stdout, "-u select serial port style (uart or usb)\n");
    fprintf(stdout, "-i touchscreen: event number (e.g. 4) or part of its name (e.g. ADS7846);\n"
                    "   without -i the first touchscreen found is used\n");
}

// /**
//  * @brief Configure simulator
//  * @description process arguments received by the program to select
//  * appropriate options
//  * @param argc the count of arguments in argv
//  * @param argv The arguments
//  */
static void configure_simulator(int argc, char ** argv)
{
    int opt = 0;

    selected_backend = NULL;
    driver_backends_register();

    const char * env_w = getenv("LV_SIM_WINDOW_WIDTH");
    const char * env_h = getenv("LV_SIM_WINDOW_HEIGHT");
    /* Default values */
    settings.window_width = atoi(env_w ? env_w : "1000");
    settings.window_height = atoi(env_h ? env_h : "1080");
    settings.fullscreen = true;
    settings.maximize = true;

    
    /* Parse the command-line options. */
    while((opt = getopt(argc, argv, "b:fmW:H:R:BVhu:i:tC")) != -1) {
        switch(opt) {
            case 'C':
                display_is_mpi3511 = true;
                if (!env_w) settings.window_width = 480;
                if (!env_h) settings.window_height = 320;
                break;
            case 't':{
                touch_mode_enabled = true;
                break;
            }
            case 'i':
                input_arg = optarg; /* number or name: resolved after all options are read */
                break;
            case 'u':
                if (strcmp(optarg, "uart") == 0) {
                    selected_serial_port = "/dev/ttyS0";
                } else {
                    selected_serial_port = "/dev/ttyACM0";
                }
                break;
            case 'h':
                print_usage();
                exit(EXIT_SUCCESS);
                break;
            case 'V':
                print_lvgl_version();
                exit(EXIT_SUCCESS);
                break;
            case 'B':
                driver_backends_print_supported();
                exit(EXIT_SUCCESS);
                break;
            case 'b':
                if(driver_backends_is_supported(optarg) == 0) {
                    die("error no such backend: %s\n", optarg);
                }
                selected_backend = strdup(optarg);
                break;
            case 'f':
                settings.fullscreen = true;
                break;
            case 'm':
                settings.maximize = true;
                break;
            case 'W':
                settings.window_width = atoi(optarg);
                break;
            case 'H':
                settings.window_height = atoi(optarg);
                break;
            case 'R':
                switch(atoi(optarg)) {
                    case 0:
                        settings.rotation = LV_DISPLAY_ROTATION_0;
                        break;
                    case 90:
                        settings.rotation = LV_DISPLAY_ROTATION_90;
                        break;
                    case 180:
                        settings.rotation = LV_DISPLAY_ROTATION_180;
                        break;
                    case 270:
                        settings.rotation = LV_DISPLAY_ROTATION_270;
                        break;
                    default:
                        LV_LOG_WARN("Invalid rotation angle. Valid angles are {0, 90, 180, 270}");
                        break;
                }
                break;
            case ':':
                print_usage();
                die("Option -%c requires an argument.\n", optopt);
                break;
            case '?':
                print_usage();
                die("Unknown option -%c.\n", optopt);
        }
    }
    select_touch_device();
}

/**
 * @brief entry point
 * @description start a demo
 * @param argc the count of arguments in argv
 * @param argv The arguments
 */
int main(int argc, char ** argv)
{
    lv_init();
    lv_tick_set_cb(custom_tick_get);

    configure_simulator(argc, argv);

    if(driver_backends_init_backend(selected_backend) == -1) {
        // Fallback or explicit init for fbdev if no backend was selected via argument
        if(driver_backends_init_backend("fbdev") == -1) {
            die("Failed to initialize display backend");
        }
    }

    /* Enable for EVDEV support */
    #if LV_USE_EVDEV
        if(driver_backends_init_backend("EVDEV") == -1) {
            die("Failed to initialize evdev");
        }
    #endif

    yonukiosk_init(selected_serial_port, touch_mode_enabled);

    while(1) {
        uint32_t ms = lv_timer_handler();
        if(ms == LV_NO_TIMER_READY) {
            ms = LV_DEF_REFR_PERIOD;
        }
        usleep(ms * 1000);
    }

    return 0;
}
