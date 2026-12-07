#!/bin/sh
# Host-side regression test for prp_run_protocol.
#
# prp-install runs `peacock-oobe --apply` for the flavor base, and the OOBE
# speaks the SAME STEP/PROGRESS/LOG/DONE/ERROR protocol as the installer. If a
# nested DONE reaches the GUI raw, the wizard treats the whole install as done,
# closes the pipe, and prp-install dies on its next write (historically before
# step 4c, leaving an unbootable half-install). The translator must log every
# nested line, rescale only PROGRESS, and propagate the child's exit status.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
LIB="$PRP_ROOT/initramfs/rootfs/usr/lib/prp/flavor-glue.sh"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-protocol-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

pass=0
fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); printf 'FAIL: %s\n' "$*" >&2; }

expect_eq() {
	what=$1 want=$2 got=$3
	if [ "$want" = "$got" ]; then ok; else bad "$what: want [$want], got [$got]"; fi
}

expect_no_line() {
	what=$1 needle=$2 text=$3
	if printf '%s\n' "$text" | grep -qx "$needle"; then
		bad "$what: raw protocol line survived: $needle"
	else
		ok
	fi
}

# The library uses the caller's protocol helpers.
log() { printf 'LOG %s\n' "$*"; }
progress() { printf 'PROGRESS %s\n' "$1"; }
# shellcheck source=/dev/null
. "$LIB"

# ---- success: nested STEP/LOG/DONE are logged, PROGRESS is rescaled -----------
cat > "$TMP/oobe-ok" <<'EOF'
#!/bin/sh
printf 'STEP Extract base\n'
printf 'PROGRESS 70\n'
printf 'LOG unpacking\n'
printf 'DONE\n'
exit 0
EOF
chmod 755 "$TMP/oobe-ok"

out=$(prp_run_protocol flavor 50 66 -- "$TMP/oobe-ok")
expect_eq "success status" "0" "$?"
expect_eq "all child lines translated, progress rescaled" \
	"LOG flavor: STEP Extract base
PROGRESS 61
LOG flavor: LOG unpacking
LOG flavor: DONE" "$out"
expect_no_line "child DONE does not leak" "DONE" "$out"

# ---- failure: the child's ERROR is logged and its status is propagated -------
cat > "$TMP/oobe-fail" <<'EOF'
#!/bin/sh
printf 'PROGRESS 10\n'
printf 'ERROR stage extract failed\n'
exit 3
EOF
chmod 755 "$TMP/oobe-fail"

rc=0
out=$(prp_run_protocol flavor 50 66 -- "$TMP/oobe-fail") || rc=$?
expect_eq "failure status is propagated" "3" "$rc"
expect_eq "child ERROR is logged" \
	"PROGRESS 51
LOG flavor: ERROR stage extract failed" "$out"
expect_no_line "child ERROR does not leak" "ERROR stage extract failed" "$out"

# ---- progress sanitising: clamp high, treat malformed/negative as 0 ----------
cat > "$TMP/oobe-progress" <<'EOF'
#!/bin/sh
printf 'PROGRESS 150\n'
printf 'PROGRESS nope\n'
printf 'PROGRESS -5\n'
exit 0
EOF
chmod 755 "$TMP/oobe-progress"

out=$(prp_run_protocol x 20 80 -- "$TMP/oobe-progress")
expect_eq "progress clamped and sanitised" \
	"PROGRESS 80
PROGRESS 20
PROGRESS 20" "$out"

printf '\nprp-protocol tests: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
