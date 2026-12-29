#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
source "$SCRIPT_DIR/common.sh"

[[ $# -eq 2 ]] || die "usage: $0 <config.env> <out_dir>"
CFG="$1"
OUT_DIR="$2"

require_cmd curl
require_cmd tar
require_cmd zig
require_cmd find

load_config "$CFG"
mkdir -p "$OUT_DIR"

# LVGL 9 has the evdev + SDL drivers in-tree; lv_drivers is no longer used.
LVGL_TAG="${LVGL_TAG:-v9.6.0}"
LVGL_URL="https://codeload.github.com/lvgl/lvgl/tar.gz/refs/tags/${LVGL_TAG}"

TOOLS_DIR="$OUT_DIR/tools"
SRC_DIR="$TOOLS_DIR/gui-src"
BUILD_DIR="$TOOLS_DIR/gui-build/${TARGET_ARCH}"
OUT_BIN_DIR="$TOOLS_DIR/gui-out/${TARGET_ARCH}"

mkdir -p "$SRC_DIR" "$BUILD_DIR" "$OUT_BIN_DIR"

LVGL_TARBALL="$SRC_DIR/lvgl-${LVGL_TAG}.tar.gz"
LVGL_DIR="$SRC_DIR/lvgl-${LVGL_TAG#v}"

if [[ ! -f "$LVGL_TARBALL" ]]; then
  echo "gui: downloading lvgl ${LVGL_TAG}"
  curl -L --fail -o "$LVGL_TARBALL" "$LVGL_URL"
fi
if [[ ! -d "$LVGL_DIR" ]]; then
  tar -xzf "$LVGL_TARBALL" -C "$SRC_DIR"
fi

OUT_BIN="$OUT_BIN_DIR/prp-gui"
if [[ -f "$OUT_BIN" \
  && "$OUT_BIN" -nt "$SCRIPT_DIR/build-gui.sh" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_gui.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_ui.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_ui.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_flavor_ui.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_flavor_ui.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_wizard.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_wizard.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/blueprint.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/blueprint.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/bp_verify.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/bp_verify.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_net_ui.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_net_ui.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_state.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_state.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_overlay.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_overlay.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_theme.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_fbdev.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_fbdev.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_drm.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_drm.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_term.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_term.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_term_ui.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_term_ui.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_logo.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_logo.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/lv_conf.h" \
  ]]; then
  echo "gui: using cached $OUT_BIN"
  ls -lh "$OUT_BIN"
  exit 0
fi

echo "gui: building prp-gui (static ${TARGET_ARCH} ${ZIG_TARGET})"

# Canonicalize for the include paths.
LVGL_ABS="$(cd "$LVGL_DIR" && pwd)"

# v9 keeps public headers in include/ and sources in src/. Put lv_conf.h in its
# own include root so LV_CONF_INCLUDE_SIMPLE finds it before any system copy.
INC_ROOT="$BUILD_DIR/include"
rm -rf "$INC_ROOT"
mkdir -p "$INC_ROOT"
cp -a "$PRP_ROOT/gui/lv_conf.h" "$INC_ROOT/lv_conf.h"

# Read the source list via a temp file rather than process substitution
# (`< <(...)`): process substitution needs /dev/fd, which isn't present in the
# Peacock build chroot, so it fails with "/dev/fd/NN: No such file or directory".
_lvgl_src_list="$(mktemp)"
find "$LVGL_DIR/src" -type f -name '*.c' | sort > "$_lvgl_src_list"
mapfile -t LVGL_SRCS < "$_lvgl_src_list"
rm -f "$_lvgl_src_list"
[[ "${#LVGL_SRCS[@]}" -gt 0 ]] || die "lvgl sources not found under $LVGL_DIR/src"

SRCS=(
  "${LVGL_SRCS[@]}"
  "$PRP_ROOT/gui/prp_fbdev.c"
  "$PRP_ROOT/gui/prp_drm.c"
  "$PRP_ROOT/gui/prp_logo.c"
  "$PRP_ROOT/gui/fonts/pk_serif_30.c"
  "$PRP_ROOT/gui/fonts/pk_serif_44.c"
  "$PRP_ROOT/gui/fonts/pk_mono_16.c"
  "$PRP_ROOT/gui/fonts/pk_mono_20.c"
  "$PRP_ROOT/gui/fonts/pk_mono_26.c"
  "$PRP_ROOT/gui/prp_ui.c"
  "$PRP_ROOT/gui/prp_flavor_ui.c"
  "$PRP_ROOT/gui/blueprint.c"
  "$PRP_ROOT/gui/toml.c"
  "$PRP_ROOT/gui/bp_verify.c"
  "$PRP_ROOT/gui/tweetnacl.c"
  "$PRP_ROOT/gui/prp_wizard.c"
  "$PRP_ROOT/gui/prp_net_ui.c"
  "$PRP_ROOT/gui/prp_term.c"
  "$PRP_ROOT/gui/prp_term_ui.c"
  "$PRP_ROOT/gui/prp_desktop_state.c"
  "$PRP_ROOT/gui/prp_desktop_overlay.c"
  "$PRP_ROOT/gui/prp_gui.c"
)

INCS=(
  "-I$INC_ROOT"
  "-I$LVGL_ABS/include"
  "-I$LVGL_ABS/src"
)

# Extra defines for benchmark builds, e.g.
#   GUI_DEFS='-DLV_USE_OS=LV_OS_PTHREAD -DLV_DRAW_SW_DRAW_UNIT_CNT=2'
GUI_DEFS="${GUI_DEFS:-}"

zig cc -target "$ZIG_TARGET" -static -Os -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -std=c99 -D_GNU_SOURCE \
  -DLV_CONF_INCLUDE_SIMPLE=1 \
  $GUI_DEFS \
  "${INCS[@]}" \
  "${SRCS[@]}" \
  -lm -lpthread \
  -o "$OUT_BIN"

if command -v llvm-strip >/dev/null 2>&1; then
  llvm-strip "$OUT_BIN" 2>/dev/null || true
elif command -v strip >/dev/null 2>&1; then
  strip "$OUT_BIN" 2>/dev/null || true
fi

echo "gui: built $OUT_BIN"
ls -lh "$OUT_BIN"
