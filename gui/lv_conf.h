/* LVGL 9.6 config for the PRP recovery GUI and peacock-oobe (fbdev + evdev).
 *
 * PRP/gui/lv_conf.h and peacock-ports/base/peacock-oobe/lv_conf.h MUST stay
 * byte-identical: both build the same UI code for the same panels.
 *
 * Host simulator builds copy this file and add -DLV_USE_SDL=1 plus
 * -DLV_USE_OS=... / -DLV_DRAW_SW_DRAW_UNIT_CNT=... for benchmark runs.
 */
#ifndef LV_CONF_H
#define LV_CONF_H

/* RGB565 everywhere: matches prp_fbdev and keeps the draw buffers small.
 * (v9 replaced LV_COLOR_DEPTH with LV_COLOR_FORMAT_DEFAULT.) */
#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_RGB565

/* Built-in allocator with a real pool. This is a phone/host recovery GUI, not
 * an MCU: the default 64KB heap cannot hold full-screen gradients + a QR canvas
 * + the on-screen keyboard at once. The pool lives in .bss, so it does not
 * grow the on-disk binary. */
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (8U * 1024U * 1024U)

#define LV_USE_LOG 0

/* Fonts: keep small to reduce binary size. */
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_32 1
#define LV_FONT_DEFAULT &lv_font_montserrat_24

/* Widgets used by the recovery/OOBE UI. */
#define LV_USE_LABEL 1
#define LV_USE_BUTTON 1
#define LV_USE_IMAGE 1
#define LV_USE_TILEVIEW 1
#define LV_USE_QRCODE 1
#define LV_USE_CANVAS 1          /* lv_qrcode is an lv_canvas */
#define LV_USE_BAR 1
#define LV_USE_SLIDER 0
#define LV_USE_TEXTAREA 1
#define LV_USE_DROPDOWN 1
#define LV_USE_BUTTONMATRIX 1

/* Installer wizard on-screen input. */
#define LV_USE_KEYBOARD 1
#define LV_USE_SPINBOX 0

/* Dark default theme so stock widgets (dropdown/textarea/keyboard) match. */
#define LV_THEME_DEFAULT_DARK 1

/* Rendering: single-threaded by default (parity with v8). Benchmark builds
 * pass -DLV_USE_OS=LV_OS_PTHREAD and optionally -DLV_DRAW_SW_DRAW_UNIT_CNT=N.
 * v9 only defines the draw-unit knobs when an OS layer is enabled. */
#ifndef LV_USE_OS
#define LV_USE_OS LV_OS_NONE
#endif

#if LV_USE_OS != LV_OS_NONE
#ifndef LV_DRAW_SW_DRAW_UNIT_CNT
#define LV_DRAW_SW_DRAW_UNIT_CNT 2
#endif
#ifndef LV_DRAW_THREAD_STACK_SIZE
#define LV_DRAW_THREAD_STACK_SIZE (32U * 1024U)
#endif
#endif

/* NEON software blend on aarch64 (both shipping phones). armv7 stays on the
 * portable C paths until its -mfpu/-mfloat-abi flags are proven. */
#ifndef LV_USE_DRAW_SW_ASM
#if defined(__aarch64__) && defined(__ARM_NEON)
#define LV_USE_DRAW_SW_ASM LV_DRAW_SW_ASM_NEON
#else
#define LV_USE_DRAW_SW_ASM LV_DRAW_SW_ASM_NONE
#endif
#endif

/* Input: v9 in-tree evdev for device builds. SDL is host-only and enabled by
 * the host build scripts with -DLV_USE_SDL=1. */
#ifndef LV_USE_SDL
#define LV_USE_SDL 0
#endif
#if LV_USE_SDL
#define LV_SDL_INCLUDE_PATH "SDL2/SDL.h"
#define LV_SDL_RENDER_MODE LV_DISPLAY_RENDER_MODE_DIRECT
#define LV_SDL_BUF_COUNT 1
#define LV_SDL_ACCELERATED 1
#define LV_SDL_FULLSCREEN 0
#define LV_SDL_DIRECT_EXIT 1
#endif

#define LV_USE_EVDEV 1
#define LV_USE_LINUX_FBDEV 0       /* custom prp_fbdev flush + integer upscaler */

/* Optional benchmark instrumentation (off for shipping builds). Pass
 * -DLV_USE_SYSMON=1 -DLV_USE_PERF_MONITOR=1 to enable. */
#ifndef LV_USE_SYSMON
#define LV_USE_SYSMON 0
#endif
#ifndef LV_USE_PERF_MONITOR
#define LV_USE_PERF_MONITOR 0
#endif

#endif /* LV_CONF_H */
