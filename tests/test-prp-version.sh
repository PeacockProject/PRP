#!/bin/bash
# Host-side tests for the shared PRP version: config resolution, the
# on-device /etc/prp/version writer, and the recovery image marker footer
# MinKernel reads with `fastboot oem installedprp`.
set -euo pipefail

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRP_ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)

TMP=$(mktemp -d "${TMPDIR:-/tmp}/prp-version-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

pass=0
fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); printf 'FAIL: %s\n' "$*" >&2; }

expect_eq() {
	what=$1 want=$2 got=$3
	if [ "$want" = "$got" ]; then ok; else bad "$what: want [$want], got [$got]"; fi
}

VERSION="$(tr -d '[:space:]' <"$PRP_ROOT/VERSION")"
[[ -n "$VERSION" ]] && ok || bad "VERSION file is empty"

# --- load_config resolution ---------------------------------------------------
# Source common.sh in a subshell so die() exits that test case only.
cfg="$TMP/min.env"
printf 'TARGET_NAME="test-device"\nTARGET_ARCH="aarch64"\n' >"$cfg"
out=$(PRP_ROOT="$PRP_ROOT" bash -c '
	source "$PRP_ROOT/scripts/common.sh"
	load_config "$1"
	printf "%s\n" "$PRP_VERSION"
' sh "$cfg")
expect_eq "load_config reads VERSION" "$VERSION" "$out"

out=$(PRP_ROOT="$PRP_ROOT" PRP_VERSION="9.9.9-test" bash -c '
	source "$PRP_ROOT/scripts/common.sh"
	load_config "$1"
	printf "%s\n" "$PRP_VERSION"
' sh "$cfg")
expect_eq "environment override wins" "9.9.9-test" "$out"

out=$(PRP_ROOT="$PRP_ROOT" PRP_VERSION="bad version" bash -c '
	source "$PRP_ROOT/scripts/common.sh"
	load_config "$1"
' sh "$cfg" 2>&1) && rc=0 || rc=$?
expect_eq "invalid version is rejected" "1" "$rc"
case "$out" in
	*"invalid PRP_VERSION"*) ok ;;
	*) bad "invalid version message missing: $out" ;;
esac

# --- on-device /etc/prp/version ----------------------------------------------
root="$TMP/root"
out=$(PRP_ROOT="$PRP_ROOT" bash -c '
	source "$PRP_ROOT/scripts/common.sh"
	load_config "$1"
	write_prp_version "$2"
	cat "$2/etc/prp/version"
' sh "$cfg" "$root")
expect_eq "write_prp_version content" "$VERSION" "$out"

# --- recovery image marker ----------------------------------------------------
if ! command -v mkbootimg >/dev/null 2>&1; then
	printf 'SKIP: mkbootimg not available; marker test skipped\n' >&2
else
	# Tiny placeholder payloads: mkbootimg packs bytes without inspecting them.
	head -c 65536 /dev/zero >"$TMP/zImage"
	head -c 2048 /dev/zero >"$TMP/initramfs.cpio.gz"
	printf '\x1f\x8b\x08\x00' | dd of="$TMP/initramfs.cpio.gz" bs=1 seek=0 conv=notrunc status=none

	build_img() {
		local name="$1" enforce="$2" page="$3" hv="$4" version="$5"
		local dir="$TMP/$name"
		mkdir -p "$dir"
		{
			printf 'TARGET_NAME="test-device"\n'
			printf 'TARGET_ARCH="aarch64"\n'
			printf 'BOARD_NAME=""\n'
			printf 'BASE="0x80000000"\n'
			printf 'KERNEL_OFFSET="0x00008000"\n'
			printf 'RAMDISK_OFFSET="0x01000000"\n'
			printf 'SECOND_OFFSET="0x00f00000"\n'
			printf 'TAGS_OFFSET="0x00000100"\n'
			printf 'PAGESIZE="%s"\n' "$page"
			printf 'HEADER_VERSION="%s"\n' "$hv"
			printf 'APPEND_SEANDROIDENFORCE="%s"\n' "$enforce"
			printf 'KERNEL_IMAGE="%s"\n' "$TMP/zImage"
			printf 'RAMDISK_PREBUILT="%s"\n' "$TMP/initramfs.cpio.gz"
		} >"$dir/cfg.env"
		PRP_ROOT="$PRP_ROOT" PRP_VERSION="$version" \
			bash "$PRP_ROOT/scripts/build-bootimg.sh" "$dir/cfg.env" "$dir/out" \
			>"$dir/log" 2>&1
		printf '%s\n' "$dir/out/prp-test-device-recovery.img"
	}

	# Compute the Android boot image end from the header (v0/v1/v2) and print
	# the bytes at that offset plus the final 32 bytes of the file.
	check_marker() {
		local what="$1" img="$2" want_marker="$3" want_tail="$4"
		python3 - "$what" "$img" "$want_marker" "$want_tail" <<'PY'
import struct, sys
what, path, want_marker, want_tail = sys.argv[1:5]
img = open(path, "rb").read()
if img[:8] != b"ANDROID!":
    raise SystemExit(f"{what}: not an Android image")
page = struct.unpack_from("<I", img, 36)[0]
hv = struct.unpack_from("<I", img, 40)[0]
def align(n, p):
    return (n + p - 1) // p * p
ksz = struct.unpack_from("<I", img, 8)[0]
rsz = struct.unpack_from("<I", img, 16)[0]
ssz = struct.unpack_from("<I", img, 24)[0]
end = page + align(ksz, page) + align(rsz, page) + align(ssz, page)
if hv == 1:
    rdtbo = struct.unpack_from("<I", img, 1632)[0]
    end += align(rdtbo, page)
elif hv == 2:
    dtb = struct.unpack_from("<I", img, 1648)[0]
    end += align(dtb, page)
got = img[end:end + len(want_marker)]
if got != want_marker.encode():
    raise SystemExit(f"{what}: marker at {end} = {got[:64]!r}, want {want_marker.encode()!r}")
if want_tail:
    if not img.endswith(want_tail.encode()):
        raise SystemExit(f"{what}: file tail = {img[-32:]!r}, want suffix {want_tail!r}")
else:
    if img[end + len(want_marker):] != b"":
        raise SystemExit(f"{what}: unexpected trailing bytes after marker")
print("ok")
PY
	}

	marker="PRP-MARKER-1
$VERSION
"

	img=$(build_img v0-normal 0 2048 0 "$VERSION")
	out=$(check_marker v0-normal "$img" "$marker" "" 2>&1) || rc=$?
	expect_eq "v0 marker at image end" "ok" "$out"

	img=$(build_img v0-enforce 1 2048 0 "$VERSION")
	out=$(check_marker v0-enforce "$img" "$marker" "SEANDROIDENFORCE" 2>&1) || rc=$?
	expect_eq "marker precedes SEANDROIDENFORCE" "ok" "$out"

	# Header v2 layout: DTB payload is included in the computed image end.
	head -c 4096 /dev/zero >"$TMP/dtb"
	{
		printf 'TARGET_NAME="test-device"\n'
		printf 'TARGET_ARCH="aarch64"\n'
		printf 'BOARD_NAME=""\n'
		printf 'BASE="0x00000000"\n'
		printf 'KERNEL_OFFSET="0x00008000"\n'
		printf 'RAMDISK_OFFSET="0x02000000"\n'
		printf 'SECOND_OFFSET="0x00f00000"\n'
		printf 'TAGS_OFFSET="0x00000100"\n'
		printf 'PAGESIZE="4096"\n'
		printf 'HEADER_VERSION="2"\n'
		printf 'APPEND_SEANDROIDENFORCE="0"\n'
		printf 'KERNEL_IMAGE="%s"\n' "$TMP/zImage"
		printf 'DTB_IMAGE="%s"\n' "$TMP/dtb"
		printf 'RAMDISK_PREBUILT="%s"\n' "$TMP/initramfs.cpio.gz"
	} >"$TMP/v2.env"
	mkdir -p "$TMP/v2/out"
	PRP_ROOT="$PRP_ROOT" bash "$PRP_ROOT/scripts/build-bootimg.sh" \
		"$TMP/v2.env" "$TMP/v2/out" >"$TMP/v2/log" 2>&1
	img="$TMP/v2/out/prp-test-device-recovery.img"
	out=$(check_marker v2 "$img" "$marker" "" 2>&1) || rc=$?
	expect_eq "v2 marker at image end after DTB" "ok" "$out"

	# Override version must appear in the marker.
	img=$(build_img override 0 2048 0 "9.9.9-test")
	out=$(check_marker override "$img" "PRP-MARKER-1
9.9.9-test
" "" 2>&1) || rc=$?
	expect_eq "marker uses version override" "ok" "$out"
fi

printf '%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
