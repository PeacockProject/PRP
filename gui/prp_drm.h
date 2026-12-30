// DRM/KMS output for kernels that have no /dev/fb0.
//
// Gives prp_fbdev one full-screen 32bpp buffer in mapped memory, so everything
// above it draws the same way as on a framebuffer device. Unlike fb0, the panel
// may only refresh when told to: call prp_drm_present() after drawing.

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int fd;
    uint8_t *mem;
    uint32_t mem_len;
    uint32_t width;
    uint32_t height;
    uint32_t line_length; // bytes per line
} prp_drm_t;

// Open a card such as /dev/dri/card0 and light up its first connected display.
bool prp_drm_open(prp_drm_t *drm, const char *path);
// Show what has been drawn. Blocks until the kernel has taken the update.
bool prp_drm_present(void);
void prp_drm_close(prp_drm_t *drm);
// Print the display that prp_drm_open would use, without touching the screen.
bool prp_drm_print_info(const char *path);
