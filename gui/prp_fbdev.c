// PRP fbdev backend for LVGL.
// LVGL renders RGB565 (LV_COLOR_FORMAT_DEFAULT=RGB565, 16bpp); the flush converts
// to the framebuffer's native 16/24/32-bpp layout.

#include "prp_fbdev.h"
#include "prp_drm.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static prp_fbdev_t g_fb;
// Set when g_fb is a DRM buffer, which has to be presented after drawing.
static bool g_is_drm;
static prp_drm_t g_drm;

#if defined(PRP_BENCH) || defined(PRP_GUI_DIAG)
#include <time.h>
#endif

#ifdef PRP_BENCH
static prp_fbdev_stats_t g_stats;

void prp_fbdev_stats_reset(void) {
    memset(&g_stats, 0, sizeof(g_stats));
}

void prp_fbdev_stats_get(prp_fbdev_stats_t *out) {
    if(out) *out = g_stats;
}
#endif

#ifdef PRP_GUI_DIAG
#include <sched.h>

// Lightweight always-on-in-diagnostic-build timing so the watchdog can tell a
// slow framebuffer flush from slow LVGL rendering or a descheduled process.
static uint64_t g_diag_flush_max_us;
static uint64_t g_diag_flush_sum_us;
static uint64_t g_diag_flush_calls;
static uint64_t g_diag_flush_px;

// Freeze probes. A slow flush writes the normal pixel count while process CPU
// time still accrues, so the task is on-CPU but the hardware is stalling it.
// Two cheap probes separate the candidates:
//   alu - dependent integer chain, measures the real core clock
//   mem - 1 MiB memset, measures the DRAM/interconnect write path
// plus a dump of the display/CPU clock rates. Probes only run around flushes
// that were already slow, so normal frames are not perturbed.
static int g_probe_state = -1;   // -1 = env not read yet, 0 = off, 1 = on
static uint64_t g_probe_alu_ref_us;
static uint64_t g_probe_last_ms;
static bool g_probe_prev_slow;
static uint8_t g_probe_mem[1024 * 1024];

static uint64_t probe_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t probe_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

// Signed delta so a probe that crosses a second boundary cannot underflow
// (tv_nsec wraps independently of tv_sec).
static uint64_t probe_elapsed_us(const struct timespec *t0, const struct timespec *t1) {
    int64_t us = (int64_t)(t1->tv_sec - t0->tv_sec) * 1000000 +
                 (int64_t)(t1->tv_nsec - t0->tv_nsec) / 1000;
    return us > 0 ? (uint64_t)us : 0;
}

static uint64_t probe_alu(uint32_t iters) {
    uint32_t x = 0x12345678u;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for(uint32_t i = 0; i < iters; i++) {
        x = x * 1664525u + 1013904223u;
        __asm__ __volatile__("" : "+r"(x));
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if(x == 0xDEADBEEFu) g_probe_mem[0] ^= 1u;   // keep the chain live
    return probe_elapsed_us(&t0, &t1);
}

static uint64_t probe_mem(void) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    memset(g_probe_mem, (int)(t0.tv_nsec & 0xFFu), sizeof(g_probe_mem));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return probe_elapsed_us(&t0, &t1);
}

