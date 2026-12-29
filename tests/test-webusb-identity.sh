#!/bin/sh
# Simulate the configfs files without needing a USB device controller.
set -eu
cd "$(dirname "$0")/.."
script=initramfs/rootfs/init
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^set_usb_identity() {$/,/^}$/p' "$script" > "$tmp/identity"
. "$tmp/identity"
gad=$tmp
G=$tmp
BB=
mkdir -p "$tmp/os_desc" "$tmp/configs/c.1" "$tmp/functions/rndis.usb0/os_desc/interface.rndis"
sed -n '/^      set_usb_identity .* webusb /,/Microsoft USB descriptors unavailable/p' "$script" > "$tmp/configure"
. "$tmp/configure"
check_identity() {
  for field in idVendor idProduct bcdDevice bDeviceClass bDeviceSubClass bDeviceProtocol; do
    test "$(cat "$tmp/$field")" = "$1"
    shift
  done
}
check_identity 0x1d6b 0x0105 0x0103 0xef 0x02 0x01
test "$(readlink "$tmp/os_desc/c.1")" = "$tmp/configs/c.1"
test "$(cat "$tmp/os_desc/use")" = 1
test "$(cat "$tmp/os_desc/qw_sign")" = MSFT100
test "$(cat "$tmp/os_desc/b_vendor_code")" = 0xcd
rndis="$tmp/functions/rndis.usb0/os_desc/interface.rndis"
test "$(cat "$rndis/compatible_id")" = RNDIS
test "$(cat "$rndis/sub_compatible_id")" = 5162001
set_usb_identity "$tmp" rndis
check_identity 0x04e8 0x6863 0x0100 0 0 0
