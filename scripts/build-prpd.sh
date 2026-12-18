#!/usr/bin/env bash
# build-prpd.sh — build the prpd recovery agent.
#
# Mirrors build-gui.sh: normally produces a static target binary at
#   $OUT_DIR/tools/prpd-out/<arch>/prpd
# Set PRPD_HOST=1 to build a host binary with the local C compiler instead
# (used by host tests / simulator tooling).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
source "$SCRIPT_DIR/common.sh"

[[ $# -eq 2 ]] || die "usage: $0 <config.env> <out_dir>"
CFG="$1"
OUT_DIR="$2"

require_cmd find
load_config "$CFG"
mkdir -p "$OUT_DIR"

TOOLS_DIR="$OUT_DIR/tools"
OUT_BIN_DIR="$TOOLS_DIR/prpd-out/${TARGET_ARCH}"
OUT_BIN="$OUT_BIN_DIR/prpd"
mkdir -p "$OUT_BIN_DIR"

mapfile -t SRCS < <(find "$PRP_ROOT/prpd" -maxdepth 1 -type f -name '*.c' | sort)
mapfile -t HDRS < <(find "$PRP_ROOT/prpd" -maxdepth 1 -type f -name '*.h' | sort)
[[ "${#SRCS[@]}" -gt 0 ]] || die "prpd sources not found under $PRP_ROOT/prpd"

if [[ -f "$OUT_BIN" && "$OUT_BIN" -nt "$SCRIPT_DIR/build-prpd.sh" ]]; then
  cached=1
  for f in "${SRCS[@]}" "${HDRS[@]}"; do
    if [[ "$f" -nt "$OUT_BIN" ]]; then cached=0; break; fi
  done
  if [[ "$cached" = 1 ]]; then
    echo "prpd: using cached $OUT_BIN"
    ls -lh "$OUT_BIN"
    exit 0
  fi
fi

if [[ "${PRPD_HOST:-0}" = "1" ]]; then
  CC_BIN="${CC:-cc}"
  echo "prpd: building host binary with $CC_BIN"
  "$CC_BIN" -std=c99 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter -O2 \
    -o "$OUT_BIN" "${SRCS[@]}"
else
  require_cmd zig
  echo "prpd: building static ${TARGET_ARCH} (${ZIG_TARGET})"
  zig cc -target "$ZIG_TARGET" -static -Os -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -std=c99 -D_GNU_SOURCE -Wall -Wextra \
    -Wno-unused-parameter \
    "${SRCS[@]}" -o "$OUT_BIN"
  if command -v llvm-strip >/dev/null 2>&1; then
    llvm-strip "$OUT_BIN" 2>/dev/null || true
  elif command -v strip >/dev/null 2>&1; then
    strip "$OUT_BIN" 2>/dev/null || true
  fi
fi

echo "prpd: built $OUT_BIN"
ls -lh "$OUT_BIN"
