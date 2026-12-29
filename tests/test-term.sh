#!/bin/sh
# Build and run the terminal tests on this machine, with memory checks.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-term-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
"${CC:-cc}" -std=c99 -D_GNU_SOURCE -g -O1 -Wall -Wextra -fsanitize=address,undefined \
	-fno-sanitize-recover=all -o "$TMP/t" "$HERE/test-term.c" "$HERE/../gui/prp_term.c"
"$TMP/t"
