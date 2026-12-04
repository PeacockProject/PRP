#!/bin/sh
# Host-side tests for prp-flavor. Uses a staged installed-base tree and a fake
# peacock-oobe, so no device, network, or real flavor archive is needed.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
BIN="$PRP_ROOT/initramfs/rootfs/usr/bin/prp-flavor"
LIBDIR="$PRP_ROOT/initramfs/rootfs/usr/lib/prp"
export PRP_LIB_DIR="$LIBDIR"
# Keep the fixture offline: prp-flavor calls prp-ntp before a real blueprint
# fetch, but these tests use a fake OOBE and must never touch NTP.
export PRP_NTP_ENABLE=0

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-flavor-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

pass=0
fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); printf 'FAIL: %s\n' "$*" >&2; }

expect_eq() {
	what=$1 want=$2 got=$3
	if [ "$want" = "$got" ]; then ok; else bad "$what: want [$want], got [$got]"; fi
}

expect_fail() {
	what=$1
	shift
	if "$@" >/dev/null 2>&1; then bad "$what: unexpectedly succeeded"; else ok; fi
}

make_root() {
	root=$1
	mkdir -p "$root/etc/peacock" "$root/etc/feather" "$root/flavors" "$root/sbin" "$root/var/tmp"
	: > "$root/etc/feather/genmirror.pub"
	cat > "$root/sbin/peacock-oobe" <<'EOF'
#!/bin/sh
root=""
flavor=""
while [ $# -gt 0 ]; do
	case "$1" in
		--root) root=$2; shift 2 ;;
		--set)
			case "$2" in flavor=*) flavor=${2#flavor=} ;; esac
			shift 2
			;;
		*) shift ;;
	esac
done
[ -n "$root" ] && [ -n "$flavor" ] || exit 2
mkdir -p "$root/flavors/$flavor/usr/lib/systemd"
: > "$root/flavors/$flavor/usr/lib/systemd/systemd"
printf '%s\n' "$flavor" > "$root/etc/peacock/active-flavor"
if [ "${FAKE_OOBE_FAIL:-0}" = 1 ]; then exit 1; fi
EOF
	chmod 755 "$root/sbin/peacock-oobe"
}

# ---- main fixture: arch installed + configured ------------------------------
ROOT="$TMP/root"
make_root "$ROOT"
mkdir -p "$ROOT/flavors/arch/usr/lib/systemd" "$ROOT/var/lib/peacock/oobe/arch"
: > "$ROOT/flavors/arch/usr/lib/systemd/systemd"
printf 'arch\n' > "$ROOT/etc/peacock/active-flavor"
printf 'done\n' > "$ROOT/var/lib/peacock/oobe/arch/.done"

expect_eq "list marks the default" "* arch" "$("$BIN" --root "$ROOT" list)"
expect_eq "current" "arch" "$("$BIN" --root "$ROOT" current)"
expect_eq "machine list" "arch	default	configured" \
	"$("$BIN" --root "$ROOT" list --machine)"

# ---- add: installs the rootfs, preserves the existing default ---------------
"$BIN" --root "$ROOT" add debian >/dev/null
expect_eq "add keeps the old default" "arch" "$(cat "$ROOT/etc/peacock/active-flavor")"
[ -d "$ROOT/flavors/debian" ] && ok || bad "add did not create the flavor root"
[ -f "$ROOT/flavors/debian/etc/systemd/system/peacock-flavor-ready.service" ] \
	&& ok || bad "add did not install the flavor-ready unit"
[ -L "$ROOT/flavors/debian/etc/systemd/system/multi-user.target.wants/peacock-flavor-ready.service" ] \
	&& ok || bad "add did not enable the flavor-ready unit"
expect_eq "new flavor is inactive + pending" "debian	inactive	pending" \
	"$("$BIN" --root "$ROOT" list --machine | grep '^debian')"
expect_fail "adding an installed flavor" "$BIN" --root "$ROOT" add debian

# ---- default ----------------------------------------------------------------
"$BIN" --root "$ROOT" default debian >/dev/null
expect_eq "default switches" "debian" "$(cat "$ROOT/etc/peacock/active-flavor")"
expect_eq "machine list marks the new default" "debian	default	pending" \
	"$("$BIN" --root "$ROOT" list --machine | grep '^debian')"
expect_fail "default to an unknown flavor" "$BIN" --root "$ROOT" default nope

# ---- remove: default refused until another default exists -------------------
expect_fail "removing the default flavor" "$BIN" --root "$ROOT" remove debian
[ -d "$ROOT/flavors/debian" ] && ok || bad "refused removal still deleted the root"
expect_eq "refused removal left the default alone" "debian" "$(cat "$ROOT/etc/peacock/active-flavor")"
expect_fail "removing the default with a bogus new default" \
	"$BIN" --root "$ROOT" remove --new-default nope debian
expect_fail "removing the last flavor" "$BIN" --root "$ROOT" remove --new-default arch arch

# A non-default flavor can be removed without touching the default.
"$BIN" --root "$ROOT" default arch >/dev/null
"$BIN" --root "$ROOT" remove debian >/dev/null
[ ! -e "$ROOT/flavors/debian" ] && ok || bad "remove left the flavor root"
expect_eq "non-default removal keeps the default" "arch" "$(cat "$ROOT/etc/peacock/active-flavor")"

