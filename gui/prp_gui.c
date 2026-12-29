// PRP framebuffer GUI using LVGL (fbdev) and Linux input events (evdev).
// Intended to be stored on PRP_ROOTFS overlay and auto-started by initramfs.

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(PRP_BENCH) || defined(PRP_GUI_DIAG)
#include <sys/resource.h>
#endif

#define LV_CONF_INCLUDE_SIMPLE 1
#include "lvgl/lvgl.h"

#ifdef PRP_BENCH
LV_FONT_DECLARE(pk_serif_30);
LV_FONT_DECLARE(pk_mono_20);
#endif

#include "lvgl/drivers/indev/lv_evdev.h"

#include "prp_drm.h"
#include "prp_fbdev.h"
#include "blueprint.h"
#include "prp_flavor_ui.h"
#include "prp_term_ui.h"
#include "prp_logo.h"
#include "prp_ui.h"
#include "prp_wizard.h"
#include "prp_net_ui.h"
#include "prp_desktop_overlay.h"

extern char **environ;

static volatile sig_atomic_t g_stop = 0;
static uint32_t g_screen_w = 1080;
static uint32_t g_screen_h = 1920;
static int g_scale_pct = 100;
static char g_logo_path[256] = {0};
static lv_display_t *g_disp = NULL;
// Android touch drivers on these panels emit coordinates in panel pixels even
// when EVIOCGABS reports a 0..4095 range (daisy's Goodix does exactly this).
// Keep the true panel size so the v9 evdev driver calibrates panel -> logical.
static uint32_t g_panel_w = 0;
static uint32_t g_panel_h = 0;

// LVGL 9's evdev driver maps the input's ABS range onto the display resolution
// at read time. Some Android touch drivers advertise 0..4095 via EVIOCGABS but
// emit panel pixels, so touch_apply_calibration() pins the range to the panel.
// No manual DPI division is needed even though we render at a logical resolution.

static prp_wizard_cfg_t g_wiz;
static prp_flavor_cfg_t g_flavor;
static const char *enumerate_install_targets(void);
static void launch_wizard(void) {
    if(prp_desktop_overlay_wizard_blocked() || prp_desktop_overlay_active()) return;
    // Defer the prp-targets scan until the wizard is opened: doing it before
    // the first frame delayed the splash by seconds on device.
    g_wiz.disks = enumerate_install_targets();
    prp_wizard_show(&g_wiz);
}
static void launch_terminal(void) { prp_term_ui_show((int)g_screen_w, (int)g_screen_h); }
static void launch_flavors(void) { prp_flavor_show(&g_flavor); }
static void launch_network(void) {
    prp_net_ui_show((int)g_screen_w, (int)g_screen_h, g_scale_pct, NULL);
}



static int g_pwr_fd = -1;
static char g_pwr_input[128] = {0};
static char g_pwr_hint[256] = {0};
static int g_pwr_code = KEY_POWER;
static bool g_pwr_down = false;
static bool g_pwr_menu_shown = false;
static uint64_t g_pwr_down_ms = 0;
static bool g_touch_attached = false;
static uint64_t g_touch_retry_due_ms = 0;

static const char *const k_cmd_reboot =
    "/usr/bin/prp-phoenix-clear 2>/dev/null; echo rebooting...; /sbin/busybox sync; /sbin/busybox reboot -f || /sbin/busybox reboot || echo reboot_failed";
static const char *const k_cmd_poweroff =
    "echo powering off...; /sbin/busybox sync; /sbin/busybox poweroff -f || /sbin/busybox poweroff || echo poweroff_failed";
static const char *const k_cmd_mount_subparts = "/usr/bin/prp-mount-peacock-subparts";

typedef struct {
    int fd;
    pid_t pid;
    bool running;
} prp_job_t;

static prp_job_t g_job = {.fd = -1, .pid = -1, .running = false};

