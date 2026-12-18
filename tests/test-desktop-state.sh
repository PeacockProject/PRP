#!/bin/sh
# Host-side tests for the prpd state-file parser used by the PRP GUI overlay.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
SRC="$PRP_ROOT/gui/prp_desktop_state.c"
TEST_SRC="$HERE/test-desktop-state.c"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-desktop-state-build.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

CC_BIN="${CC:-cc}"
"$CC_BIN" -std=c99 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 \
	"$SRC" "$TEST_SRC" -o "$TMP/test-desktop-state"
TMPDIR="$TMP" "$TMP/test-desktop-state"
