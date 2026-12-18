#!/bin/sh
# Host-side regression tests for prp-install's lock guard and desktop ask
# channel (install-ask.sh).
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
BIN="$PRP_ROOT/initramfs/rootfs/usr/bin/prp-install"
LIBDIR="$PRP_ROOT/initramfs/rootfs/usr/lib/prp"
LIB="$LIBDIR/install-ask.sh"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-install-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

pass=0
fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); printf 'FAIL: %s\n' "$*" >&2; }

expect_eq() {
	what=$1 want=$2 got=$3
	if [ "$want" = "$got" ]; then ok; else bad "$what: want [$want], got [$got]"; fi
}

expect_contains() {
	what=$1 needle=$2 text=$3
	case "$text" in
		*"$needle"*) ok ;;
		*) bad "$what: missing [$needle] in: $text" ;;
	esac
}

# --- dry-run end-to-end -------------------------------------------------------
LOCK="$TMP/dry-run.lock"
out=$(PRP_LIB_DIR="$LIBDIR" PRP_INSTALL_LOCK="$LOCK" \
	sh "$BIN" --dry-run --flavor arch --disk fake 2>&1) && rc=0 || rc=$?
expect_eq "dry-run exits 0" "0" "$rc"
expect_contains "dry-run reaches DONE" "DONE" "$out"
expect_contains "dry-run emits STEP 1" "STEP 1 6" "$out"
expect_contains "dry-run installs base package" "installing peacock-base" "$out"

# --- step 1 network gate: forwarded proxy vs offline refusal ------------------
GATEBIN="$TMP/gatebin"; mkdir -p "$GATEBIN"
cat > "$GATEBIN/prp-net" <<'GATEBINEOF'
#!/bin/sh
[ "$1" = "status" ] && echo disconnected
GATEBINEOF
chmod 755 "$GATEBIN/prp-net"

out=$(PATH="$GATEBIN:$PATH" PRP_LIB_DIR="$LIBDIR" PRP_INSTALL_LOCK="$TMP/gate1.lock" \
	http_proxy="http://127.0.0.1:18080" https_proxy="http://127.0.0.1:18080" \
	sh "$BIN" --flavor arch --disk fake 2>&1) && rc=0 || rc=$?
expect_contains "proxy path passes step 1 gate" \
	"LOG no on-device network; using desktop forwarded internet" "$out"
case "$out" in *"No network. Connect to Wi-Fi first"*) bad "proxy path still refused offline" ;; *) ok ;; esac
expect_contains "proxy path reaches package step" "feather (ftr) missing" "$out"

out=$(PATH="$GATEBIN:$PATH" PRP_LIB_DIR="$LIBDIR" PRP_INSTALL_LOCK="$TMP/gate2.lock" \
	env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
	sh "$BIN" --flavor arch --disk fake 2>&1) && rc=0 || rc=$?
expect_eq "offline path fails step 1" "1" "$rc"
expect_contains "offline path reports no network" "ERROR No network. Connect to Wi-Fi first, then retry." "$out"

