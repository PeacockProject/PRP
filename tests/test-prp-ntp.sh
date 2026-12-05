#!/bin/sh
# Host-side tests for prp-ntp. A fake busybox supplies date/flock/timeout, so
# these never touch the network or the real clock.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
BIN="$PRP_ROOT/initramfs/rootfs/usr/bin/prp-ntp"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-ntp-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

pass=0
fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); printf 'FAIL: %s\n' "$*" >&2; }

expect_eq() {
	what=$1 want=$2 got=$3
	if [ "$want" = "$got" ]; then ok; else bad "$what: want [$want], got [$got]"; fi
}

cat > "$TMP/busybox" <<'EOF'
#!/bin/sh
cmd=${1:-}
[ $# -gt 0 ] && shift
case "$cmd" in
	date) cat "$FAKE_EPOCH_FILE" 2>/dev/null || echo 0 ;;
	flock) exit 0 ;;
	timeout)
		secs=$1 bin=$2
		shift 2
		[ -e /proc/self/fd/9 ] && echo fd9-leak >>"$FAKE_CALL_FILE"
		printf '%s|%s\n' "$secs" "$*" >>"$FAKE_CALL_FILE"
		if [ "${FAKE_NTP_FAIL_FIRST:-0}" = 1 ] && [ ! -f "$FAKE_CALL_FILE.first" ]; then
			: >"$FAKE_CALL_FILE.first"
			exit 1
		fi
		if [ "${FAKE_NTP_OK:-1}" = 1 ]; then
			printf '%s\n' "${FAKE_EPOCH:-1800000000}" >"$FAKE_EPOCH_FILE"
			exit 0
		fi
		exit 1
		;;
	*) exit 1 ;;
esac
EOF
chmod +x "$TMP/busybox"

EPOCH="$TMP/epoch"
CALLS="$TMP/calls"
printf '0\n' >"$EPOCH"
: >"$CALLS"

# Run prp-ntp with the fake busybox and a private lock/config path.
run_ntp() {
	env PRP_BUSYBOX="$TMP/busybox" PRP_NTP_CONF="${NTP_CONF:-/dev/null}" \
		PRP_NTP_LOCK="$TMP/lock" FAKE_EPOCH_FILE="$EPOCH" \
		FAKE_CALL_FILE="$CALLS" "$BIN" "$@"
}

# ---- disabled by the feature flag -------------------------------------------
out=$(PRP_NTP_ENABLE=0 run_ntp sync)
expect_eq "disabled sync output" "disabled" "$out"
[ ! -s "$CALLS" ] && ok || bad "disabled sync still queried NTP"

out=$(run_ntp sync --no-ntp)
expect_eq "--no-ntp output" "disabled" "$out"

# ---- already-valid clock is not queried -------------------------------------
printf '1800000000\n' >"$EPOCH"
out=$(run_ntp sync)
expect_eq "valid sync output" "valid 1800000000" "$out"
[ ! -s "$CALLS" ] && ok || bad "valid clock still queried NTP"

# ---- invalid clock: names first, then anycast fallback ----------------------
printf '0\n' >"$EPOCH"
: >"$CALLS"
out=$(run_ntp sync --server ntp.example --timeout 3)
expect_eq "synced output" "synced 1800000000" "$out"
expect_eq "clock file updated" "1800000000" "$(cat "$EPOCH")"
grep -q -- '3|ntpd -n -q -p pool.ntp.org -p time.cloudflare.com -p ntp.example' "$CALLS" \
	&& ok || bad "primary server list not passed to ntpd"
grep -q -- 'ntpd -n -q' "$CALLS" && ok || bad "ntpd not run in foreground (-n)"
! grep -q 'fd9-leak' "$CALLS" && ok || bad "ntpd inherited the lock fd"

# First query fails -> the fallback list is tried.
printf '0\n' >"$EPOCH"
: >"$CALLS"
rm -f "$CALLS.first"
out=$(FAKE_NTP_FAIL_FIRST=1 run_ntp sync)
expect_eq "fallback synced output" "synced 1800000000" "$out"
grep -q -- 'ntpd -n -q -p 162.159.200.1 -p 216.239.35.0' "$CALLS" \
	&& ok || bad "fallback server list not passed to ntpd"

# ---- failure is reported, and does not invent a clock ----------------------
printf '0\n' >"$EPOCH"
: >"$CALLS"
out=$(FAKE_NTP_OK=0 run_ntp sync) && rc=0 || rc=$?
expect_eq "failed output" "failed" "$out"
expect_eq "failed exit code" "1" "$rc"
expect_eq "failed clock remains invalid" "0" "$(cat "$EPOCH")"

# ---- status -----------------------------------------------------------------
out=$(run_ntp status)
expect_eq "status invalid" "state=enabled
clock=invalid" "$out"

out=$(PRP_NTP_ENABLE=0 run_ntp status)
expect_eq "status disabled" "state=disabled
clock=invalid" "$out"

# ---- config file is the default; environment wins --------------------------
CONF="$TMP/ntp.conf"
printf ': "${PRP_NTP_ENABLE:=0}"\n' >"$CONF"
out=$(NTP_CONF="$CONF" run_ntp sync)
expect_eq "config disables sync" "disabled" "$out"

printf '1800000000\n' >"$EPOCH"
out=$(NTP_CONF="$CONF" PRP_NTP_ENABLE=1 run_ntp sync)
expect_eq "environment overrides config" "valid 1800000000" "$out"

printf '\nprp-ntp tests: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