static long probe_read_long(const char *path) {
    char b[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if(n <= 0) return -1;
    b[n] = '\0';
    return strtol(b, NULL, 10);
}

static void probe_dump(const char *tag, uint64_t flush_us) {
    int cpu = sched_getcpu();
    char freq_path[96];
    snprintf(freq_path, sizeof(freq_path),
             "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);

    long freq = probe_read_long(freq_path);
    long mdp = probe_read_long("/sys/kernel/debug/clk/gcc_mdss_mdp_clk/clk_rate");
    long mdpsrc = probe_read_long("/sys/kernel/debug/clk/mdp_clk_src/clk_rate");
    long byte = probe_read_long("/sys/kernel/debug/clk/gcc_mdss_byte0_clk/clk_rate");
    long pclk = probe_read_long("/sys/kernel/debug/clk/gcc_mdss_pclk0_clk/clk_rate");
    long dsi = probe_read_long("/sys/kernel/debug/clk/dsi0pllbyte/clk_rate");
    long axi = probe_read_long("/sys/kernel/debug/clk/gcc_mdss_axi_clk/clk_rate");
    long ac0 = probe_read_long("/sys/kernel/debug/clk/apcs-cpu0-clk/clk_rate");
    long ac0s = probe_read_long("/sys/kernel/debug/clk/apcs-cpu0-clk-src/clk_rate");
    long ac4 = probe_read_long("/sys/kernel/debug/clk/apcs-cpu4-clk/clk_rate");
    long ac4s = probe_read_long("/sys/kernel/debug/clk/apcs-cpu4-clk-src/clk_rate");

    uint64_t alu = probe_alu(200000);
    uint64_t mem = probe_mem();

    fprintf(stderr,
            "prp-fb: probe %s t=%llu flush_us=%llu cpu=%d freq=%ld alu200k_us=%llu ref_us=%llu mem1m_us=%llu"
            " mdp=%ld mdpsrc=%ld byte=%ld pclk=%ld dsi=%ld axi=%ld"
            " ac0=%ld ac0s=%ld ac4=%ld ac4s=%ld\n",
            tag, (unsigned long long)probe_now_ms(), (unsigned long long)flush_us,
            cpu, freq, (unsigned long long)alu, (unsigned long long)g_probe_alu_ref_us,
            (unsigned long long)mem, mdp, mdpsrc, byte, pclk, dsi, axi,
            ac0, ac0s, ac4, ac4s);
    fflush(stderr);
}

static void probe_init(void) {
    g_probe_state = getenv("PRP_GUI_PROBE") ? 1 : 0;
    if(!g_probe_state) return;
    memset(g_probe_mem, 0x5A, sizeof(g_probe_mem));   // fault the pages in now
    uint64_t best = (uint64_t)-1;
    for(int i = 0; i < 8; i++) {
        uint64_t v = probe_alu(200000);
        if(v < best) best = v;
    }
    g_probe_alu_ref_us = best ? best : 1;
    fprintf(stderr, "prp-fb: probe enabled ref_alu200k_us=%llu mem=1024KiB\n",
            (unsigned long long)g_probe_alu_ref_us);
}

// Optional low-rate probe that runs even when the UI is idle, so a parked CPU
// clock can be caught without any user input.
static int g_idle_probe_state = -1;   // -1 = env not read yet, 0 = off, 1 = on
static uint64_t g_idle_probe_iv_us;
static uint64_t g_idle_probe_next_us;

void prp_fbdev_diag_idle_probe(void) {
    if(g_probe_state < 0) probe_init();
    if(g_probe_state != 1) return;

    if(g_idle_probe_state < 0) {
        const char *v = getenv("PRP_GUI_PROBE_IDLE_MS");
        uint64_t ms = v ? (uint64_t)strtoull(v, NULL, 10) : 0;
        g_idle_probe_state = ms ? 1 : 0;
        if(g_idle_probe_state) {
            g_idle_probe_iv_us = ms * 1000u;
            g_idle_probe_next_us = probe_now_us() + g_idle_probe_iv_us;
            fprintf(stderr, "prp-fb: idle probe every %llu ms\n", (unsigned long long)ms);
        }
    }
    if(g_idle_probe_state != 1) return;

    uint64_t now = probe_now_us();
    if(now < g_idle_probe_next_us) return;
    g_idle_probe_next_us = now + g_idle_probe_iv_us;

    uint64_t alu = probe_alu(200000);
    if(alu > g_probe_alu_ref_us * 3u) probe_dump("idle-slow", 0);
}


void prp_fbdev_diag_reset(void) {
    g_diag_flush_max_us = 0;
    g_diag_flush_sum_us = 0;
    g_diag_flush_calls = 0;
    g_diag_flush_px = 0;
}

void prp_fbdev_diag_get(uint64_t *max_us, uint64_t *sum_us, uint64_t *calls,
                        uint64_t *px) {
    if(max_us) *max_us = g_diag_flush_max_us;
    if(sum_us) *sum_us = g_diag_flush_sum_us;
    if(calls) *calls = g_diag_flush_calls;
    if(px) *px = g_diag_flush_px;
}
#endif

static inline uint32_t scale_chan(uint32_t v, uint32_t in_bits, uint32_t out_bits) {
    if(in_bits == 0 || out_bits == 0) return 0;
    const uint32_t in_max = (1u << in_bits) - 1u;
    const uint32_t out_max = (1u << out_bits) - 1u;
    return (v * out_max + in_max / 2u) / in_max;
}

static inline uint32_t get_r565(uint16_t c) { return (c >> 11) & 0x1Fu; }
static inline uint32_t get_g565(uint16_t c) { return (c >> 5) & 0x3Fu; }
static inline uint32_t get_b565(uint16_t c) { return c & 0x1Fu; }

static inline uint32_t pack_pixel(const prp_fbdev_t *fb, uint16_t rgb565) {
    uint32_t r = scale_chan(get_r565(rgb565), 5, fb->rlen);
    uint32_t g = scale_chan(get_g565(rgb565), 6, fb->glen);
    uint32_t b = scale_chan(get_b565(rgb565), 5, fb->blen);
    /*
     * Many Android-era fbdev drivers expose a "transp" bitfield but it's either
     * ignored by the display engine or can be reported inconsistently. Setting
     * alpha to a non-zero value has caused visible color artifacts on some devices
     * (e.g. full-screen red tint). For PRP we prefer deterministic RGB output,
     * so we always write alpha as 0.
     */
    uint32_t a = 0;

    uint32_t out = 0;
    out |= (r & ((1u << fb->rlen) - 1u)) << fb->roff;
    out |= (g & ((1u << fb->glen) - 1u)) << fb->goff;
    out |= (b & ((1u << fb->blen) - 1u)) << fb->boff;
    if(fb->alen) out |= (a & ((1u << fb->alen) - 1u)) << fb->aoff;
    return out;
}

// RGB565 -> native framebuffer pixel, precomputed once at init. The old flush
// ran three integer divisions (scale_chan takes runtime bit counts, so the
// compiler cannot turn them into shifts) per pixel, per duplicated row; a
// full-screen 2x flush spent well over 100 ms doing arithmetic. 256 KiB of
// BSS is cheap next to LVGL's pool; pages are only touched for colors used.
static uint32_t g_pal32[65536];
static bool g_pal32_ready;

static void build_palette(const prp_fbdev_t *fb) {
    g_pal32_ready = false;
    if(fb->bpp != 24 && fb->bpp != 32) return;
    for(uint32_t c = 0; c < 65536u; c++) {
        g_pal32[c] = pack_pixel(fb, (uint16_t)c);
    }
    g_pal32_ready = true;
}

static bool init_drm(prp_fbdev_t *fb, const char *path) {
    if(!prp_drm_open(&g_drm, path)) return false;
    fb->fd = g_drm.fd;
    fb->mem = g_drm.mem;
    fb->mem_len = g_drm.mem_len;
    fb->width = g_drm.width;
    fb->height = g_drm.height;
    fb->line_length = g_drm.line_length;
    // XRGB8888
    fb->bpp = 32;
    fb->roff = 16;
    fb->goff = 8;
    fb->boff = 0;
    fb->rlen = fb->glen = fb->blen = 8;
    g_is_drm = true;
    g_fb = *fb;
    build_palette(&g_fb);
    return true;
}

bool prp_fbdev_init(prp_fbdev_t *fb, const char *path) {
    if(!fb || !path) return false;
    memset(fb, 0, sizeof(*fb));
    g_is_drm = false;

    if(strncmp(path, "/dev/dri/", 9) == 0) return init_drm(fb, path);

    int fd = open(path, O_RDWR | O_CLOEXEC);
    if(fd < 0) {
        const int err = errno;
        perror("prp_fbdev: open");
        if(err != ENOENT) return false;
        // No framebuffer device at all: this kernel may only offer DRM/KMS.
        for(int i = 0; i < 4; i++) {
            char card[32];
            snprintf(card, sizeof(card), "/dev/dri/card%d", i);
            if(access(card, F_OK) == 0 && init_drm(fb, card)) return true;
        }
        return false;
    }

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    if(ioctl(fd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        perror("prp_fbdev: FBIOGET_FSCREENINFO");
        close(fd);
        return false;
    }
    if(ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) != 0) {
        perror("prp_fbdev: FBIOGET_VSCREENINFO");
        close(fd);
        return false;
    }

    uint32_t mem_len = (uint32_t)finfo.smem_len;
    uint8_t *mem = mmap(NULL, mem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(mem == MAP_FAILED) {
        perror("prp_fbdev: mmap");
        close(fd);
        return false;
    }

    fb->fd = fd;
    fb->mem = mem;
    fb->mem_len = mem_len;
    fb->width = vinfo.xres;
    fb->height = vinfo.yres;
    fb->bpp = vinfo.bits_per_pixel;
    fb->line_length = (uint32_t)finfo.line_length;
    fb->xoffset = vinfo.xoffset;
    fb->yoffset = vinfo.yoffset;

    fb->roff = vinfo.red.offset;
    fb->rlen = vinfo.red.length;
    fb->goff = vinfo.green.offset;
    fb->glen = vinfo.green.length;
    fb->boff = vinfo.blue.offset;
    fb->blen = vinfo.blue.length;
    fb->aoff = vinfo.transp.offset;
    fb->alen = vinfo.transp.length;

    // Keep a global for the LVGL flush callback.
    g_fb = *fb;
    build_palette(&g_fb);

    // Debug: write fb format info for on-device troubleshooting.
    FILE *df = fopen("/tmp/prp-gui-fbinfo.txt", "w");
    if(df) {
        fprintf(df, "path=%s\n", path);
        fprintf(df, "xres=%u yres=%u xoff=%u yoff=%u bpp=%u line_len=%u smem_len=%u\n",
                vinfo.xres, vinfo.yres, vinfo.xoffset, vinfo.yoffset, vinfo.bits_per_pixel,
                (unsigned)finfo.line_length, (unsigned)finfo.smem_len);
        fprintf(df, "red off=%u len=%u\n", vinfo.red.offset, vinfo.red.length);
        fprintf(df, "green off=%u len=%u\n", vinfo.green.offset, vinfo.green.length);
        fprintf(df, "blue off=%u len=%u\n", vinfo.blue.offset, vinfo.blue.length);
        fprintf(df, "transp off=%u len=%u\n", vinfo.transp.offset, vinfo.transp.length);
        fclose(df);
    }

    return fb->width > 0 && fb->height > 0 && fb->line_length > 0;
}

void prp_fbdev_deinit(prp_fbdev_t *fb) {
    if(!fb) return;
    if(g_is_drm) {
        prp_drm_close(&g_drm);
        g_is_drm = false;
        memset(fb, 0, sizeof(*fb));
        memset(&g_fb, 0, sizeof(g_fb));
        return;
    }
    if(fb->mem && fb->mem_len) {
        munmap(fb->mem, fb->mem_len);
    }
    if(fb->fd > 0) close(fb->fd);
    memset(fb, 0, sizeof(*fb));
    memset(&g_fb, 0, sizeof(g_fb));
}

static inline uint8_t *row_ptr(const prp_fbdev_t *fb, int32_t x, int32_t y) {
    uint32_t bytespp = fb->bpp / 8u;
    uint32_t px_off = (uint32_t)(x + (int32_t)fb->xoffset);
    uint32_t py_off = (uint32_t)(y + (int32_t)fb->yoffset);
    uint32_t off = py_off * fb->line_length + px_off * bytespp;
    if(off >= fb->mem_len) return NULL;
    return fb->mem + off;
}

void prp_fbdev_clear(prp_fbdev_t *fb, uint16_t rgb565) {
    if(!fb || !fb->mem || fb->width == 0 || fb->height == 0 || fb->line_length == 0) return;
    const uint32_t bytespp = fb->bpp / 8u;
    if(bytespp == 0) return;

    const uint32_t px = fb->width;
    const uint32_t packed = pack_pixel(fb, rgb565);

    for(uint32_t y = 0; y < fb->height; y++) {
        uint8_t *dst = row_ptr(fb, 0, (int32_t)y);
        if(!dst) break;
        if(fb->bpp == 16) {
            uint16_t *d16 = (uint16_t *)dst;
            const uint16_t p16 = (uint16_t)packed;
            for(uint32_t x = 0; x < px; x++) d16[x] = p16;
        } else if(fb->bpp == 32) {
            uint32_t *d32 = (uint32_t *)dst;
            for(uint32_t x = 0; x < px; x++) d32[x] = packed;
        } else if(fb->bpp == 24) {
            const uint8_t b0 = (uint8_t)(packed & 0xFFu);
            const uint8_t b1 = (uint8_t)((packed >> 8) & 0xFFu);
            const uint8_t b2 = (uint8_t)((packed >> 16) & 0xFFu);
            for(uint32_t x = 0; x < px; x++) {
                dst[x * 3 + 0] = b0;
                dst[x * 3 + 1] = b1;
                dst[x * 3 + 2] = b2;
            }
        } else {
            // Unknown bpp: safest is a zero-fill of the active line region.
            memset(dst, 0, (size_t)px * (size_t)bytespp);
        }
    }
    if(g_is_drm) {
        prp_drm_present();
        return;
    }
    // Make sure the display sees the new contents promptly.
    (void)msync(fb->mem, fb->mem_len, MS_SYNC);
}

// Integer upscale factor (1 = render 1:1). When >1, LVGL renders at a logical
// resolution and each logical pixel is written as a factor×factor block.
static int g_scale = 1;
void prp_fbdev_set_scale(int factor) { g_scale = (factor < 1) ? 1 : factor; }

// Scratch line for the upscale path: one logical row converted to native
// framebuffer pixels, reused for every duplicated physical row.
static uint8_t *g_line_buf;
static size_t g_line_cap;

static uint8_t *line_reserve(size_t need) {
    if(need > g_line_cap) {
        uint8_t *p = (uint8_t *)realloc(g_line_buf, need);
        if(!p) return NULL;
        g_line_buf = p;
        g_line_cap = need;
    }
    return g_line_buf;
}

static void flush_pixels(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    const prp_fbdev_t *fb = &g_fb;
    /* v9 renders RGB565: reinterpret the draw buffer as native-order 16-bit
     * pixels (lv_color16_t is a bitfield struct with no `.full` in 9.6). */
    const uint16_t *color_p = (const uint16_t *)px_map;
    if(!fb->mem || fb->width == 0 || fb->height == 0) {
        lv_display_flush_ready(disp);
        return;
    }

    if(area->x2 < 0 || area->y2 < 0 || area->x1 > (int32_t)fb->width - 1 || area->y1 > (int32_t)fb->height - 1) {
        lv_display_flush_ready(disp);
        return;
    }

    int32_t x1 = area->x1 < 0 ? 0 : area->x1;
    int32_t y1 = area->y1 < 0 ? 0 : area->y1;
    int32_t x2 = area->x2 > (int32_t)fb->width - 1 ? (int32_t)fb->width - 1 : area->x2;
    int32_t y2 = area->y2 > (int32_t)fb->height - 1 ? (int32_t)fb->height - 1 : area->y2;

    const int32_t w = (x2 - x1 + 1);
    if(w <= 0) {
        lv_display_flush_ready(disp);
        return;
    }

    // 24/32bpp framebuffers convert every source pixel through the palette.
    // (16bpp is assumed to already be RGB565.)
    if((fb->bpp == 24 || fb->bpp == 32) && !g_pal32_ready) build_palette(fb);

    // Upscale path: LVGL rendered at a logical resolution; write each logical
    // pixel as a g_scale×g_scale block. area/color_p are in logical coords.
    // Convert each logical row once into a scratch line, then duplicate that
    // line with memcpy — the old code repacked and bounds-checked every
    // physical pixel.
    if(g_scale > 1) {
        const int s = g_scale;
        const uint32_t bytespp = fb->bpp / 8u;
        if(bytespp == 0) {
            lv_display_flush_ready(disp);
            return;
        }

        const int32_t fx = x1 * s;
        const size_t line_px = (size_t)w * (size_t)s;
        const size_t line_bytes = line_px * bytespp;

        int32_t copy_px = (int32_t)line_px;
        if(fx >= (int32_t)fb->width) {
            lv_display_flush_ready(disp);
            return;
        }
        if(fx + copy_px > (int32_t)fb->width) copy_px = (int32_t)fb->width - fx;
        if(copy_px <= 0) {
            lv_display_flush_ready(disp);
            return;
        }
        const size_t copy_bytes = (size_t)copy_px * bytespp;

        uint8_t *line = line_reserve(line_bytes);
        if(!line) {
            lv_display_flush_ready(disp);
            return;
        }

        for(int32_t ly = y1; ly <= y2; ly++) {
            if(fb->bpp == 32) {
                uint32_t *out = (uint32_t *)line;
                for(int32_t lx = 0; lx < w; lx++) {
                    const uint32_t p = g_pal32[color_p[lx]];
                    for(int k = 0; k < s; k++) *out++ = p;
                }
            } else if(fb->bpp == 24) {
                uint8_t *out = line;
                for(int32_t lx = 0; lx < w; lx++) {
                    const uint32_t p = g_pal32[color_p[lx]];
                    for(int k = 0; k < s; k++) {
                        *out++ = (uint8_t)(p & 0xFFu);
                        *out++ = (uint8_t)((p >> 8) & 0xFFu);
                        *out++ = (uint8_t)((p >> 16) & 0xFFu);
                    }
                }
            } else if(fb->bpp == 16) {
                uint16_t *out = (uint16_t *)line;
                for(int32_t lx = 0; lx < w; lx++) {
                    const uint16_t c = color_p[lx];
                    for(int k = 0; k < s; k++) *out++ = c;
                }
            } else {
                break;   // unsupported bpp
            }

            const int32_t fy0 = ly * s;
            for(int sy = 0; sy < s; sy++) {
                const int32_t fy = fy0 + sy;
                if(fy >= (int32_t)fb->height) break;
                uint8_t *dst = row_ptr(fb, fx, fy);
                if(!dst) break;
                if((size_t)(dst - fb->mem) + copy_bytes > fb->mem_len) break;
                memcpy(dst, line, copy_bytes);
            }
            color_p += w;
        }
        lv_display_flush_ready(disp);
        return;
    }

    // Fast path: framebuffer is RGB565 and LVGL is RGB565.
    if(fb->bpp == 16) {
        for(int32_t y = y1; y <= y2; y++) {
            uint8_t *dst = row_ptr(fb, x1, y);
            if(!dst) break;
            const size_t bytes = (size_t)w * 2u;
            if((size_t)(dst - fb->mem) + bytes > fb->mem_len) break;
            memcpy(dst, (const void *)color_p, bytes);
            color_p += w;
        }
        lv_display_flush_ready(disp);
        return;
    }

    // Common Android path: framebuffer is 32bpp (ARGB/XRGB), LVGL is RGB565.
    if(fb->bpp == 32) {
        for(int32_t y = y1; y <= y2; y++) {
            uint8_t *dst = row_ptr(fb, x1, y);
            if(!dst) break;
            const size_t bytes = (size_t)w * 4u;
            if((size_t)(dst - fb->mem) + bytes > fb->mem_len) break;
            uint32_t *dst32 = (uint32_t *)dst;
            for(int32_t x = 0; x < w; x++) {
                dst32[x] = g_pal32[color_p[x]];
            }
            color_p += w;
        }
        lv_display_flush_ready(disp);
        return;
    }

    // 24bpp: pack into 3 bytes per pixel in little-endian order.
    if(fb->bpp == 24) {
        for(int32_t y = y1; y <= y2; y++) {
            uint8_t *dst = row_ptr(fb, x1, y);
            if(!dst) break;
            const size_t bytes = (size_t)w * 3u;
            if((size_t)(dst - fb->mem) + bytes > fb->mem_len) break;
            for(int32_t x = 0; x < w; x++) {
                const uint32_t p = g_pal32[color_p[x]];
                // This assumes packed 24bpp in the lower 24 bits.
                dst[x * 3 + 0] = (uint8_t)(p & 0xFFu);
                dst[x * 3 + 1] = (uint8_t)((p >> 8) & 0xFFu);
                dst[x * 3 + 2] = (uint8_t)((p >> 16) & 0xFFu);
            }
            color_p += w;
        }
        lv_display_flush_ready(disp);
        return;
    }

    // Unsupported format: just mark flush complete.
    lv_display_flush_ready(disp);
}

static void flush_impl(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    // LVGL draws one refresh in several pieces. Present once, after the last.
    const bool last = lv_display_flush_is_last(disp);
    flush_pixels(disp, area, px_map);
    if(g_is_drm && last) prp_drm_present();
}

void prp_fbdev_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
#if defined(PRP_GUI_DIAG)
    if(g_probe_state < 0) probe_init();
    // If the previous flush was slow, check the core clock before starting the
    // next one: a collapsed core clock shows up in the ALU chain, a collapsed
    // memory path does not.
    if(g_probe_state == 1 && g_probe_prev_slow) {
        uint64_t alu = probe_alu(200000);
        if(alu > g_probe_alu_ref_us * 3u && probe_now_ms() - g_probe_last_ms >= 500u) {
            g_probe_last_ms = probe_now_ms();
            probe_dump("slowcpu", 0);
        }
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    flush_impl(disp, area, px_map);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    int64_t dus = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000 +
                  (int64_t)(t1.tv_nsec - t0.tv_nsec) / 1000;
    uint64_t us = dus > 0 ? (uint64_t)dus : 0;
    g_diag_flush_calls++;
    g_diag_flush_sum_us += us;
    if(us > g_diag_flush_max_us) g_diag_flush_max_us = us;
    if(area) {
        int32_t w = area->x2 - area->x1 + 1;
        int32_t h = area->y2 - area->y1 + 1;
        if(w > 0 && h > 0) {
            g_diag_flush_px += (uint64_t)w * (uint64_t)h *
                               (uint64_t)g_scale * (uint64_t)g_scale;
        }
        if(us > 20000) {
            fprintf(stderr,
                    "prp-fb: slow flush area=%d,%d-%d,%d w=%d h=%d scale=%d us=%llu\n",
                    (int)area->x1, (int)area->y1, (int)area->x2, (int)area->y2,
                    (int)w, (int)h, g_scale, (unsigned long long)us);
        }
    }
    if(g_probe_state == 1) {
        if(us > 20000) {
            g_probe_prev_slow = true;
            if(probe_now_ms() - g_probe_last_ms >= 500u) {
                g_probe_last_ms = probe_now_ms();
                probe_dump("slowflush", us);
            }
        } else {
            g_probe_prev_slow = false;
        }
    }
#elif defined(PRP_BENCH)
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    flush_impl(disp, area, px_map);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    int64_t dus = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000 +
                  (int64_t)(t1.tv_nsec - t0.tv_nsec) / 1000;
    uint64_t us = dus > 0 ? (uint64_t)dus : 0;
    g_stats.calls++;
    g_stats.us_total += us;
    if(us > g_stats.us_max) g_stats.us_max = us;
    if(area) {
        int32_t w = area->x2 - area->x1 + 1;
        int32_t h = area->y2 - area->y1 + 1;
        if(w > 0 && h > 0) {
            g_stats.pixels += (uint64_t)w * (uint64_t)h *
                              (uint64_t)g_scale * (uint64_t)g_scale;
        }
    }
#else
    flush_impl(disp, area, px_map);
#endif
}
