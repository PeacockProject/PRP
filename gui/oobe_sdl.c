// OOBE host simulator: SDL2 backend that launches the first-boot OOBE wizard straight away, so we
// can iterate on the polymorphic blueprint UI on the desktop. Point it at a local blueprint dir
// (holding configure.toml) with --local <dir> (default: current dir). The apply step is mocked here
// (no /sbin/peacock-oobe present), so it walks the screens + a fake progress bar.

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#include "oobe_wizard.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int scale = 100;
    const char *env = getenv("PRP_GUI_SCALE");
    if(env && *env) scale = atoi(env);
    const char *local = getenv("OOBE_BP_LOCAL");
    if(!local) local = ".";
    for(int i = 1; i < argc; i++) {
        if(!strcmp(argv[i], "--local") && i + 1 < argc) local = argv[++i];
        else if(!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atoi(argv[++i]);
    }

    lv_init();

    /* Display: v9 in-tree SDL driver (no lv_drivers). */
    lv_display_t *disp = lv_sdl_window_create(SDL_HOR_RES, SDL_VER_RES);
    if(!disp) {
        fprintf(stderr, "oobe-gui-host: SDL window create failed\n");
        return 1;
    }
    if(SDL_ZOOM != 1) lv_sdl_window_set_zoom(disp, (float)SDL_ZOOM);
    lv_obj_set_style_bg_opa(lv_display_get_screen_active(disp), LV_OPA_COVER, 0);

    lv_sdl_mouse_create();

    oobe_cfg_t cfg = {0};
    cfg.screen_w = SDL_HOR_RES;
    cfg.screen_h = SDL_VER_RES;
    cfg.scale_pct = scale;
    cfg.device_name = "QEMU x86_64";
    cfg.flavor = "arch";
    cfg.flavor_name = "Arch";
    cfg.root = "/tmp/oobe-root";
    cfg.blueprint_local = local; // sim: render from a local configure.toml, mock the apply
    prp_oobe_show(&cfg);

    while(!g_stop) {
        lv_tick_inc(5);
        lv_timer_handler();
        usleep(5000);
    }
    return 0;
}
