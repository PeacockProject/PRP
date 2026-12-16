#!/bin/sh
# Host-side tests for prp-net scan metadata and per-SSID strongest dedupe.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
BIN="$PRP_ROOT/initramfs/rootfs/usr/bin/prp-net"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-net-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

pass=0
fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); printf 'FAIL: %s\n' "$*" >&2; }

expect_eq() {
	what=$1 want=$2 got=$3
	if [ "$want" = "$got" ]; then ok; else bad "$what: want [$want], got [$got]"; fi
}

STUB="$TMP/bin"
mkdir -p "$STUB"
cat > "$STUB/wpa_cli" <<'EOF'
#!/bin/sh
case "$3" in
	scan) exit 0 ;;
	scan_results) cat "$WPA_SCAN_FIXTURE" ;;
	status) printf 'wpa_state=DISCONNECTED\n' ;;
	*) exit 0 ;;
esac
EOF
cat > "$STUB/sleep" <<'EOF'
#!/bin/sh
exit 0
EOF
cat > "$STUB/ip" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod 755 "$STUB/wpa_cli" "$STUB/sleep" "$STUB/ip"

TAB=$(printf '\t')
FIXTURE="$TMP/scan_results.txt"
printf '%s\n' \
	'bssid / frequency / signal level / flags / ssid' \
	"00:11:22:33:44:55${TAB}2412${TAB}-52${TAB}[WPA2-PSK-CCMP][ESS]${TAB}PeacockNet" \
	"00:11:22:33:44:66${TAB}5180${TAB}-61${TAB}[WPA3-SAE-CCMP][ESS]${TAB}Home Wi-Fi 5G" \
	"00:11:22:33:44:77${TAB}2437${TAB}-74${TAB}[ESS]${TAB}guest" \
	"00:11:22:33:44:88${TAB}2412${TAB}-83${TAB}[WEP][ESS]${TAB}Cafe Guest" \
	"00:11:22:33:44:99${TAB}2412${TAB}-39${TAB}[WPA2-PSK-CCMP][ESS]${TAB}PeacockNet" \
	"00:11:22:33:44:aa${TAB}2412${TAB}-70${TAB}[WPA-PSK-TKIP][ESS]${TAB}Legacy AP" \
	"00:11:22:33:44:bb${TAB}2412${TAB}-65${TAB}[ESS]${TAB}" > "$FIXTURE"

SCAN_OUT="$TMP/prp-net-scan"
out=$(PATH="$STUB:$PATH" WPA_SCAN_FIXTURE="$FIXTURE" \
	PRP_NET_IFACE=testwlan0 PRP_NET_SCAN_OUT="$SCAN_OUT" \
	sh "$BIN" scan)
want="-39${TAB}wpa2${TAB}PeacockNet
-61${TAB}wpa3${TAB}Home Wi-Fi 5G
-70${TAB}wpa${TAB}Legacy AP
-74${TAB}open${TAB}guest
-83${TAB}wep${TAB}Cafe Guest"
expect_eq "scan output has metadata and strongest-first order" "$want" "$out"
expect_eq "scan file matches stdout" "$want" "$(cat "$SCAN_OUT")"
expect_eq "hidden duplicate SSIDs are collapsed" "1" \
	"$(printf '%s\n' "$out" | grep -c 'PeacockNet$')"
expect_eq "open and secured security tokens are distinct" "1" \
	"$(printf '%s\n' "$out" | grep -c "${TAB}open${TAB}guest$")"

printf '\nprp-net tests: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
