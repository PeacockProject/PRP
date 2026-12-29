#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
source "$SCRIPT_DIR/common.sh"

[[ $# -eq 2 ]] || die "usage: $0 <config.env> <out_dir>"
CFG="$1"
OUT_DIR="$2"

require_cmd mkbootimg
require_cmd sha256sum
require_cmd python3

load_config "$CFG"
mkdir -p "$OUT_DIR"

KERNEL_PATH="$(resolve_kernel_image)"
RAMDISK_PATH="$(resolve_ramdisk_image "$OUT_DIR")"
OUT_IMG="$OUT_DIR/prp-${TARGET_NAME}-recovery.img"

# Header v2 (ginkgo and other modern ABL devices) wants Image.gz + a separate
# DTB payload. The port's packaged `zImage` is Image.gz||dtb; split it when we
# can so we match stock packing. Fall back to the concatenated form otherwise.
DTB_PATH="${DTB_IMAGE:-}"
if [[ "$HEADER_VERSION" -ge 2 ]]; then
  if [[ -z "$DTB_PATH" || ! -f "$DTB_PATH" ]]; then
    # Prefer the live build tree next to a resolved zImage.
    _kdir="$(dirname "$KERNEL_PATH")"
    if [[ -f "$_kdir/arch/arm64/boot/Image.gz" && -f "$_kdir/arch/arm64/boot/dts/qcom/sm6125-xiaomi-ginkgo.dtb" ]]; then
      KERNEL_PATH="$_kdir/arch/arm64/boot/Image.gz"
      DTB_PATH="$_kdir/arch/arm64/boot/dts/qcom/sm6125-xiaomi-ginkgo.dtb"
    elif [[ -f "$KERNEL_PATH" ]]; then
      # Split a concatenated zImage (Image.gz + FDT) on the fly.
      _split_dir="$OUT_DIR/bootimg-split"
      mkdir -p "$_split_dir"
      if python3 - "$KERNEL_PATH" "$_split_dir" <<'PY'
import sys
from pathlib import Path
z = Path(sys.argv[1]).read_bytes()
magic = b"\xd0\x0d\xfe\xed"
idx = z.rfind(magic)
if idx < 0:
    raise SystemExit(2)
out = Path(sys.argv[2])
(out / "Image.gz").write_bytes(z[:idx])
(out / "dtb").write_bytes(z[idx:])
print(f"bootimg: split zImage -> Image.gz ({idx} B) + dtb ({len(z)-idx} B)")
PY
      then
        KERNEL_PATH="$_split_dir/Image.gz"
        DTB_PATH="$_split_dir/dtb"
      elif [[ $? -eq 2 ]]; then
        # No FDT trailer: the bootloader supplies the DT (MT6765), so keep the
        # kernel payload as-is and omit --dtb.
        echo "bootimg: no FDT magic in $KERNEL_PATH; packing kernel as-is" >&2
      else
        exit 1
      fi
    fi
  fi
fi

args=(
  --header_version "$HEADER_VERSION"
  --kernel "$KERNEL_PATH"
  --ramdisk "$RAMDISK_PATH"
  --cmdline "$CMDLINE"
  --base "$BASE"
  --kernel_offset "$KERNEL_OFFSET"
  --ramdisk_offset "$RAMDISK_OFFSET"
  --second_offset "$SECOND_OFFSET"
  --tags_offset "$TAGS_OFFSET"
  --pagesize "$PAGESIZE"
  --board "$BOARD_NAME"
  --output "$OUT_IMG"
)

if [[ -n "${DTB_PATH:-}" && -f "$DTB_PATH" ]]; then
  args+=(--dtb "$DTB_PATH")
  if [[ -n "${DTB_OFFSET:-}" ]]; then
    args+=(--dtb_offset "$DTB_OFFSET")
  fi
fi

if [[ -n "${RECOVERY_DTBO_IMAGE:-}" ]]; then
  [[ "$HEADER_VERSION" == 1 || "$HEADER_VERSION" == 2 ]] || \
    die "RECOVERY_DTBO_IMAGE needs boot image header v1 or v2, not v$HEADER_VERSION"
  [[ -s "$RECOVERY_DTBO_IMAGE" ]] || die "recovery dtbo not found: $RECOVERY_DTBO_IMAGE"
  args+=(--recovery_dtbo "$RECOVERY_DTBO_IMAGE")
fi

# Stock ginkgo images ship these; harmless on other targets when unset.
if [[ -n "${OS_VERSION:-}" ]]; then
  args+=(--os_version "$OS_VERSION")
fi
if [[ -n "${OS_PATCH_LEVEL:-}" ]]; then
  args+=(--os_patch_level "$OS_PATCH_LEVEL")
fi

mkbootimg "${args[@]}"

# Normalize v0 header fields to match the format produced by Peacock's
# internal bootimg packer (which lk2nd paths are already validated against):
# - Keep second_addr = base + second_offset even when second_size==0.
# - Zero out boot ID words.
# Some boot paths are picky about these legacy fields.
# Do NOT run this on header v1+ — field layout differs and we would corrupt
# the image (ginkgo ABL wants a clean v2 header matching stock).
if [[ "$HEADER_VERSION" -eq 0 ]]; then
python3 - "$OUT_IMG" "$BASE" "$SECOND_OFFSET" <<'PY'
import struct
import sys

path = sys.argv[1]
base = int(sys.argv[2], 0)
second_off = int(sys.argv[3], 0)
second_addr = (base + second_off) & 0xFFFFFFFF

with open(path, "r+b") as f:
    hdr = bytearray(f.read(608))
    if len(hdr) < 608 or hdr[:8] != b"ANDROID!":
        raise SystemExit(f"invalid boot image header: {path}")

    # boot_img_hdr.second_addr
    struct.pack_into("<I", hdr, 28, second_addr)
    # boot_img_hdr.id[8]
    hdr[576:608] = b"\x00" * 32

    f.seek(0)
    f.write(hdr)
PY
fi

# MinKernel computes the end of the Android boot image from the header and
# reads the PRP version marker at that offset (`fastboot oem installedprp`).
# Append it before SEANDROIDENFORCE so Samsung's required trailing footer stays
# last; the marker is still the first data at the computed image end.
append_prp_marker "$OUT_IMG"
echo "bootimg: PRP marker version $PRP_VERSION"

# Samsung aboot expects this footer on many legacy boot/recovery images.
if [[ "${APPEND_SEANDROIDENFORCE:-1}" == "1" ]]; then
  printf '%s' 'SEANDROIDENFORCE' >> "$OUT_IMG"
fi

if [[ -n "${RECOVERY_PARTITION_SIZE:-}" ]]; then
  _img_size="$(wc -c <"$OUT_IMG" | tr -d '[:space:]')"
  if (( _img_size > RECOVERY_PARTITION_SIZE )); then
    die "recovery image is $_img_size bytes, larger than the $RECOVERY_PARTITION_SIZE byte partition"
  fi
fi

echo "bootimg: $OUT_IMG"
ls -lh "$OUT_IMG"
sha256sum "$OUT_IMG"
