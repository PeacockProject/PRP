// DRM/KMS output for kernels that have no /dev/fb0. See prp_drm.h.
//
// Plain ioctls instead of libdrm keep prp-gui a single static binary.

#include "prp_drm.h"

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_IDS 32
#define MAX_MODES 64

typedef struct {
    uint32_t connector;
    uint32_t crtc;
    struct drm_mode_modeinfo mode;
} output_t;

static int g_fd = -1;
static output_t g_out;
static uint32_t g_fb_id;
static uint32_t g_handle;
static bool g_no_dirtyfb;

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while(r != 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static bool fail(const char *what) {
    fprintf(stderr, "prp-drm: %s: %s\n", what, strerror(errno));
    return false;
}

static uint64_t ptr(const void *p) {
    return (uint64_t)(uintptr_t)p;
}

// Prefer the CRTC the bootloader or kernel already drives for this connector.
static uint32_t pick_crtc(int fd, const uint32_t *crtcs, uint32_t n_crtcs,
                          uint32_t current_encoder, const uint32_t *encoders,
                          uint32_t n_encoders) {
    struct drm_mode_get_encoder enc = {.encoder_id = current_encoder};
    if(current_encoder && xioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0 && enc.crtc_id) {
        return enc.crtc_id;
    }
    for(uint32_t e = 0; e < n_encoders; e++) {
        memset(&enc, 0, sizeof(enc));
        enc.encoder_id = encoders[e];
        if(xioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) != 0) continue;
        for(uint32_t c = 0; c < n_crtcs; c++) {
            if(enc.possible_crtcs & (1u << c)) return crtcs[c];
        }
    }
    return 0;
}

static bool find_output(int fd, output_t *out, bool verbose) {
    uint32_t crtcs[MAX_IDS], conns[MAX_IDS];
    struct drm_mode_card_res res = {
        .crtc_id_ptr = ptr(crtcs),
        .count_crtcs = MAX_IDS,
        .connector_id_ptr = ptr(conns),
        .count_connectors = MAX_IDS,
    };
    if(xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) return fail("GETRESOURCES");
    // The kernel reports the real totals and fills the arrays only if they fit.
    if(res.count_crtcs > MAX_IDS || res.count_connectors > MAX_IDS) {
        errno = E2BIG;
        return fail("too many display objects");
    }

    bool found = false;
    for(uint32_t i = 0; i < res.count_connectors; i++) {
        // Asking with no room for modes makes the kernel probe the connector.
        struct drm_mode_get_connector probe = {.connector_id = conns[i]};
        if(xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &probe) != 0) continue;

        static struct drm_mode_modeinfo modes[MAX_MODES];
        uint32_t encoders[MAX_IDS];
        struct drm_mode_get_connector c = {
            .connector_id = conns[i],
            .modes_ptr = ptr(modes),
            .count_modes = MAX_MODES,
            .encoders_ptr = ptr(encoders),
            .count_encoders = MAX_IDS,
        };
        if(xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) != 0) continue;
        if(verbose) {
            printf("connector %u: type %u, %s, %u modes\n", c.connector_id, c.connector_type,
                   c.connection == 1 ? "connected" : "not connected", c.count_modes);
        }
        if(c.connection != 1 || c.count_modes == 0 || c.count_modes > MAX_MODES ||
           c.count_encoders > MAX_IDS) {
            continue;
        }

        uint32_t crtc = pick_crtc(fd, crtcs, res.count_crtcs, c.encoder_id,
                                  encoders, c.count_encoders);
        if(!crtc) continue;

        // Keep a mode that is already lit, else the panel's preferred one.
        int best = -1;
        struct drm_mode_crtc cur = {.crtc_id = crtc};
        bool lit = xioctl(fd, DRM_IOCTL_MODE_GETCRTC, &cur) == 0 && cur.mode_valid;
        for(uint32_t m = 0; m < c.count_modes; m++) {
            bool is_lit = lit && modes[m].hdisplay == cur.mode.hdisplay &&
                          modes[m].vdisplay == cur.mode.vdisplay &&
                          modes[m].vrefresh == cur.mode.vrefresh;
            if(verbose) {
                printf("  mode %u: %ux%u@%u%s%s\n", m, modes[m].hdisplay, modes[m].vdisplay,
                       modes[m].vrefresh,
                       modes[m].type & DRM_MODE_TYPE_PREFERRED ? " preferred" : "",
                       is_lit ? " active" : "");
            }
            if(is_lit) {
                best = (int)m;
            } else if(best < 0 && !lit && (modes[m].type & DRM_MODE_TYPE_PREFERRED)) {
                best = (int)m;
            }
        }
        if(best < 0) best = 0;
        if(found) continue; // keep listing in verbose mode
        out->connector = c.connector_id;
        out->crtc = crtc;
        out->mode = modes[best];
        found = true;
        if(!verbose) break;
    }
    if(!found) {
        errno = ENODEV;
        return fail("no connected display");
    }
    return true;
}

static bool set_crtc(void) {
    struct drm_mode_crtc crtc = {
        .crtc_id = g_out.crtc,
        .fb_id = g_fb_id,
        .set_connectors_ptr = ptr(&g_out.connector),
        .count_connectors = 1,
        .mode = g_out.mode,
        .mode_valid = 1,
    };
    return xioctl(g_fd, DRM_IOCTL_MODE_SETCRTC, &crtc) == 0;
}