#ifdef PRP_BENCH
// Benchmark-only mode. Draw units are compile-time (LV_DRAW_SW_DRAW_UNIT_CNT);
// tiles are runtime via lv_display_set_tile_cnt().
static int g_bench_frames = 0;
static int g_bench_scene = 0;   // 0 = full-screen repaint, 1 = small moving object
static int g_bench_tiles = 0;
#endif

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    memset(&ts, 0, sizeof(ts));
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t now_us(void) {
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

// On daisy the CPU cluster clock mux can stay parked on the 19.2 MHz crystal
// after a deep idle exit while cpufreq still reports 2 GHz, making the whole
// UI ~60x slower for seconds. Forbid the deep idle state (exit latency 270 us)
// with a PM QoS DMA-latency constraint; WFI and normal idle remain available.
static int g_qos_fd = -1;
static void apply_idle_qos(void) {
    if(getenv("PRP_GUI_NO_IDLE_QOS")) return;
    int fd = open("/dev/cpu_dma_latency", O_WRONLY | O_CLOEXEC);
    if(fd < 0) {
        fprintf(stderr, "prp-gui: cpu_dma_latency unavailable: %s\n", strerror(errno));
        return;
    }
    int32_t lat = 0;
    if(write(fd, &lat, sizeof(lat)) != (ssize_t)sizeof(lat)) {
        fprintf(stderr, "prp-gui: cpu_dma_latency write failed: %s\n", strerror(errno));
        close(fd);
        return;
    }
    g_qos_fd = fd;   // hold until exit so the constraint stays active
    fprintf(stderr, "prp-gui: idle QoS cpu_dma_latency=0 (deep idle disabled)\n");
}

#ifdef PRP_GUI_DIAG
// Wall time and process CPU time differ when the GUI is descheduled or blocked
// in a syscall. The watchdog compares them to avoid blaming LVGL for neither.
static uint64_t now_cpu_us(void) {
    struct timespec ts;
    (void)clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void now_faults(uint64_t *minflt, uint64_t *majflt) {
    struct rusage ru;
    (void)getrusage(RUSAGE_SELF, &ru);
    if(minflt) *minflt = (uint64_t)ru.ru_minflt;
    if(majflt) *majflt = (uint64_t)ru.ru_majflt;
}
#endif

// Use real monotonic time instead of accumulating a fixed 5 ms per loop pass:
// a slow render otherwise drags LVGL's clock behind wall time, so animations
// and input timers fire late and then bunch up.
static uint32_t tick_get_ms(void) {
    return (uint32_t)now_ms();
}

static void start_cmd(const char *cmd) {
    if(!cmd) return;
    if(g_job.running) {
        prp_ui_log_appendf("\n[busy] previous command still running (pid=%d)\n", (int)g_job.pid);
        return;
    }

    prp_ui_log_appendf("\n$ %s\n", cmd);

    int pfd[2];
    if(pipe(pfd) != 0) {
        prp_ui_log_appendf("[err] pipe failed: %s\n", strerror(errno));
        return;
    }
    (void)fcntl(pfd[0], F_SETFL, O_NONBLOCK);

    /* posix_spawn is safe while the draw units are running: no fork child does
     * setenv/stdio, and PATH is fixed once in main(). */
    posix_spawn_file_actions_t fa;
    int rc = posix_spawn_file_actions_init(&fa);
    if(rc != 0) {
        prp_ui_log_appendf("[err] spawn init failed: %s\n", strerror(rc));
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    (void)posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
    (void)posix_spawn_file_actions_addclose(&fa, pfd[0]);
    (void)posix_spawn_file_actions_addclose(&fa, pfd[1]);

    char *const argv[] = { (char *)"sh", (char *)"-c", (char *)cmd, NULL };
    pid_t pid = -1;
    rc = posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if(rc != 0) {
        prp_ui_log_appendf("[err] spawn failed: %s\n", strerror(rc));
        close(pfd[0]);
        close(pfd[1]);
        return;
    }

    close(pfd[1]);
    g_job.fd = pfd[0];
    g_job.pid = pid;
    g_job.running = (pid > 0);
}

static bool read_file_trim(const char *path, char *buf, size_t bufsz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return false;
    ssize_t n = read(fd, buf, bufsz - 1);
    close(fd);
    if(n <= 0) return false;
    buf[n] = '\0';
    while(n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[n - 1] = '\0';
        n--;
    }
    return true;
}

static int strcasestr_like(const char *hay, const char *needle) {
    if(!hay || !needle || !*needle) return 0;
    size_t nl = strlen(needle);
    for(const char *p = hay; *p; p++) {
        if(strncasecmp(p, needle, nl) == 0) return 1;
    }
    return 0;
}

static int bit_is_set(const unsigned long *bits, int bit) {
    return (bits[bit / (int)(8 * sizeof(unsigned long))] >> (bit % (int)(8 * sizeof(unsigned long)))) & 1UL;
}

static int score_touch_name(const char *name) {
    int score = 0;
    if(!name || !*name) return score;

    if(strcasestr_like(name, "touch") || strcasestr_like(name, "goodix") || strcasestr_like(name, "synaptics") ||
       strcasestr_like(name, "atmel") || strcasestr_like(name, "mxt") || strcasestr_like(name, "fts") ||
       strcasestr_like(name, "ft5") || strcasestr_like(name, "ft6")) {
        score += 6;
    }
    if(strcasestr_like(name, "gpio-keys") || strcasestr_like(name, "key") || strcasestr_like(name, "power")) {
        score -= 8;
    }
    return score;
}

static bool pick_touch_event(char *out_path, size_t out_sz) {
    char best_path[64] = {0};
    int best_score = -9999;

    for(int i = 0; i < 32; i++) {
        char dev_path[64];
        struct stat st;
        snprintf(dev_path, sizeof(dev_path), "/dev/input/event%d", i);
        if(stat(dev_path, &st) != 0) continue;

        int fd = open(dev_path, O_RDONLY | O_NONBLOCK);
        if(fd < 0) continue;

        unsigned long ev_bits[(EV_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))];
        unsigned long abs_bits[(ABS_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))];
        unsigned long key_bits[(KEY_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))];
#ifdef INPUT_PROP_MAX
        unsigned long prop_bits[(INPUT_PROP_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))];
#endif
        memset(ev_bits, 0, sizeof(ev_bits));
        memset(abs_bits, 0, sizeof(abs_bits));
        memset(key_bits, 0, sizeof(key_bits));
#ifdef INPUT_PROP_MAX
        memset(prop_bits, 0, sizeof(prop_bits));
#endif

        if(ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 || !bit_is_set(ev_bits, EV_ABS)) {
            close(fd);
            continue;
        }
        if(ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0) {
            close(fd);
            continue;
        }

        bool has_abs_xy = bit_is_set(abs_bits, ABS_X) && bit_is_set(abs_bits, ABS_Y);
        bool has_mt_xy = bit_is_set(abs_bits, ABS_MT_POSITION_X) && bit_is_set(abs_bits, ABS_MT_POSITION_Y);
        if(!has_abs_xy && !has_mt_xy) {
            close(fd);
            continue;
        }

        bool has_btn_touch = false;
        if(bit_is_set(ev_bits, EV_KEY) && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0) {
            has_btn_touch = bit_is_set(key_bits, BTN_TOUCH);
        }

        bool direct = false;
#ifdef INPUT_PROP_DIRECT
        if(ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
            direct = bit_is_set(prop_bits, INPUT_PROP_DIRECT);
        }
#endif

        char name[256] = {0};
        if(ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0) {
            name[0] = '\0';
        }
        close(fd);

        int name_score = score_touch_name(name);
        if(!direct && !has_btn_touch && !has_mt_xy && name_score <= 0) {
            continue;
        }

        int score = 0;
        if(direct) score += 8;
        if(has_btn_touch) score += 4;
        if(has_mt_xy) score += 3;
        if(has_abs_xy) score += 2;
        score += name_score;

        fprintf(stderr,
                "prp-gui: touch cand %s name='%s' abs_xy=%d mt_xy=%d btn_touch=%d direct=%d score=%d\n",
                dev_path, name[0] ? name : "unknown", has_abs_xy ? 1 : 0, has_mt_xy ? 1 : 0, has_btn_touch ? 1 : 0,
                direct ? 1 : 0, score);

        if(score > best_score) {
            best_score = score;
            snprintf(best_path, sizeof(best_path), "%s", dev_path);
        }
    }

    if(best_path[0] && best_score > -9999) {
        snprintf(out_path, out_sz, "%s", best_path);
        fprintf(stderr, "prp-gui: touch selected %s (score=%d)\n", out_path, best_score);
        return true;
    }

    return false;
}

static void touch_apply_calibration(lv_indev_t *indev) {
    if(!indev || g_panel_w == 0 || g_panel_h == 0) return;
    lv_evdev_set_calibration(indev, 0, 0, (int)g_panel_w - 1, (int)g_panel_h - 1);
}

static void try_late_touch_attach(void) {
    if(g_touch_attached) return;
    uint64_t now = now_ms();
    if(now < g_touch_retry_due_ms) return;
    g_touch_retry_due_ms = now + 1000;

    char ev_path[128] = {0};
    if(!pick_touch_event(ev_path, sizeof(ev_path))) return;
    lv_indev_t *indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, ev_path);
    if(!indev) return;
    if(g_disp) lv_indev_set_display(indev, g_disp);
    touch_apply_calibration(indev);

    g_touch_attached = true;
    fprintf(stderr, "prp-gui: touch input attached late: %s\n", ev_path);
}

#include "prp_theme.h"


static int power_hint_score(const char *name, const char *hints) {
    if(!name || !*name || !hints || !*hints) return 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", hints);
    int score = 0;
    for(char *tok = strtok(buf, ",;| "); tok; tok = strtok(NULL, ",;| ")) {
        if(*tok && strcasestr_like(name, tok)) score += 8;
    }
    return score;
}