# ---- remove default with --new-default (and clean OOBE state) ---------------
"$BIN" --root "$ROOT" add debian >/dev/null
mkdir -p "$ROOT/var/lib/peacock/oobe/debian"
printf 'done\n' > "$ROOT/var/lib/peacock/oobe/debian/.done"
"$BIN" --root "$ROOT" default debian >/dev/null
"$BIN" --root "$ROOT" remove --new-default arch debian >/dev/null
expect_eq "remove --new-default switches the default" "arch" "$(cat "$ROOT/etc/peacock/active-flavor")"
[ ! -e "$ROOT/flavors/debian" ] && ok || bad "remove --new-default left the flavor root"
[ ! -e "$ROOT/var/lib/peacock/oobe/debian" ] && ok || bad "remove left the per-flavor OOBE state"

# ---- add when there is no default: the new flavor becomes the default -------
ROOT2="$TMP/root2"
make_root "$ROOT2"
"$BIN" --root "$ROOT2" add alpine >/dev/null
expect_eq "add with no default sets one" "alpine" "$(cat "$ROOT2/etc/peacock/active-flavor")"

# ---- blueprint display names are slugged to canonical ids ------------------
ROOT2B="$TMP/root2b"
make_root "$ROOT2B"
mkdir -p "$ROOT2B/flavors/arch/usr/lib/systemd"
: > "$ROOT2B/flavors/arch/usr/lib/systemd/systemd"
printf 'arch\n' > "$ROOT2B/etc/peacock/active-flavor"
"$BIN" --root "$ROOT2B" add Alpine >/dev/null
[ -d "$ROOT2B/flavors/alpine" ] && ok || bad "display-name add did not slug to alpine"
[ ! -e "$ROOT2B/flavors/Alpine" ] && ok || bad "display-name add created a mixed-case root"
expect_eq "slugged add keeps the default" "arch" "$(cat "$ROOT2B/etc/peacock/active-flavor")"
"$BIN" --root "$ROOT2B" default Alpine >/dev/null
expect_eq "slugged default" "alpine" "$(cat "$ROOT2B/etc/peacock/active-flavor")"
expect_fail "slugged remove refuses the default" "$BIN" --root "$ROOT2B" remove Alpine
"$BIN" --root "$ROOT2B" remove --new-default arch Alpine >/dev/null
[ ! -e "$ROOT2B/flavors/alpine" ] && ok || bad "slugged remove left the flavor root"
expect_eq "slugged remove --new-default" "arch" "$(cat "$ROOT2B/etc/peacock/active-flavor")"

# ---- failed add: restore the default and remove the partial root ------------
ROOT3="$TMP/root3"
make_root "$ROOT3"
mkdir -p "$ROOT3/flavors/arch/usr/lib/systemd" "$ROOT3/var/lib/peacock/oobe/arch"
: > "$ROOT3/flavors/arch/usr/lib/systemd/systemd"
printf 'arch\n' > "$ROOT3/etc/peacock/active-flavor"
printf 'done\n' > "$ROOT3/var/lib/peacock/oobe/arch/.done"
expect_fail "failed add" env FAKE_OOBE_FAIL=1 "$BIN" --root "$ROOT3" add debian
expect_eq "failed add restores the old default" "arch" "$(cat "$ROOT3/etc/peacock/active-flavor")"
[ ! -e "$ROOT3/flavors/debian" ] && ok || bad "failed add left the partial root"

# ---- legacy global OOBE state is attributed before a default switch ---------
ROOT4="$TMP/root4"
make_root "$ROOT4"
mkdir -p "$ROOT4/flavors/arch/usr/lib/systemd" "$ROOT4/flavors/debian/usr/lib/systemd"
: > "$ROOT4/flavors/arch/usr/lib/systemd/systemd"
: > "$ROOT4/flavors/debian/usr/lib/systemd/systemd"
printf 'arch\n' > "$ROOT4/etc/peacock/active-flavor"
mkdir -p "$ROOT4/var/lib/peacock/oobe"
printf 'done\n' > "$ROOT4/var/lib/peacock/oobe/.done"
printf '[answers]\nuser = "old"\n' > "$ROOT4/var/lib/peacock/oobe/answers.toml"
"$BIN" --root "$ROOT4" default debian >/dev/null
expect_eq "legacy switch default" "debian" "$(cat "$ROOT4/etc/peacock/active-flavor")"
[ -f "$ROOT4/var/lib/peacock/oobe/arch/.done" ] && ok || bad "legacy marker was not migrated to arch"
[ ! -e "$ROOT4/var/lib/peacock/oobe/.done" ] && ok || bad "legacy marker survived"
[ -f "$ROOT4/var/lib/peacock/oobe/arch/answers.toml" ] && ok || bad "legacy answers were not migrated to arch"
[ ! -e "$ROOT4/var/lib/peacock/oobe/debian/.done" ] && ok || bad "legacy state leaked to the new default"

# ---- invalid names never escape /flavors -----------------------------------
expect_fail "invalid add name" "$BIN" --root "$ROOT4" add ../escape
expect_fail "invalid default name" "$BIN" --root "$ROOT4" default ../escape
[ ! -e "$TMP/escape" ] && ok || bad "invalid name escaped the flavors root"

printf '\nprp-flavor tests: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
