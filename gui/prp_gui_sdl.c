// PRP GUI host simulator: SDL2 display/input backend for the shared UI (prp_ui.c).
// Lets us iterate on the PRP GUI without flashing a phone. Layout lives in prp_ui.c.
//
// Build via: scripts/build-gui-host.sh (requires SDL2 dev libs)

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#include "lvgl/lvgl.h"
#include "lvgl/drivers/sdl/lv_sdl_window.h"
#include "lvgl/drivers/sdl/lv_sdl_mouse.h"

#ifndef SDL_HOR_RES
#define SDL_HOR_RES 540
#endif
#ifndef SDL_VER_RES
#define SDL_VER_RES 960
#endif
#ifndef SDL_ZOOM
#define SDL_ZOOM 1
#endif

#include "blueprint.h"
#include "prp_flavor_ui.h"
#include "prp_ui.h"
#include "prp_wizard.h"
#include "prp_net_ui.h"
#include "prp_desktop_overlay.h"

extern char **environ;

static volatile sig_atomic_t g_stop = 0;
static int g_scale_pct = 100;

static prp_wizard_cfg_t g_wiz;
static prp_flavor_cfg_t g_flavor;
static void launch_wizard(void) {
    if(prp_desktop_overlay_wizard_blocked() || prp_desktop_overlay_active()) return;
    prp_wizard_show(&g_wiz);
}
static void launch_flavors(void) { prp_flavor_show(&g_flavor); }
static void launch_network(void) {
    prp_net_ui_show(SDL_HOR_RES, SDL_VER_RES, g_scale_pct, g_wiz.wifi_ssids);
}

typedef struct {
    int fd;
    pid_t pid;
    bool running;
} prp_job_t;

static prp_job_t g_job = {.fd = -1, .pid = -1, .running = false};

/* Fork-under-render stress mode (PRP_GUI_FORK_STRESS=N). Build with
 * -DLV_USE_OS=LV_OS_PTHREAD -DLV_DRAW_SW_DRAW_UNIT_CNT=2 to exercise the
 * threaded renderer; every iteration forks+execs while full-screen drawing is
 * in flight. A hang or crash fails the run. */
static int g_stress_total = 0;
static int g_stress_done = 0;
static pid_t g_stress_pid = -1;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

// Backend command runner. Recognises two sim sentinels:
//   "@quit"        -> close the simulator
//   "@sim:<label>" -> just log it (no real action on the host)
// anything else is run through /bin/sh and its output streamed to the log console.
static void sim_run_cmd(const char *cmd) {
    if(!cmd) return;
    if(strcmp(cmd, "@quit") == 0) {
        g_stop = 1;
        return;
    }
    if(strncmp(cmd, "@sim:", 5) == 0) {
        prp_ui_log_appendf("\n[host] %s (simulated)\n", cmd + 5);
        return;
    }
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

    /* Same spawn path as the device GUI: safe under pthread draw units. */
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
    g_job.running = true;
}

static void stress_tick(lv_timer_t *t) {
    (void)t;
    lv_obj_invalidate(lv_screen_active());
    if(g_stress_pid > 0) {
        int st;
        if(waitpid(g_stress_pid, &st, WNOHANG) != g_stress_pid) return;
        g_stress_pid = -1;
    }
    if(g_stress_done >= g_stress_total) {
        if(!g_job.running) {
            printf("fork-stress: PASS %d iterations\n", g_stress_done);
            fflush(stdout);
            g_stop = 1;
        }
        return;
    }
    /* Every fifth iteration exercises the posix_spawn path used by the UI. */
    if((g_stress_done % 5) == 4) {
        if(!g_job.running) {
            sim_run_cmd("true");
            g_stress_done++;
        }
        return;
    }
    pid_t pid = fork();
    if(pid == 0) {
        execl("/bin/true", "true", (char *)NULL);
        _exit(127);
    }
    if(pid < 0) {
        fprintf(stderr, "fork-stress: fork failed: %s\n", strerror(errno));
        g_stop = 1;
        return;
    }
    g_stress_pid = pid;
    g_stress_done++;
}

static void usage(const char *argv0) {
    fprintf(stderr, "usage: %s [--scale PCT]\n", argv0);
}