static bool pick_power_event(char *out_path, size_t out_sz, const char *exclude_path) {
    char best_path[64] = {0};
    int best_score = -9999;

    for(int i = 0; i < 32; i++) {
        char dev_path[64];
        struct stat st;
        snprintf(dev_path, sizeof(dev_path), "/dev/input/event%d", i);
        if(stat(dev_path, &st) != 0) continue;
        if(exclude_path && *exclude_path && strcmp(dev_path, exclude_path) == 0) continue;

        int fd = open(dev_path, O_RDONLY | O_NONBLOCK);
        if(fd < 0) continue;

        unsigned long ev_bits[(EV_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))];
        unsigned long key_bits[(KEY_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))];
        memset(ev_bits, 0, sizeof(ev_bits));
        memset(key_bits, 0, sizeof(key_bits));

        if(ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 || !bit_is_set(ev_bits, EV_KEY) ||
           ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
            close(fd);
            continue;
        }

        char name[256] = {0};
        if(ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0) {
            name[0] = '\0';
        }

        bool has_power = bit_is_set(key_bits, KEY_POWER);
        bool has_wakeup = bit_is_set(key_bits, KEY_WAKEUP);
        bool has_sleep = bit_is_set(key_bits, KEY_SLEEP);
        close(fd);

        int score = 0;
        int hint_score = power_hint_score(name, g_pwr_hint);
        if(has_power) score += 10;
        if(has_wakeup) score += 2;
        if(has_sleep) score += 1;
        if(strcasestr_like(name, "power") || strcasestr_like(name, "pwr") ||
           strcasestr_like(name, "gpio-keys")) {
            score += 4;
        }
        score += hint_score;

        fprintf(stderr, "prp-gui: power cand %s name='%s' hint=%d score=%d\n", dev_path, name[0] ? name : "unknown",
                hint_score, score);
        if(score > best_score) {
            best_score = score;
            snprintf(best_path, sizeof(best_path), "%s", dev_path);
        }
    }
    if(best_path[0] && best_score > 0) {
        snprintf(out_path, out_sz, "%s", best_path);
        fprintf(stderr, "prp-gui: power selected %s (score=%d)\n", out_path, best_score);
        return true;
    }
    return false;
}

static void power_key_poll(void) {
    if(g_pwr_fd < 0) return;

    struct input_event ev;
    for(;;) {
        ssize_t n = read(g_pwr_fd, &ev, sizeof(ev));
        if(n == (ssize_t)sizeof(ev)) {
            if(ev.type == EV_KEY && ev.code == g_pwr_code) {
                if(ev.value == 1) {
                    g_pwr_down = true;
                    g_pwr_menu_shown = false;
                    g_pwr_down_ms = now_ms();
                } else if(ev.value == 0) {
                    g_pwr_down = false;
                    g_pwr_menu_shown = false;
                }
            } else if(ev.type == EV_KEY && ev.value == 1) {
                fprintf(stderr, "prp-gui: power input key press code=%u (expect=%d)\n", ev.code, g_pwr_code);
            }
            continue;
        }
        if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if(n < 0 && errno == EINTR) continue;
        break;
    }

    if(g_pwr_down && !g_pwr_menu_shown && !prp_desktop_overlay_active()) {
        if(now_ms() - g_pwr_down_ms >= 800) {
            prp_ui_power_menu_show();
            g_pwr_menu_shown = true;
        }
    }
}

typedef struct {
    char fbdev[128];
    char input[128];
    char power_input[128];
    char power_hint[256];
    int power_code;
    char config_path[256];
    char logo[256];
    int scale_pct;
} prp_gui_cfg_t;

static void cfg_init(prp_gui_cfg_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->fbdev, sizeof(cfg->fbdev), "%s", "/dev/fb0");
    cfg->scale_pct = 100;
    cfg->power_code = KEY_POWER;
}

static void strtrim_inplace(char *s) {
    if(!s) return;
    size_t n = strlen(s);
    while(n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[n - 1] = '\0';
        n--;
    }
    char *p = s;
    while(*p == ' ' || *p == '\t') p++;
    if(p != s) memmove(s, p, strlen(p) + 1);
}

static void cfg_apply_kv(prp_gui_cfg_t *cfg, const char *k, const char *v) {
    if(!cfg || !k || !v) return;
    if(strcasecmp(k, "FBDEV") == 0) {
        snprintf(cfg->fbdev, sizeof(cfg->fbdev), "%s", v);
        return;
    }
    if(strcasecmp(k, "INPUT") == 0 || strcasecmp(k, "EVDEV") == 0) {
        snprintf(cfg->input, sizeof(cfg->input), "%s", v);
        return;
    }
    if(strcasecmp(k, "POWER_INPUT") == 0 || strcasecmp(k, "POWERKEY") == 0) {
        snprintf(cfg->power_input, sizeof(cfg->power_input), "%s", v);
        return;
    }
    if(strcasecmp(k, "POWER_HINT") == 0 || strcasecmp(k, "POWER_NAME_HINT") == 0 ||
       strcasecmp(k, "POWER_HINTS") == 0) {
        snprintf(cfg->power_hint, sizeof(cfg->power_hint), "%s", v);
        return;
    }
    if(strcasecmp(k, "POWER_CODE") == 0 || strcasecmp(k, "POWER_KEY_CODE") == 0) {
        cfg->power_code = atoi(v);
        return;
    }
    if(strcasecmp(k, "SCALE") == 0 || strcasecmp(k, "SCALE_PCT") == 0) {
        cfg->scale_pct = atoi(v);
        return;
    }
    if(strcasecmp(k, "LOGO") == 0 || strcasecmp(k, "LOGO_PATH") == 0) {
        snprintf(cfg->logo, sizeof(cfg->logo), "%s", v);
        return;
    }
}