# --- install lock contention ---------------------------------------------------
out=$(flock "$LOCK" sh -c '
	PRP_LIB_DIR="$1" PRP_INSTALL_LOCK="$2" sh "$3" --dry-run --flavor arch --disk fake 2>&1
' sh "$LIBDIR" "$LOCK" "$BIN") && rc=0 || rc=$?
expect_eq "contended lock exits non-zero" "1" "$rc"
expect_contains "contended lock reports ERROR" "ERROR Another installation is already running." "$out"

# --- helper library -----------------------------------------------------------
# run_lib <reply-file> <ask-file> <snippet>: source the lib with fd3/fd4 wired.
run_lib() {
	reply="$1"; ask="$2"; snippet="$3"
	SNIPPET="$snippet" ASK_FILE="$ask" REPLY_FILE="$reply" LIB="$LIB" \
		PDIR="$PDIR" TMPD="$TMP" sh -c '
		log() { printf "LOG %s\n" "$*"; }
		fail() { printf "ERROR %s\n" "$*"; exit 1; }
		. "$LIB"
		PRP_ASK_ENABLED=1
		exec 3< "$REPLY_FILE"
		exec 4> "$ASK_FILE"
		eval "$SNIPPET"
	' 2>&1
}

# Package directory construction: order.txt wins; glob fallback; emptiness.
PDIR="$TMP/pkgs"; mkdir -p "$PDIR"
: > "$PDIR/peacock-base-1.0.0-aarch64.feather"
: > "$PDIR/device-daisy-1.0.0-aarch64.feather"
out=$(run_lib /dev/null "$TMP/ask0" 'local_pkg_archives "$PDIR"') || out="FAILED"
expect_eq "glob pkg archives" "$PDIR/device-daisy-1.0.0-aarch64.feather
$PDIR/peacock-base-1.0.0-aarch64.feather" "$out"
printf 'peacock-base-1.0.0-aarch64.feather\n../escape.feather\n' > "$PDIR/order.txt"
out=$(run_lib /dev/null "$TMP/ask0" 'local_pkg_archives "$PDIR"') || out="FAILED"
expect_eq "order.txt pkg archives" "$PDIR/peacock-base-1.0.0-aarch64.feather" "$out"
rm -f "$PDIR/order.txt"
out=$(run_lib /dev/null "$TMP/ask0" 'local_packages_valid "$PDIR" && echo VALID')
expect_eq "local_packages_valid true" "VALID" "$out"
out=$(run_lib /dev/null "$TMP/ask0" 'local_packages_valid "$TMPD/empty-dir" || echo INVALID')
expect_eq "local_packages_valid false" "INVALID" "$out"

# ask_request writes ASK to real stdout (fd4) and returns OK value.
printf 'OK %s\n' "$PDIR" > "$TMP/replies"
out=$(run_lib "$TMP/replies" "$TMP/ask1" \
	'BASE_PKGS="peacock-base device-daisy"; if request_forwarded_packages; then rc=0; else rc=1; fi; printf "RC=%s DIR=%s\n" "$rc" "$PRP_LOCAL_PKG_DIR"')
out4=$(cat "$TMP/ask1")
expect_eq "packages request is sent on protocol fd" "ASK packages peacock-base device-daisy" "$out4"
expect_contains "request_forwarded_packages sets local dir" "RC=0 DIR=$PDIR" "$out"
expect_contains "request_forwarded_packages logs forwarded set" "LOG using forwarded package set from desktop: $PDIR" "$out"

# ask_request clock has no trailing payload and NO refuses cleanly.
printf 'NO\n' > "$TMP/replies"
out=$(run_lib "$TMP/replies" "$TMP/ask2" \
	'if ask_request clock ""; then echo ACCEPTED; else echo REFUSED; fi')
expect_eq "clock ASK has no trailing space" "ASK clock" "$(cat "$TMP/ask2")"
expect_contains "NO reply is refused" "REFUSED" "$out"

printf 'OK mirror\n' > "$TMP/replies"
out=$(run_lib "$TMP/replies" "$TMP/ask3" \
	'BASE_PKGS="peacock-base"; if request_forwarded_packages; then echo LOCAL; else echo MIRROR; fi')
expect_contains "mirror reply falls back" "MIRROR" "$out"
expect_contains "mirror reply is not a warning" "desktop did not supply packages; falling back to the mirror" "$out"

# prp_install_ask_init keeps ASK lines out of the command-substitution capture.
printf 'OK /from/desktop\n' > "$TMP/replies"
out=$(sh -c '
	LIB="$1"; REPLY="$2"; INIT="$3"
	log() { :; }
	. "$LIB"
	PRP_INSTALL_ASK=1
	prp_install_ask_init
	exec 3< "$REPLY"
	val="$(ask_request packages "a b")"
	printf "VAL=%s\n" "$val" >&2
' sh "$LIB" "$TMP/replies" 1 2>"$TMP/init.err")
expect_eq "ASK goes to fd4 not the capture pipe" "ASK packages a b" "$out"
expect_contains "ask_request still returns OK value" "VAL=/from/desktop" "$(cat "$TMP/init.err")"

# sync_clock asks the desktop once when NTP fails; a second call does not re-ask.
STUB="$TMP/bin"; mkdir -p "$STUB"
cat > "$STUB/prp-ntp" <<'STUBEOF'
#!/bin/sh
case "$1" in
	status) printf 'clock=invalid epoch=0\n' ;;
	sync) printf 'failed\n' ;;
esac
STUBEOF
chmod 755 "$STUB/prp-ntp"
printf 'OK 1700000000\n' > "$TMP/replies"
out=$(PATH="$STUB:$PATH" run_lib "$TMP/replies" "$TMP/askclock" \
	'sync_clock; sync_clock; echo DONE')
expect_eq "clock ASK sent once" "ASK clock" "$(cat "$TMP/askclock")"
expect_contains "clock synced from desktop logs value" "LOG clock synced from desktop (1700000000)" "$out"
expect_contains "sync_clock completes" "DONE" "$out"

# download failure wording adds desktop forwarding context only when active.
out=$(run_lib /dev/null "$TMP/ask-noproxy" \
	'unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY; prp_download_fail "download broke"') && rc=0 || rc=$?
expect_eq "download fail without proxy exits 1" "1" "$rc"
expect_contains "download fail without proxy message" "ERROR download broke" "$out"
case "$out" in *"desktop internet forwarding"*) bad "no proxy hint without proxy env" ;; *) ok ;; esac

out=$(run_lib /dev/null "$TMP/ask-proxy" \
	'http_proxy="http://127.0.0.1:18080"; unset https_proxy HTTP_PROXY HTTPS_PROXY; prp_download_fail "download broke"') && rc=0 || rc=$?
expect_eq "download fail with proxy exits 1" "1" "$rc"
expect_contains "download fail with proxy keeps base message" "ERROR download broke" "$out"
expect_contains "download fail with proxy adds forwarding hint" \
	"desktop internet forwarding was active; if the USB cable disconnected, reconnect and retry" "$out"

printf '\nprp-install tests: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
