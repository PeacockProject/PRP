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
require_cmd pkg-config

load_config "$CFG"
mkdir -p "$OUT_DIR"

if ! pkg-config --exists sdl2; then
  die "SDL2 dev package missing. Install SDL2 headers/libs (pkg-config name: sdl2)."
fi

# LVGL 9 has the SDL driver in-tree; lv_drivers is no longer used.
LVGL_TAG="${LVGL_TAG:-v9.6.0}"
LVGL_URL="https://codeload.github.com/lvgl/lvgl/tar.gz/refs/tags/${LVGL_TAG}"

TOOLS_DIR="$OUT_DIR/tools"
SRC_DIR="$TOOLS_DIR/gui-src"
BUILD_DIR="$TOOLS_DIR/gui-build/host"
OUT_BIN_DIR="$TOOLS_DIR/gui-out/host"

mkdir -p "$SRC_DIR" "$BUILD_DIR" "$OUT_BIN_DIR"

LVGL_TARBALL="$SRC_DIR/lvgl-${LVGL_TAG}.tar.gz"
LVGL_DIR="$SRC_DIR/lvgl-${LVGL_TAG#v}"

if [[ ! -f "$LVGL_TARBALL" ]]; then
  echo "gui-host: downloading lvgl ${LVGL_TAG}"
  curl -L --fail -o "$LVGL_TARBALL" "$LVGL_URL"
fi
if [[ ! -d "$LVGL_DIR" ]]; then
  tar -xzf "$LVGL_TARBALL" -C "$SRC_DIR"
fi

OUT_BIN="$OUT_BIN_DIR/prp-gui-host"
if [[ -f "$OUT_BIN" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_gui_sdl.c" \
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
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/toml.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/toml.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/tweetnacl.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/tweetnacl.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_net_ui.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_net_ui.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_state.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_state.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_overlay.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_desktop_overlay.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_theme.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/lv_conf.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_logo.c" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/prp_logo.h" \
  && "$OUT_BIN" -nt "$PRP_ROOT/gui/lv_conf.h" \
  ]]; then
  echo "gui-host: using cached $OUT_BIN"
  ls -lh "$OUT_BIN"
  exit 0
fi

echo "gui-host: building PRP GUI simulator (SDL2)"

LVGL_ABS="$(cd "$LVGL_DIR" && pwd)"

# v9 include layout: public headers in include/, sources in src/, lv_conf.h in
# its own include root.
INC_ROOT="$BUILD_DIR/include"
rm -rf "$INC_ROOT"
mkdir -p "$INC_ROOT"
cp -a "$PRP_ROOT/gui/lv_conf.h" "$INC_ROOT/lv_conf.h"

SDL_HOR_RES="${PRP_GUI_SDL_HOR_RES:-540}"
SDL_VER_RES="${PRP_GUI_SDL_VER_RES:-960}"
SDL_ZOOM="${PRP_GUI_SDL_ZOOM:-1}"

mapfile -t LVGL_SRCS < <(find "$LVGL_DIR/src" -type f -name '*.c' | sort)
[[ "${#LVGL_SRCS[@]}" -gt 0 ]] || die "lvgl sources not found under $LVGL_DIR/src"

SRCS=(
  "${LVGL_SRCS[@]}"
  "$PRP_ROOT/gui/prp_logo.c"
  "$PRP_ROOT/gui/fonts/pk_serif_30.c"
  "$PRP_ROOT/gui/fonts/pk_serif_44.c"
  "$PRP_ROOT/gui/fonts/pk_mono_16.c"
  "$PRP_ROOT/gui/fonts/pk_mono_20.c"
  "$PRP_ROOT/gui/fonts/pk_mono_26.c"
  "$PRP_ROOT/gui/prp_ui.c"
  "$PRP_ROOT/gui/prp_flavor_ui.c"
  # The blueprint engine: the wizard fetches its flavor list from the genmirror blueprint index
  # (bp_fetch_flavors), so the host sim needs these too or it fails to link. Mirrors build-gui.sh.
  "$PRP_ROOT/gui/blueprint.c"
  "$PRP_ROOT/gui/toml.c"
  "$PRP_ROOT/gui/bp_verify.c"
  "$PRP_ROOT/gui/tweetnacl.c"
  "$PRP_ROOT/gui/prp_wizard.c"
  "$PRP_ROOT/gui/prp_net_ui.c"
  "$PRP_ROOT/gui/prp_desktop_state.c"
  "$PRP_ROOT/gui/prp_desktop_overlay.c"
  "$PRP_ROOT/gui/prp_gui_sdl.c"
)

INCS=(
  "-I$INC_ROOT"
  "-I$LVGL_ABS/include"
  "-I$LVGL_ABS/src"
)

# SDL2 flags from the host system.
SDL_CFLAGS="$(pkg-config --cflags sdl2)"
SDL_LIBS="$(pkg-config --libs sdl2)"

# Extra defines for benchmark/stress builds, e.g.
#   HOST_GUI_DEFS='-DLV_USE_OS=LV_OS_PTHREAD -DLV_DRAW_SW_DRAW_UNIT_CNT=2'
HOST_GUI_DEFS="${HOST_GUI_DEFS:-}"

zig cc ${HOST_GUI_OPT:--O2} -std=c99 -D_GNU_SOURCE \
  -DLV_CONF_INCLUDE_SIMPLE=1 \
  -DLV_USE_SDL=1 \
  -DSDL_HOR_RES="$SDL_HOR_RES" -DSDL_VER_RES="$SDL_VER_RES" -DSDL_ZOOM="$SDL_ZOOM" \
  $HOST_GUI_DEFS \
  "${INCS[@]}" \
  $SDL_CFLAGS \
  "${SRCS[@]}" \
  -lm -lpthread \
  $SDL_LIBS \
  -o "$OUT_BIN"

echo "gui-host: built $OUT_BIN"
ls -lh "$OUT_BIN"