// A panel can come up lit but at brightness 0. Leave any other level alone.
static void ensure_backlight(void) {
    static const char base[] = "/sys/class/backlight";
    DIR *dir = opendir(base);
    if(!dir) return;
    struct dirent *e;
    while((e = readdir(dir)) != NULL) {
        if(e->d_name[0] == '.') continue;
        char path[512];
        int level = -1, max = 0;
        snprintf(path, sizeof(path), "%s/%s/brightness", base, e->d_name);
        FILE *f = fopen(path, "r");
        if(f) {
            if(fscanf(f, "%d", &level) != 1) level = -1;
            fclose(f);
        }
        if(level != 0) continue;
        snprintf(path, sizeof(path), "%s/%s/max_brightness", base, e->d_name);
        f = fopen(path, "r");
        if(f) {
            if(fscanf(f, "%d", &max) != 1) max = 0;
            fclose(f);
        }
        if(max <= 0) continue;
        snprintf(path, sizeof(path), "%s/%s/brightness", base, e->d_name);
        f = fopen(path, "w");
        if(f) {
            fprintf(f, "%d", max > 1 ? max / 2 : 1);
            fclose(f);
        }
    }
    closedir(dir);
}

static void release(prp_drm_t *drm) {
    if(drm->mem) munmap(drm->mem, drm->mem_len);
    if(g_fb_id) xioctl(g_fd, DRM_IOCTL_MODE_RMFB, &g_fb_id);
    if(g_handle) {
        struct drm_mode_destroy_dumb d = {.handle = g_handle};
        xioctl(g_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    }
    if(g_fd >= 0) close(g_fd);
    g_fd = -1;
    g_fb_id = 0;
    g_handle = 0;
    memset(drm, 0, sizeof(*drm));
    drm->fd = -1;
}

static bool create_buffer(prp_drm_t *drm) {
    struct drm_mode_create_dumb create = {
        .width = g_out.mode.hdisplay,
        .height = g_out.mode.vdisplay,
        .bpp = 32,
    };
    if(xioctl(g_fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) return fail("CREATE_DUMB");
    g_handle = create.handle;
    if(create.size == 0 || create.size > UINT32_MAX) {
        errno = EOVERFLOW;
        return fail("buffer size");
    }

    struct drm_mode_fb_cmd2 fb = {
        .width = create.width,
        .height = create.height,
        .pixel_format = DRM_FORMAT_XRGB8888,
        .handles = {create.handle},
        .pitches = {create.pitch},
    };
    if(xioctl(g_fd, DRM_IOCTL_MODE_ADDFB2, &fb) != 0) return fail("ADDFB2");
    g_fb_id = fb.fb_id;

    struct drm_mode_map_dumb map = {.handle = create.handle};
    if(xioctl(g_fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) return fail("MAP_DUMB");
    void *mem = mmap(NULL, (size_t)create.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     g_fd, (off_t)map.offset);
    if(mem == MAP_FAILED) return fail("mmap");
    memset(mem, 0, (size_t)create.size);

    drm->fd = g_fd;
    drm->mem = mem;
    drm->mem_len = (uint32_t)create.size;
    drm->width = create.width;
    drm->height = create.height;
    drm->line_length = create.pitch;
    return true;
}

bool prp_drm_open(prp_drm_t *drm, const char *path) {
    memset(drm, 0, sizeof(*drm));
    drm->fd = -1;
    g_fd = open(path, O_RDWR | O_CLOEXEC);
    if(g_fd < 0) return fail(path);
    g_no_dirtyfb = false;

    if(!find_output(g_fd, &g_out, false) || !create_buffer(drm)) {
        release(drm);
        return false;
    }
    if(!set_crtc()) {
        fail("SETCRTC");
        release(drm);
        return false;
    }
    ensure_backlight();
    fprintf(stderr, "prp-drm: %s connector=%u crtc=%u %ux%u@%u pitch=%u\n", path,
            g_out.connector, g_out.crtc, drm->width, drm->height, g_out.mode.vrefresh,
            drm->line_length);
    return true;
}

bool prp_drm_present(void) {
    if(g_fd < 0) return false;
    if(!g_no_dirtyfb) {
        struct drm_mode_fb_dirty_cmd dirty = {.fb_id = g_fb_id};
        if(xioctl(g_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0) return true;
        // Many vendor drivers, MediaTek's among them, do not implement it.
        g_no_dirtyfb = true;
    }
    // Setting the same buffer and mode again is a plain, blocking frame update.
    return set_crtc();
}

void prp_drm_close(prp_drm_t *drm) {
    release(drm);
}

bool prp_drm_print_info(const char *path) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if(fd < 0) return fail(path);
    output_t out;
    bool ok = find_output(fd, &out, true);
    if(ok) {
        printf("would use connector %u, crtc %u, %ux%u@%u\n", out.connector, out.crtc,
               out.mode.hdisplay, out.mode.vdisplay, out.mode.vrefresh);
    }
    close(fd);
    return ok;
}