static void cfg_load_file(prp_gui_cfg_t *cfg, const char *path) {
    if(!cfg || !path || !*path) return;
    FILE *f = fopen(path, "r");
    if(!f) return;
    char line[512];
    while(fgets(line, sizeof(line), f)) {
        strtrim_inplace(line);
        if(line[0] == '\0' || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if(!eq) continue;
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        strtrim_inplace(k);
        strtrim_inplace(v);
        if(k[0] == '\0' || v[0] == '\0') continue;
        cfg_apply_kv(cfg, k, v);
    }
    fclose(f);
}

static void cfg_apply_env(prp_gui_cfg_t *cfg) {
    const char *v = getenv("PRP_GUI_FBDEV");
    if(v && *v) snprintf(cfg->fbdev, sizeof(cfg->fbdev), "%s", v);
    v = getenv("PRP_GUI_INPUT");
    if(v && *v) snprintf(cfg->input, sizeof(cfg->input), "%s", v);
    v = getenv("PRP_GUI_POWER_INPUT");
    if(v && *v) snprintf(cfg->power_input, sizeof(cfg->power_input), "%s", v);
    v = getenv("PRP_GUI_POWER_HINT");
    if(v && *v) snprintf(cfg->power_hint, sizeof(cfg->power_hint), "%s", v);
    v = getenv("PRP_GUI_POWER_CODE");
    if(v && *v) cfg->power_code = atoi(v);
    v = getenv("PRP_GUI_SCALE");
    if(v && *v) cfg->scale_pct = atoi(v);
    v = getenv("PRP_GUI_LOGO");
    if(v && *v) snprintf(cfg->logo, sizeof(cfg->logo), "%s", v);
}

static void usage(const char *argv0) {
    fprintf(stderr, "usage: %s [--config PATH] [--fbdev PATH] [--input PATH] [--scale PCT]\n"
                    "       %s --display-info /dev/dri/card0\n", argv0, argv0);
#ifdef PRP_BENCH
    fprintf(stderr, "  bench: [--bench] [--bench-frames N] [--bench-scene large|small] [--tiles N]\n");
#endif
}

/* Build the "INSTALL TO" dropdown options ("a\nb\nc") by running prp-targets,
 * which lists installable partitions (by-name preferred, sdcard included). The
 * returned static buffer's first token per line is what prp-install resolves. */
static const char *enumerate_install_targets(void) {
    static char buf[2048];
    size_t off = 0;
    buf[0] = '\0';
    FILE *fp = popen("prp-targets 2>/dev/null", "r");
    if(fp) {
        char line[256];
        while(fgets(line, sizeof(line), fp)) {
            size_t n = strlen(line);
            while(n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = '\0';
            if(n == 0) continue;
            if(off && off + 1 < sizeof(buf)) buf[off++] = '\n';
            for(size_t i = 0; i < n && off + 1 < sizeof(buf); i++) buf[off++] = line[i];
            buf[off] = '\0';
        }
        pclose(fp);
    }
    if(buf[0] == '\0')
        snprintf(buf, sizeof(buf), "%s", "(no install targets found)");
    return buf;
}

#ifdef PRP_BENCH
static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a, vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static uint64_t pct_u64(const uint64_t *v, int n, int p) {
    if(n <= 0) return 0;
    int idx = (p * (n - 1)) / 100;
    return v[idx];
}

static double avg_u64(const uint64_t *v, int n) {
    if(n <= 0) return 0.0;
    uint64_t sum = 0;
    for(int i = 0; i < n; i++) sum += v[i];
    return (double)sum / (double)n;
}

static long proc_vm_kb(const char *key) {
    FILE *f = fopen("/proc/self/status", "r");
    if(!f) return -1;
    char line[256];
    long val = -1;
    size_t klen = strlen(key);
    while(fgets(line, sizeof(line), f)) {
        if(strncmp(line, key, klen) == 0) {
            char *p = line + klen;
            while(*p == ' ' || *p == '\t') p++;
            val = atol(p);
            break;
        }
    }
    fclose(f);
    return val;
}

static void bench_report(const char *scene, int frames, uint64_t first_frame_ms,
                         uint64_t wall_us, uint64_t flush_calls, uint64_t pixels,
                         const uint64_t *total, const uint64_t *render,
                         const uint64_t *flush, uint32_t tiles) {
    qsort((void *)total, (size_t)frames, sizeof(uint64_t), cmp_u64);
    qsort((void *)render, (size_t)frames, sizeof(uint64_t), cmp_u64);
    qsort((void *)flush, (size_t)frames, sizeof(uint64_t), cmp_u64);

    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    (void)getrusage(RUSAGE_SELF, &ru);
    double cpu_ms = (double)ru.ru_utime.tv_sec * 1000.0 + (double)ru.ru_utime.tv_usec / 1000.0 +
                    (double)ru.ru_stime.tv_sec * 1000.0 + (double)ru.ru_stime.tv_usec / 1000.0;

    char report[4096];
    int off = snprintf(report, sizeof(report),
        "BENCH scene=%s frames=%d units=%d tiles=%u os=%d\n"
        "BENCH first_frame_ms=%llu wall_ms=%.1f fps=%.2f\n"
        "BENCH total_ms avg=%.2f p50=%.2f p95=%.2f max=%.2f\n"
        "BENCH render_ms avg=%.2f p50=%.2f p95=%.2f max=%.2f\n"
        "BENCH flush_ms avg=%.2f p50=%.2f p95=%.2f max=%.2f\n"
        "BENCH flushes/frame=%.2f pixels/frame=%.0f cpu_ms=%.1f rss_kb=%ld hwm_kb=%ld\n",
        scene, frames, LV_DRAW_SW_DRAW_UNIT_CNT, (unsigned)tiles, (int)LV_USE_OS,
        (unsigned long long)first_frame_ms,
        (double)wall_us / 1000.0, (double)frames * 1000000.0 / (double)(wall_us ? wall_us : 1),
        avg_u64(total, frames) / 1000.0, (double)pct_u64(total, frames, 50) / 1000.0,
        (double)pct_u64(total, frames, 95) / 1000.0, (double)pct_u64(total, frames, 100) / 1000.0,
        avg_u64(render, frames) / 1000.0, (double)pct_u64(render, frames, 50) / 1000.0,
        (double)pct_u64(render, frames, 95) / 1000.0, (double)pct_u64(render, frames, 100) / 1000.0,
        avg_u64(flush, frames) / 1000.0, (double)pct_u64(flush, frames, 50) / 1000.0,
        (double)pct_u64(flush, frames, 95) / 1000.0, (double)pct_u64(flush, frames, 100) / 1000.0,
        (double)flush_calls / (double)frames, (double)pixels / (double)frames,
        cpu_ms, proc_vm_kb("VmRSS:"), proc_vm_kb("VmHWM:"));
    if(off < 0) off = 0;
    if(off >= (int)sizeof(report)) off = (int)sizeof(report) - 1;

    fputs(report, stderr);
    fflush(stderr);

    FILE *f = fopen("/tmp/prp-bench.log", "a");
    if(f) {
        fputs(report, f);
        fputc('\n', f);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
}

static int prp_bench_run(lv_display_t *disp, uint64_t first_frame_ms) {
    const int warmup = 20;
    int n = g_bench_frames;
    if(n <= 0) n = 600;

    lv_obj_t *overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(overlay, (int32_t)g_screen_w, (int32_t)g_screen_h);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_radius(overlay, 0, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x0B1220), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(overlay);
    lv_label_set_text(title, "PRP RECOVERY");
    lv_obj_set_style_text_font(title, &pk_serif_30, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xF2EAD3), 0);
    lv_obj_set_pos(title, 24, 20);

    lv_obj_t *sub = lv_label_create(overlay);
    lv_label_set_text(sub, "render benchmark");
    lv_obj_set_style_text_font(sub, &pk_mono_20, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x7FE3D4), 0);
    lv_obj_set_pos(sub, 24, 78);

    static const uint32_t colors[6] = {
        0x123040, 0x1D3A2A, 0x3A2418, 0x2A1D3A, 0x102A3A, 0x33201C
    };
    for(int i = 0; i < 6; i++) {
        lv_obj_t *card = lv_obj_create(overlay);
        lv_obj_set_size(card, 156, 110);
        lv_obj_set_pos(card, 24 + (i % 3) * 168, 150 + (i / 3) * 132);
        lv_obj_set_style_radius(card, 10, 0);
        lv_obj_set_style_border_width(card, 2, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(0x2A4A55), 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(colors[i]), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *lbl = lv_label_create(card);
        lv_label_set_text(lbl, "render");
        lv_obj_set_style_text_font(lbl, &pk_mono_20, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xF2EAD3), 0);
        lv_obj_center(lbl);
    }

    lv_obj_t *marker = lv_obj_create(overlay);
    lv_obj_set_size(marker, 56, 56);
    lv_obj_set_pos(marker, 40, 620);
    lv_obj_set_style_radius(marker, 28, 0);
    lv_obj_set_style_border_width(marker, 0, 0);
    lv_obj_set_style_bg_color(marker, lv_color_hex(0xFF5A36), 0);
    lv_obj_set_style_bg_opa(marker, LV_OPA_COVER, 0);
    lv_obj_remove_flag(marker, LV_OBJ_FLAG_SCROLLABLE);

    uint64_t *total = (uint64_t *)calloc((size_t)n, sizeof(uint64_t));
    uint64_t *render = (uint64_t *)calloc((size_t)n, sizeof(uint64_t));
    uint64_t *flush = (uint64_t *)calloc((size_t)n, sizeof(uint64_t));
    if(!total || !render || !flush) {
        fprintf(stderr, "prp-gui: bench out of memory\n");
        free(total); free(render); free(flush);
        return 1;
    }

    uint64_t flush_calls = 0, pixels = 0;
    uint64_t wall_start = now_us();
    for(int i = 0; i < warmup + n; i++) {
        if(g_bench_scene == 1) {
            int span = (int)g_screen_w - 56 - 40;
            int x = 40 + (i * 7) % (span > 0 ? span : 1);
            lv_obj_set_pos(marker, x, 620);
            lv_obj_invalidate(marker);
        } else {
            lv_obj_set_style_bg_color(overlay,
                                      lv_color_hex((i & 1) ? 0x0B1220 : 0x16283A), 0);
            lv_obj_invalidate(overlay);
        }

        uint64_t t0 = now_us();
        prp_fbdev_stats_reset();
        lv_refr_now(disp);
        uint64_t t1 = now_us();

        prp_fbdev_stats_t st;
        prp_fbdev_stats_get(&st);
        if(i >= warmup) {
            int k = i - warmup;
            total[k] = t1 - t0;
            flush[k] = st.us_total;
            render[k] = (t1 - t0) > st.us_total ? (t1 - t0 - st.us_total) : 0;
            flush_calls += st.calls;
            pixels += st.pixels;
        }
    }
    uint64_t wall_us = now_us() - wall_start;

    bench_report(g_bench_scene == 1 ? "small" : "large", n, first_frame_ms,
                 wall_us, flush_calls, pixels, total, render, flush,
                 lv_display_get_tile_cnt(disp));

    free(total);
    free(render);
    free(flush);
    return 0;
}
#endif

int main(int argc, char **argv) {
    /* posix_spawn children inherit PATH; set it once before any render threads
     * start. The fork child must not call setenv itself. */
    setenv("PATH", "/sbin:/bin:/usr/sbin:/usr/bin", 1);
    if(argc == 5 && strcmp(argv[1], "--fetch-flavors") == 0)
        return bp_fetch_flavors_file(argv[2], argv[3], argv[4]) == 0 ? 0 : 1;
    apply_idle_qos();
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    prp_gui_cfg_t cfg;
    cfg_init(&cfg);
    cfg_apply_env(&cfg);

    // Default search path prefers the active runtime, then falls back to compatibility paths.
    snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", "/etc/prp-gui.conf");
    cfg_load_file(&cfg, cfg.config_path);
    cfg_load_file(&cfg, "/etc/prp/prp-gui.conf");
    cfg_load_file(&cfg, "/etc/prp-gui.conf");
    cfg_load_file(&cfg, "/mnt/prp_rootfs/etc/prp-gui.conf");

    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if(strcmp(argv[i], "--display-info") == 0 && i + 1 < argc) {
            return prp_drm_print_info(argv[++i]) ? 0 : 1;
        } else if(strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", argv[++i]);
            cfg_load_file(&cfg, cfg.config_path);
        } else if(strcmp(argv[i], "--fbdev") == 0 && i + 1 < argc) {
            snprintf(cfg.fbdev, sizeof(cfg.fbdev), "%s", argv[++i]);
        } else if(strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            snprintf(cfg.input, sizeof(cfg.input), "%s", argv[++i]);
        } else if(strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            cfg.scale_pct = atoi(argv[++i]);
#ifdef PRP_BENCH
        } else if(strcmp(argv[i], "--bench") == 0) {
            if(g_bench_frames <= 0) g_bench_frames = 600;
        } else if(strcmp(argv[i], "--bench-frames") == 0 && i + 1 < argc) {
            g_bench_frames = atoi(argv[++i]);
        } else if(strcmp(argv[i], "--bench-scene") == 0 && i + 1 < argc) {
            g_bench_scene = strcmp(argv[++i], "small") == 0 ? 1 : 0;
        } else if(strcmp(argv[i], "--tiles") == 0 && i + 1 < argc) {
            g_bench_tiles = atoi(argv[++i]);
#endif
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    g_scale_pct = cfg.scale_pct;
    if(cfg.logo[0]) snprintf(g_logo_path, sizeof(g_logo_path), "%s", cfg.logo);
    if(cfg.power_input[0]) snprintf(g_pwr_input, sizeof(g_pwr_input), "%s", cfg.power_input);
    if(cfg.power_hint[0]) snprintf(g_pwr_hint, sizeof(g_pwr_hint), "%s", cfg.power_hint);
    g_pwr_code = cfg.power_code;

    lv_init();
    lv_tick_set_cb(tick_get_ms);
    prp_fbdev_t fb;
    if(!prp_fbdev_init(&fb, cfg.fbdev)) {
        fprintf(stderr, "prp-gui: fbdev init failed (%s)\n", cfg.fbdev);
        return 1;
    }
    // Ensure a deterministic starting point: some boot stages leave fb0 filled with red.
    prp_fbdev_clear(&fb, 0x0000);
    g_screen_w = fb.width;
    g_screen_h = fb.height;
    g_panel_w = fb.width;
    g_panel_h = fb.height;

    // DPI scaling: render the UI at a LOGICAL resolution (native / factor) and
    // upscale factor× in the fbdev flush. Two wins at once — fewer pixels are
    // software-rendered (smoother swipes) and the whole UI is uniformly larger
    // (readable on a high-DPI panel like daisy's 1080x2280). The factor comes
    // from scale_pct (200 -> 2x). On the logical canvas the UI then lays out
    // neutrally (scale_pct reset to 100); the flush does the upscale, and the
    // v9 evdev driver maps the panel's raw range onto the logical display.
    int dpi_factor = g_scale_pct / 100;
    if(dpi_factor < 1) dpi_factor = 1;
    if(dpi_factor > 1) {
        g_screen_w = (int)fb.width / dpi_factor;
        g_screen_h = (int)fb.height / dpi_factor;
        prp_fbdev_set_scale(dpi_factor);
        g_scale_pct = 100;
        fprintf(stderr, "prp-gui: DPI scale %dx -> logical %dx%d (panel %ux%u)\n",
                dpi_factor, g_screen_w, g_screen_h, fb.width, fb.height);
    }

    // Modest draw buffer: fixed number of lines to keep memory bounded.
    // v9 lv_color_t is 24-bit, but the render format is RGB565: size the
    // buffer with lv_color16_t and pass the size in BYTES.
    const uint32_t buf_lines = 64;
    size_t buf_px = (size_t)g_screen_w * (size_t)buf_lines;
    lv_color16_t *buf1 = (lv_color16_t *)malloc(buf_px * sizeof(lv_color16_t));
    lv_color16_t *buf2 = (lv_color16_t *)malloc(buf_px * sizeof(lv_color16_t));
    if(!buf1 || !buf2) {
        fprintf(stderr, "prp-gui: out of memory\n");
        return 1;
    }

    lv_display_t *disp = lv_display_create((int32_t)g_screen_w, (int32_t)g_screen_h);
    if(!disp) {
        fprintf(stderr, "prp-gui: display create failed\n");
        return 1;
    }
#ifdef PRP_BENCH
    if(g_bench_tiles > 0) {
        lv_display_set_tile_cnt(disp, (uint32_t)g_bench_tiles);
        fprintf(stderr, "prp-gui: bench tiles=%u\n", (unsigned)lv_display_get_tile_cnt(disp));
    }
#endif
    lv_display_set_flush_cb(disp, prp_fbdev_flush);
    lv_display_set_buffers(disp, buf1, buf2,
                           (uint32_t)(buf_px * sizeof(lv_color16_t)),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    // Be explicit about an opaque black display background to avoid inheriting whatever
    // a previous boot stage left in fb0. v9 removed the display-level bg API; set it
    // on the display's active screen instead.
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    lv_obj_set_style_bg_color(scr, lv_color_hex(PK_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    g_disp = disp;

    // Input (touch): v9's evdev driver owns the fd and calibrates raw ABS
    // coordinates to this display's (logical) resolution.
    char ev_path[128] = {0};
    bool ev_ok = false;
    if(cfg.input[0]) {
        snprintf(ev_path, sizeof(ev_path), "%s", cfg.input);
        lv_indev_t *indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, ev_path);
        if(indev) {
            lv_indev_set_display(indev, disp);
            touch_apply_calibration(indev);
            ev_ok = true;
        } else {
            fprintf(stderr, "prp-gui: configured touch input failed: %s\n", ev_path);
            ev_path[0] = '\0';
        }
    }
    if(!ev_ok) {
        // Input nodes can appear slightly after fbdev/UI startup on some boots.
        for(int i = 0; i < 30 && !ev_ok; i++) {
            if(pick_touch_event(ev_path, sizeof(ev_path))) {
                lv_indev_t *indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, ev_path);
                if(indev) {
                    lv_indev_set_display(indev, disp);
                    touch_apply_calibration(indev);
                    ev_ok = true;
                }
            }
            if(!ev_ok) usleep(200000);
        }
    }
    if(ev_ok) {
        fprintf(stderr, "prp-gui: touch input active: %s\n", ev_path);
    } else {
        fprintf(stderr, "prp-gui: touch input unavailable\n");
    }
    g_touch_attached = ev_ok;
    g_touch_retry_due_ms = now_ms() + 1000;

    // Optional power key input device for Android-style long-press power menu.
    char pwr_path[128] = {0};
    if(g_pwr_input[0]) {
        snprintf(pwr_path, sizeof(pwr_path), "%s", g_pwr_input);
    } else if(pick_power_event(pwr_path, sizeof(pwr_path), ev_path[0] ? ev_path : NULL)) {
        // auto-detected
    }
    if(pwr_path[0]) {
        g_pwr_fd = open(pwr_path, O_RDONLY | O_NONBLOCK);
        if(g_pwr_fd >= 0) {
            fprintf(stderr, "prp-gui: power input active: %s code=%d\n", pwr_path, g_pwr_code);
        }
    }

    const char *logo_paths[12];
    size_t li = 0;
    if(g_logo_path[0]) logo_paths[li++] = g_logo_path;
    logo_paths[li++] = "/etc/prp/header_logo.png";
    logo_paths[li++] = "/etc/prp/logo_header.png";
    logo_paths[li++] = "/etc/header_logo.png";
    logo_paths[li++] = "/mnt/prp_rootfs/etc/prp/header_logo.png";
    logo_paths[li++] = "/mnt/prp_rootfs/etc/prp/logo_header.png";
    logo_paths[li++] = "/mnt/prp_rootfs/etc/header_logo.png";
    logo_paths[li++] = "header_logo.png";
    logo_paths[li++] = "logo_header.png";
    logo_paths[li] = NULL;

    const prp_ui_item_t buttons[] = {
        {.label = "Terminal", .desc = "Open a command shell on the device",
         .icon = LV_SYMBOL_KEYBOARD, .open = launch_terminal},
        {"Remote access", "Connect from a computer over SSH (port 22)", LV_SYMBOL_WIFI,
         "PRP_SSH_ALLOW_BLANK_PASSWORD=1 PRP_SSH_PORT=22 /usr/bin/prp-svc-ssh >/tmp/prp-ssh.log 2>&1; /sbin/busybox sleep 1; if /sbin/busybox pidof dropbear >/dev/null 2>&1; then echo ssh_up port=22; else echo ssh_down; /sbin/busybox head -n 20 /tmp/prp-ssh.log; fi"},
        {"Mount system", "Mount the Peacock partitions", LV_SYMBOL_DRIVE, k_cmd_mount_subparts},
    };
    const prp_ui_item_t power_items[] = {
        {"Reboot", NULL, NULL, k_cmd_reboot},
        {"Power off", NULL, NULL, k_cmd_poweroff},
        {"Cancel", NULL, NULL, NULL},
    };

    prp_ui_cfg_t ui_cfg = {0};
    ui_cfg.screen_w = (int)g_screen_w;
    ui_cfg.screen_h = (int)g_screen_h;
    ui_cfg.scale_pct = g_scale_pct;
    ui_cfg.logo_paths = logo_paths;
    ui_cfg.buttons = buttons;
    ui_cfg.n_buttons = (int)(sizeof(buttons) / sizeof(buttons[0]));
    ui_cfg.power_items = power_items;
    ui_cfg.n_power = (int)(sizeof(power_items) / sizeof(power_items[0]));
    ui_cfg.run_cmd = start_cmd;

    static char reason_buf[512];
    if(read_file_trim("/etc/prp/reason", reason_buf, sizeof(reason_buf)) ||
       read_file_trim("/tmp/prp-reason", reason_buf, sizeof(reason_buf))) {
        ui_cfg.reason = reason_buf;   // set by the OS handoff when it diverts to recovery
    }
    ui_cfg.help_url = "https://wiki.peacockos.org/recovery";

    g_wiz.screen_w = (int)g_screen_w;
    g_wiz.screen_h = (int)g_screen_h;
    g_wiz.scale_pct = g_scale_pct;
    g_wiz.device_name = "this device";
    g_wiz.device_codename = "";
    g_wiz.run_cmd = start_cmd;
    g_wiz.reboot_cmd = k_cmd_reboot;
    g_wiz.flavors = "Arch\nDebian\nAlpine";
    g_wiz.disks = "";   /* enumerated when the wizard opens, not before first paint */
    g_wiz.wifi_ssids = "(Wi-Fi scan coming soon)";   /* prp-net wires real scanning */
    /* The wizard fetches the flavor list from genmirror's blueprint index (verified). */
    g_wiz.blueprint_pubkey = "/etc/feather/genmirror.pub";
    {
        /* genmirror blueprints base URL, written by assemble at /etc/peacock/blueprints-base
         * (never hardcoded here). Absent (e.g. odd builds) → wizard uses the bundle. */
        static char bp_base[256];
        FILE *bf = fopen("/etc/peacock/blueprints-base", "r");
        if(bf) {
            if(fgets(bp_base, sizeof bp_base, bf)) {
                bp_base[strcspn(bp_base, "\r\n")] = '\0';
                if(bp_base[0]) g_wiz.blueprint_base_url = bp_base;
            }
            fclose(bf);
        }
    }
    g_flavor.screen_w = (int)g_screen_w;
    g_flavor.screen_h = (int)g_screen_h;
    g_flavor.scale_pct = g_scale_pct;
    g_flavor.blueprint_base_url = g_wiz.blueprint_base_url;
    g_flavor.blueprint_pubkey = g_wiz.blueprint_pubkey;
    g_flavor.run_cmd = start_cmd;
    g_flavor.demo = 0;
    ui_cfg.on_install = launch_wizard;
    ui_cfg.on_network = launch_network;
    ui_cfg.on_flavors = launch_flavors;
    uint64_t boot_start_us = now_us();
    prp_ui_build(&ui_cfg);
    {
        prp_desktop_overlay_cfg_t dcfg;
        memset(&dcfg, 0, sizeof(dcfg));
        dcfg.screen_w = (int)g_screen_w;
        dcfg.screen_h = (int)g_screen_h;
        dcfg.scale_pct = g_scale_pct;
        dcfg.device_name = g_wiz.device_name;
        dcfg.logo_paths = logo_paths;
        prp_desktop_overlay_init(&dcfg);
    }
    // Force an initial full-screen redraw even if LVGL decides the invalid area is smaller.
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(disp);
    uint64_t first_frame_ms = (now_us() - boot_start_us) / 1000;

#ifdef PRP_BENCH
    if(g_bench_frames > 0) {
        int rc = prp_bench_run(disp, first_frame_ms);
        prp_fbdev_deinit(&fb);
        return rc;
    }
#endif

    // Optional main-loop watchdog: PRP_GUI_STATS=1 logs multi-second freezes and
    // slow render passes with enough context to tell them apart.
    const bool stats = getenv("PRP_GUI_STATS") != NULL;
#ifdef PRP_GUI_DIAG
    const char *stress_env = getenv("PRP_GUI_STRESS_MS");
    uint64_t stress_ms = stress_env ? (uint64_t)strtoul(stress_env, NULL, 10) : 0;
    uint64_t stress_last = now_us();
    const char *swipe_env = getenv("PRP_GUI_STRESS_SWIPE_MS");
    uint64_t swipe_ms = swipe_env ? (uint64_t)strtoul(swipe_env, NULL, 10) : 0;
    uint64_t swipe_last = now_us();
    // A real reproduction idles for a minute, then the first input causes a
    // full repaint. Continuous stress never lets the machine settle, so allow
    // a long quiet gap before each full-screen invalidate.
    const char *idle_env = getenv("PRP_GUI_STRESS_IDLE_MS");
    uint64_t idle_ms = idle_env ? (uint64_t)strtoull(idle_env, NULL, 10) : 0;
    uint64_t idle_next_us = now_us() + idle_ms * 1000u;
    if(idle_ms) {
        fprintf(stderr, "prp-gui: stress idle-invalidate every %llu ms\n",
                (unsigned long long)idle_ms);
    }
    // After each idle period, optionally run a burst of tileview swipes, the
    // same full-content animation load a user produces.
    const char *burst_env = getenv("PRP_GUI_STRESS_IDLE_SWIPE_MS");
    uint64_t burst_ms = burst_env ? (uint64_t)strtoull(burst_env, NULL, 10) : 0;
    const char *burst_iv_env = getenv("PRP_GUI_STRESS_IDLE_SWIPE_IV_MS");
    uint64_t burst_iv_ms = burst_iv_env ? (uint64_t)strtoull(burst_iv_env, NULL, 10) : 600;
    if(burst_ms && burst_iv_ms == 0) burst_iv_ms = 600;
    uint64_t burst_until_us = 0, burst_next_us = 0;
    if(burst_ms) {
        fprintf(stderr, "prp-gui: stress idle-swipe burst %llu ms every %llu ms\n",
                (unsigned long long)burst_ms, (unsigned long long)burst_iv_ms);
    }
#endif
    uint64_t stat_prev_start = now_us();
    uint64_t stat_window = stat_prev_start;
    uint64_t stat_handler_max = 0;
    uint64_t stat_slow = 0;
    uint64_t stat_stalls = 0;
#ifdef PRP_GUI_DIAG
    uint64_t stat_handler_cpu_max = 0;
    uint64_t stat_handler_cpu_sum = 0;
    uint64_t stat_flush_max = 0;
    uint64_t stat_flush_sum = 0;
    uint64_t stat_flush_calls = 0;
    uint64_t stat_flush_px = 0;
    uint64_t stat_minflt = 0;
    uint64_t stat_majflt = 0;
#endif

    while(!g_stop) {
#ifdef PRP_GUI_DIAG
        prp_fbdev_diag_idle_probe();
        if(idle_ms) {
            uint64_t st = now_us();
            if(st >= idle_next_us) {
                fprintf(stderr, "prp-gui: stress idle-invalidate t=%llu idle=%llu ms\n",
                        (unsigned long long)(st / 1000), (unsigned long long)idle_ms);
                lv_obj_invalidate(lv_screen_active());
                idle_next_us = st + idle_ms * 1000u;
                if(burst_ms) {
                    burst_until_us = st + burst_ms * 1000u;
                    burst_next_us = st;
                }
            }
        }
        if(burst_ms) {
            uint64_t st = now_us();
            if(st < burst_until_us && st >= burst_next_us) {
                fprintf(stderr, "prp-gui: stress idle-swipe t=%llu\n",
                        (unsigned long long)(st / 1000));
                prp_ui_stress_swipe();
                burst_next_us = st + burst_iv_ms * 1000u;
            }
        }
        if(stress_ms) {
            uint64_t st = now_us();
            if(st - stress_last >= stress_ms * 1000u) {
                stress_last = st;
                fprintf(stderr, "prp-gui: stress invalidate t=%llu\n",
                        (unsigned long long)(st / 1000));
                lv_obj_invalidate(lv_screen_active());
            }
        }
        if(swipe_ms) {
            uint64_t st = now_us();
            if(st - swipe_last >= swipe_ms * 1000u) {
                swipe_last = st;
                fprintf(stderr, "prp-gui: stress swipe t=%llu\n",
                        (unsigned long long)(st / 1000));
                prp_ui_stress_swipe();
            }
        }
#endif
        uint64_t iter_start = stats ? now_us() : 0;
        try_late_touch_attach();
        power_key_poll();
        if(g_job.running && g_job.fd >= 0) {
            char buf[512];
            for(;;) {
                ssize_t n = read(g_job.fd, buf, sizeof(buf));
                if(n > 0) {
                    prp_ui_log_append(buf, (size_t)n);
                    continue;
                }
                if(n == 0) {
                    int st = 0;
                    pid_t wr = waitpid(g_job.pid, &st, WNOHANG);
                    close(g_job.fd);
                    g_job.fd = -1;
                    g_job.running = false;
                    if(wr > 0) {
                        if(WIFEXITED(st)) prp_ui_log_appendf("[exit] code=%d\n", WEXITSTATUS(st));
                        else if(WIFSIGNALED(st)) prp_ui_log_appendf("[exit] signal=%d\n", WTERMSIG(st));
                        else prp_ui_log_appendf("[exit] done\n");
                    } else {
                        prp_ui_log_appendf("[exit] done\n");
                    }
                    break;
                }
                if(errno == EINTR) continue;
                if(errno == EAGAIN || errno == EWOULDBLOCK) break;
                prp_ui_log_appendf("[err] read: %s\n", strerror(errno));
                break;
            }
        }
        prp_ui_log_tick();
        uint64_t h0 = stats ? now_us() : 0;
#ifdef PRP_GUI_DIAG
        uint64_t c0 = stats ? now_cpu_us() : 0;
        uint64_t mf0 = 0, jf0 = 0;
        if(stats) now_faults(&mf0, &jf0);
        if(stats) prp_fbdev_diag_reset();
#endif
        lv_timer_handler();
        uint64_t h1 = stats ? now_us() : 0;
#ifdef PRP_GUI_DIAG
        uint64_t c1 = stats ? now_cpu_us() : 0;
        uint64_t mf1 = 0, jf1 = 0;
        if(stats) now_faults(&mf1, &jf1);
#endif
        if(stats) {
            uint64_t handler_us = h1 - h0;
#ifdef PRP_GUI_DIAG
            uint64_t handler_cpu_us = c1 - c0;
            uint64_t handler_minflt = mf1 - mf0;
            uint64_t handler_majflt = jf1 - jf0;
            uint64_t flush_max = 0, flush_sum = 0, flush_calls = 0, flush_px = 0;
            prp_fbdev_diag_get(&flush_max, &flush_sum, &flush_calls, &flush_px);
            if(handler_cpu_us > stat_handler_cpu_max) stat_handler_cpu_max = handler_cpu_us;
            stat_handler_cpu_sum += handler_cpu_us;
            if(flush_max > stat_flush_max) stat_flush_max = flush_max;
            stat_flush_sum += flush_sum;
            stat_flush_calls += flush_calls;
            stat_flush_px += flush_px;
            stat_minflt += handler_minflt;
            stat_majflt += handler_majflt;
            if(handler_us > 100000) {
                fprintf(stderr,
                        "prp-gui: slow handler t=%llu wall=%llu ms cpu=%llu ms flush_max=%llu ms flush_sum=%llu ms calls=%llu px=%llu minflt=%llu majflt=%llu\n",
                        (unsigned long long)(h1 / 1000),
                        (unsigned long long)(handler_us / 1000),
                        (unsigned long long)(handler_cpu_us / 1000),
                        (unsigned long long)(flush_max / 1000),
                        (unsigned long long)(flush_sum / 1000),
                        (unsigned long long)flush_calls,
                        (unsigned long long)flush_px,
                        (unsigned long long)handler_minflt,
                        (unsigned long long)handler_majflt);
            }
#endif
            if(handler_us > stat_handler_max) stat_handler_max = handler_us;
            if(handler_us > 20000) stat_slow++;
            uint64_t gap = iter_start - stat_prev_start;
            stat_prev_start = iter_start;
            if(gap > 100000) {
                stat_stalls++;
                fprintf(stderr, "prp-gui: stall %llu ms (job=%d)\n",
                        (unsigned long long)(gap / 1000), g_job.running ? 1 : 0);
            }
            if(h1 - stat_window >= 2000000) {
#ifdef PRP_GUI_DIAG
                fprintf(stderr,
                        "prp-gui: stats t=%llu handler_max=%llu ms cpu_max=%llu ms slow=%llu stalls=%llu flush_max=%llu ms flush_sum=%llu ms flush_calls=%llu flush_px=%llu cpu_sum=%llu ms minflt=%llu majflt=%llu\n",
                        (unsigned long long)(h1 / 1000),
                        (unsigned long long)(stat_handler_max / 1000),
                        (unsigned long long)(stat_handler_cpu_max / 1000),
                        (unsigned long long)stat_slow,
                        (unsigned long long)stat_stalls,
                        (unsigned long long)(stat_flush_max / 1000),
                        (unsigned long long)(stat_flush_sum / 1000),
                        (unsigned long long)stat_flush_calls,
                        (unsigned long long)stat_flush_px,
                        (unsigned long long)(stat_handler_cpu_sum / 1000),
                        (unsigned long long)stat_minflt,
                        (unsigned long long)stat_majflt);
#else
                fprintf(stderr, "prp-gui: stats handler_max=%llu ms slow=%llu stalls=%llu\n",
                        (unsigned long long)(stat_handler_max / 1000),
                        (unsigned long long)stat_slow,
                        (unsigned long long)stat_stalls);
#endif
                stat_window = h1;
                stat_handler_max = 0;
                stat_slow = 0;
                stat_stalls = 0;
#ifdef PRP_GUI_DIAG
                stat_handler_cpu_max = 0;
                stat_handler_cpu_sum = 0;
                stat_flush_max = 0;
                stat_flush_sum = 0;
                stat_flush_calls = 0;
                stat_flush_px = 0;
                stat_minflt = 0;
                stat_majflt = 0;
#endif
            }
        }
        usleep(5000);
    }

    prp_desktop_overlay_shutdown();
    if(g_pwr_fd >= 0) close(g_pwr_fd);
    prp_fbdev_deinit(&fb);
    return 0;
}
