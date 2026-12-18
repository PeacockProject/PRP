#!/bin/sh
# Host-side tests for prpd. Compiles the agent with the host C compiler and
# drives it through tests/test-prpd.py using fake PRP tools.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
CC=${CC:-cc}

if ! command -v python3 >/dev/null 2>&1; then
	echo "SKIP: python3 not available for test-prpd.py" >&2
	exit 0
fi

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prpd-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

"$CC" -std=c99 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter -O2 \
	-o "$TMP/prpd" "$PRP_ROOT"/prpd/*.c

PRPD_BIN="$TMP/prpd" TMPDIR="$TMP" python3 "$HERE/test-prpd.py" "$@"