int main(int argc, char **argv) {
    /* posix_spawn children inherit PATH; set it once before any render threads
     * start. The fork child must not call setenv itself. */
    setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
    if(argc == 5 && strcmp(argv[1], "--fetch-flavors") == 0)
        return bp_fetch_flavors_file(argv[2], argv[3], argv[4]) == 0 ? 0 : 1;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    const char *env_scale = getenv("PRP_GUI_SCALE");
    if(env_scale && *env_scale) g_scale_pct = atoi(env_scale);

    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if(strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            g_scale_pct = atoi(argv[++i]);
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    lv_init();

    /* Display: v9 in-tree SDL driver (no lv_drivers). */
    lv_display_t *disp = lv_sdl_window_create(SDL_HOR_RES, SDL_VER_RES);
    if(!disp) {
        fprintf(stderr, "prp-gui-host: SDL window create failed\n");
        return 1;
    }
    if(SDL_ZOOM != 1) lv_sdl_window_set_zoom(disp, (float)SDL_ZOOM);
    lv_obj_set_style_bg_opa(lv_display_get_screen_active(disp), LV_OPA_COVER, 0);

    /* Input: mouse as touch. */
    lv_sdl_mouse_create();

    const char *envp = getenv("PRP_GUI_LOGO");
    const char *logo_paths[6];
    size_t li = 0;
    if(envp && *envp) logo_paths[li++] = envp;
    logo_paths[li++] = "header_logo.png";
    logo_paths[li++] = "logo_header.png";
    logo_paths[li++] = "../header_logo.png";
    logo_paths[li++] = "/etc/prp/header_logo.png";
    logo_paths[li] = NULL;

    static const prp_ui_item_t buttons[] = {
        {"Terminal", "Open a host shell", LV_SYMBOL_KEYBOARD,
         "setsid -f sh -lc 'xterm -e sh || alacritty -e sh || gnome-terminal -- sh || konsole -e sh'"},
        {"Config", "Print the GUI config", LV_SYMBOL_SETTINGS, "sh -lc 'echo PRP_GUI_SCALE=$PRP_GUI_SCALE'"},
        {"Quit", "Close the simulator", LV_SYMBOL_CLOSE, "@quit"},
        {"No-op", "Do nothing", LV_SYMBOL_OK, "true"},
    };
    static const prp_ui_item_t power_items[] = {
        {"Reboot", NULL, NULL, "@sim:Reboot"},
        {"Power off", NULL, NULL, "@sim:Power off"},
        {"Cancel", NULL, NULL, NULL},
    };

    prp_ui_cfg_t cfg = {0};
    cfg.screen_w = SDL_HOR_RES;
    cfg.screen_h = SDL_VER_RES;
    cfg.scale_pct = g_scale_pct;
    cfg.logo_paths = logo_paths;
    cfg.buttons = buttons;
    cfg.n_buttons = (int)(sizeof(buttons) / sizeof(buttons[0]));
    cfg.power_items = power_items;
    cfg.n_power = (int)(sizeof(power_items) / sizeof(power_items[0]));
    cfg.run_cmd = sim_run_cmd;
    cfg.reason = "Demo: the normal system failed to boot (kernel panic during early init).";
    cfg.help_url = "https://wiki.peacockos.org/recovery";

    g_wiz.screen_w = SDL_HOR_RES;
    g_wiz.screen_h = SDL_VER_RES;
    g_wiz.scale_pct = g_scale_pct;
    g_wiz.device_name = "QEMU x86_64";
    g_wiz.device_codename = "qemu-x86_64";
    g_wiz.run_cmd = sim_run_cmd;
    g_wiz.reboot_cmd = "@sim:Reboot";
    g_wiz.flavors = "Arch\nDebian\nAlpine";
    g_wiz.disks = "Internal storage (sda)";
    /* Mock scan rows may carry "<signal>\t<security>\t" metadata or plain SSIDs. */
    g_wiz.wifi_ssids = getenv("PRP_GUI_WIFI_MOCK");
    if(!g_wiz.wifi_ssids || !*g_wiz.wifi_ssids)
        g_wiz.wifi_ssids = "-52\twpa2\tPeacockNet\n"
                           "-61\twpa3\tHome Wi-Fi 5G\n"
                           "-74\topen\tguest\n"
                           "-83\twep\tCafe Guest";
    /* Set PRP_BP_BASE + PRP_BP_PUBKEY to exercise the live flavor-index fetch in the sim. */
    g_wiz.blueprint_base_url = getenv("PRP_BP_BASE");
    g_wiz.blueprint_pubkey = getenv("PRP_BP_PUBKEY");
    g_flavor.screen_w = SDL_HOR_RES;
    g_flavor.screen_h = SDL_VER_RES;
    g_flavor.scale_pct = g_scale_pct;
    g_flavor.blueprint_base_url = g_wiz.blueprint_base_url;
    g_flavor.blueprint_pubkey = g_wiz.blueprint_pubkey;
    g_flavor.run_cmd = sim_run_cmd;
    g_flavor.demo = 1;
    cfg.on_install = launch_wizard;
    cfg.on_network = launch_network;
    cfg.on_flavors = launch_flavors;
    prp_ui_build(&cfg);
    {
        prp_desktop_overlay_cfg_t dcfg;
        memset(&dcfg, 0, sizeof(dcfg));
        dcfg.screen_w = SDL_HOR_RES;
        dcfg.screen_h = SDL_VER_RES;
        dcfg.scale_pct = g_scale_pct;
        dcfg.device_name = "QEMU x86_64";
        dcfg.logo_paths = logo_paths;
        prp_desktop_overlay_init(&dcfg);
    }

    const char *stress = getenv("PRP_GUI_FORK_STRESS");
    if(stress && *stress) {
        g_stress_total = atoi(stress);
        if(g_stress_total > 0) {
            printf("fork-stress: %d iterations\n", g_stress_total);
            fflush(stdout);
            lv_timer_create(stress_tick, 20, NULL);
        }
    }

    while(!g_stop) {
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
                    (void)waitpid(g_job.pid, &st, WNOHANG);
                    close(g_job.fd);
                    g_job.fd = -1;
                    g_job.running = false;
                    if(WIFEXITED(st)) prp_ui_log_appendf("[exit] code=%d\n", WEXITSTATUS(st));
                    else if(WIFSIGNALED(st)) prp_ui_log_appendf("[exit] signal=%d\n", WTERMSIG(st));
                    else prp_ui_log_appendf("[exit] done\n");
                    break;
                }
                if(errno == EINTR) continue;
                if(errno == EAGAIN || errno == EWOULDBLOCK) break;
                prp_ui_log_appendf("[err] read: %s\n", strerror(errno));
                break;
            }
        }
        lv_tick_inc(5);
        lv_timer_handler();
        usleep(5000);
    }

    prp_desktop_overlay_shutdown();
    return 0;
}
