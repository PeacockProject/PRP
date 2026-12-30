#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
source "$SCRIPT_DIR/common.sh"

[[ $# -eq 2 ]] || die "usage: $0 <config.env> <out_dir>"
CFG="$1"
OUT_DIR="$2"

require_cmd cpio
require_cmd gzip
require_cmd find
require_cmd sed
require_cmd sha256sum
require_cmd file
require_cmd python3

load_config "$CFG"
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"   # absolute — the cpio step cd's into the stage

ROOTFS_SRC="$PRP_ROOT/$INITRAMFS_ROOTFS"
[[ -d "$ROOTFS_SRC" ]] || die "initramfs rootfs source not found: $ROOTFS_SRC"

STAGE_DIR="$OUT_DIR/initramfs-stage"
rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR"

cp -a "$ROOTFS_SRC"/. "$STAGE_DIR"/
INIT_SCRIPT="$STAGE_DIR/init"

# Keep /init as native aarch64 ELF on 64-bit targets and delegate to /init.sh.
# Some boot chains are strict about the init binary format.
if [[ "$TARGET_ARCH" == "aarch64" ]]; then
  require_cmd zig
  [[ -f "$PRP_ROOT/initramfs/init_stub.c" ]] || die "missing init stub source"
  [[ -f "$STAGE_DIR/init" ]] || die "missing init script in stage"
  mv "$STAGE_DIR/init" "$STAGE_DIR/init.sh"
  chmod +x "$STAGE_DIR/init.sh"
  INIT_SCRIPT="$STAGE_DIR/init.sh"
  zig cc -target aarch64-linux-musl -static -Os -s \
    -o "$STAGE_DIR/init" "$PRP_ROOT/initramfs/init_stub.c"
  chmod +x "$STAGE_DIR/init"
fi

if [[ -n "${SMOKE_REBOOT:-}" ]]; then
  require_cmd zig
  mkdir -p "$STAGE_DIR/sbin"
  zig cc -target "$ZIG_TARGET" -static -Os -s \
    -o "$STAGE_DIR/sbin/prp-reboot" "$PRP_ROOT/initramfs/prp_reboot.c"
  chmod +x "$STAGE_DIR/sbin/prp-reboot"
fi

if [[ -n "${WIFI_MTK_MODULE:-}" ]]; then
  require_cmd zig
  mkdir -p "$STAGE_DIR/usr/bin"
  for tool in super wmt; do
    zig cc -target "$ZIG_TARGET" -static -Os -s \
      -o "$STAGE_DIR/usr/bin/prp-$tool" "$PRP_ROOT/initramfs/prp_$tool.c"
    chmod +x "$STAGE_DIR/usr/bin/prp-$tool"
  done
fi

# Bake a build tag into /init so on-device logs can confirm the exact image, and
# substitute the rest of the @PRP_*@ tokens. The token list is single-sourced in
# common.sh (substitute_prp_init) so the overlay's recovery re-entry copy matches.
build_tag="prp-${PRP_VERSION}-$(date -u +%Y%m%d)-$(sha256sum "$ROOTFS_SRC/init" | awk '{print substr($1,1,8)}')"
substitute_prp_init "$INIT_SCRIPT" "$build_tag"

# Enforce a unique PRP ramdisk by default.
if [[ -n "${RAMDISK_PREBUILT:-}" ]]; then
  die "RAMDISK_PREBUILT is set in config; clear it for unique PRP ramdisk builds"
fi

VENDOR_DIR="$PRP_ROOT/vendor/$TARGET_NAME"
ROOTFS_RUNTIME_DIR="$VENDOR_DIR/rootfs-runtime"
TWRP_SBIN_DIR="$VENDOR_DIR/twrp-sbin"
# adb is opt-in (USE_ADB=1); only then are the TWRP adb assets required.
if [[ "${USE_ADB:-0}" == "1" && "${REQUIRE_TWRP_SBIN:-1}" == "1" ]]; then
  [[ -d "$TWRP_SBIN_DIR" ]] || die "USE_ADB=1 but twrp adb assets missing: $TWRP_SBIN_DIR (run 'make sync-assets')"
fi

# The initramfs command backbone is the feather-built static busybox (see
# feather_busybox below, preferred). BUSYBOX_STATIC remains a legacy fallback.
BB_PATH="${BUSYBOX_STATIC/#\~/$HOME}"
[[ -f "$BB_PATH" ]] || BB_PATH=""

# How to execute a busybox of a given arch: "native" when it matches the
# current machine (run directly — e.g. inside an aarch64 chroot where
# binfmt handles it), else a qemu-user wrapper, else "" (can't run it).
busybox_qemu_for() {
  local bb="$1"
  local f="" machine=""
  f="$(file "$bb" 2>/dev/null || true)"
  machine="$(uname -m 2>/dev/null || echo unknown)"
  case "$f" in
    *"ARM aarch64"*)
      case "$machine" in aarch64 | arm64) echo native; return 0 ;; esac
      command -v qemu-aarch64 >/dev/null 2>&1 && { echo qemu-aarch64; return 0; }
      ;;
    *"ELF 32-bit LSB executable, ARM"*)
      case "$machine" in armv7* | armv6* | arm) echo native; return 0 ;; esac
      command -v qemu-arm >/dev/null 2>&1 && { echo qemu-arm; return 0; }
      ;;
    *"x86-64"*)
      [[ "$machine" == "x86_64" ]] && { echo native; return 0; }
      ;;
  esac
  echo ""
}

busybox_smoke_ok() {
  local bb="$1"
  local mode="" out=""
  mode="$(busybox_qemu_for "$bb")"
  [[ -n "$mode" ]] || return 1
  local -a run=()
  [[ "$mode" != "native" ]] && run=("$mode")

  out="$(printf 'a\nb\na\n' | "${run[@]}" "$bb" awk '!seen[$0]++' 2>/dev/null || true)"
  [[ "$out" == $'a\nb' ]] || return 1
  printf 'x\n' | "${run[@]}" "$bb" grep -q x >/dev/null 2>&1 || return 1
  return 0
}

# Extract the static busybox from its feather package (building it via peacock if
# absent), so the initramfs uses the same feather-built busybox as the overlay —
# not a scavenged or ad-hoc binary. Echoes the binary path, or nothing on failure.
feather_busybox() {
  local store fea peacock dst bb c
  store="${PEACOCK_PKG_STORE:-$HOME/.local/var/peacock/packages/$TARGET_ARCH}"
  fea="$(ls -1 "$store"/busybox-*-"$TARGET_ARCH".feather 2>/dev/null | head -1 || true)"
  if [[ -z "$fea" ]]; then
    peacock="${PEACOCK_BIN:-$(cd "$PRP_ROOT/.." && pwd)/Peacock/peacock}"
    if [[ -x "$peacock" ]]; then
      echo "initramfs: building feather busybox for $TARGET_ARCH..." >&2
      PEACOCK_PORTS_DIR="${PEACOCK_PORTS_DIR:-$(cd "$PRP_ROOT/.." && pwd)/peacock-ports}" \
        "$peacock" build-packages --sandbox --arch "$TARGET_ARCH" -p busybox >&2 2>&1 || true
      fea="$(ls -1 "$store"/busybox-*-"$TARGET_ARCH".feather 2>/dev/null | head -1 || true)"
    fi
  fi
  [[ -n "$fea" ]] || return 1
  dst="$OUT_DIR/busybox-feather"
  rm -rf "$dst"; mkdir -p "$dst"
  tar -xzf "$fea" -C "$dst" 2>/dev/null || return 1
  for c in "$dst/files/usr/bin/busybox" "$dst/files/bin/busybox" "$dst/files/sbin/busybox"; do
    [[ -f "$c" ]] && { bb="$c"; break; }
  done
  [[ -n "${bb:-}" ]] || return 1
  echo "$bb"
}

pick_working_busybox() {
  local c=""
  local -a cand=()
  local fbb=""

  fbb="$(feather_busybox || true)"
  [[ -n "$fbb" ]] && cand+=("$fbb")
  [[ -n "$BB_PATH" ]] && cand+=("$BB_PATH")
  cand+=("$HOME/.local/var/peacock/busybox-cache/busybox-1.36.1-1-aarch64.pkg.tar.gz/busybox")
  cand+=("$HOME/.local/var/peacock/busybox-cache/busybox-1.36.1-1-armv7h.pkg.tar.gz/busybox")
  cand+=("$HOME/.local/var/peacock/build-chroot/x86_64/build/busybox-1.36.1-armv7/busybox")

  for c in "${cand[@]}"; do
    [[ -f "$c" ]] || continue
    file "$c" | grep -Eq "ELF (64-bit|32-bit).*(ARM|x86-64)" || continue
    if busybox_smoke_ok "$c"; then
      echo "$c"
      return 0
    fi
  done
  return 1
}

picked_bb="$(pick_working_busybox || true)"
if [[ -n "$picked_bb" ]]; then
  case "$picked_bb" in
    "$OUT_DIR/busybox-feather/"*) echo "initramfs: using feather busybox: $picked_bb" ;;
    "$BB_PATH") : ;;
    *) echo "warning: feather busybox unavailable, using fallback: $picked_bb" >&2 ;;
  esac
  BB_PATH="$picked_bb"
else
  echo "warning: no working cached busybox; rebuilding static busybox for $TARGET_ARCH..." >&2
  BB_PATH="$OUT_DIR/busybox-${TARGET_ARCH}-static"
  "$SCRIPT_DIR/build-busybox-static.sh" "$TARGET_ARCH" "$ZIG_TARGET" "$BB_PATH"
  busybox_smoke_ok "$BB_PATH" || die "rebuilt busybox failed smoke test (awk/grep)"
fi

mkdir -p "$STAGE_DIR/sbin" "$STAGE_DIR/bin"
cp -a "$BB_PATH" "$STAGE_DIR/sbin/busybox"
chmod +x "$STAGE_DIR/sbin/busybox"
ln -snf /sbin/busybox "$STAGE_DIR/bin/sh"

# Provide a usable local shell toolbox even when adbd is unavailable.
busybox_bin_applets=(
  sh ash
  ls cat echo printf grep sed awk cut tr
  basename dirname readlink
  head tail tee find xargs wc
  ps top dmesg logread
  mount umount df free
  blkid
  mountpoint
  mkdir rmdir mknod chmod chown ln mv cp rm
  # Install blueprints run before the target's own busybox links exist; these
  # applets must resolve in the recovery initramfs itself.
  touch mktemp od base64 timeout
  uname env export id
  hexdump xxd
  vi less
  sleep kill killall
  setsid
)
for app in "${busybox_bin_applets[@]}"; do
  ln -snf /sbin/busybox "$STAGE_DIR/bin/$app"
done

busybox_sbin_applets=(
  cttyhack
  mdev
  reboot
  poweroff
  halt
)
for app in "${busybox_sbin_applets[@]}"; do
  ln -snf /sbin/busybox "$STAGE_DIR/sbin/$app"
done

# Copy optional runtime payload from rootfs sync.
if [[ -d "$ROOTFS_RUNTIME_DIR" ]] && find "$ROOTFS_RUNTIME_DIR" -mindepth 1 -maxdepth 1 | read -r _; then
  cp -a "$ROOTFS_RUNTIME_DIR"/. "$STAGE_DIR"/
  # Older sync-assets trees can contain the previous boot logo. The overlay
  # supplies the signed splash package, with a source build fallback below.
  rm -f "$STAGE_DIR/usr/bin/peacock-splash"
  # Keep initramfs lean enough for RECOVERY partition limits.
  # fdisk and its heavy readline/ncurses deps belong to PRP_ROOTFS overlay, not ramdisk.
  rm -f \
    "$STAGE_DIR/sbin/fdisk" \
    "$STAGE_DIR/lib/libfdisk.so"* \
    "$STAGE_DIR/lib/libreadline.so"* \
    "$STAGE_DIR/lib/libncursesw.so"* \
    "$STAGE_DIR/lib/libtinfo.so"* \
    "$STAGE_DIR/usr/lib/libfdisk.so"* \
    "$STAGE_DIR/usr/lib/libreadline.so"* \
    "$STAGE_DIR/usr/lib/libncursesw.so"* \
    "$STAGE_DIR/usr/lib/libtinfo.so"* 2>/dev/null || true
fi

if [[ "${PRP_MONOLITHIC_INITRAMFS:-0}" == "1" ]]; then
  PRP_OVERLAY_STAGE_ONLY=1 "$SCRIPT_DIR/build-overlay.sh" "$CFG" "$OUT_DIR"
  if [[ -d "$OUT_DIR/overlay-stage" ]]; then
    # The prp-runtime feather ships a RAW initramfs/rootfs/init (template
    # placeholders intact). /init is the initramfs's job — already finalized
    # above (ELF stub + substituted /init.sh). Drop the overlay's copy so it
    # can't clobber our finalized init (else @PRP_USB_UDC_NAME@ etc. ship raw,
    # breaking RNDIS and the monolithic/mount flags).
    rm -f "$OUT_DIR/overlay-stage/init" "$OUT_DIR/overlay-stage/init.sh"
    cp -a "$OUT_DIR/overlay-stage"/. "$STAGE_DIR"/
  else
    die "monolithic initramfs requested but overlay stage is missing"
  fi
fi

# Peacock ftr-installs the peacock-splash package into the build chroot;
# prefer that binary (correct arch, built from the same source).
if [[ ! -x "$STAGE_DIR/usr/bin/peacock-splash" ]] && [[ -x /usr/bin/peacock-splash ]]; then
  mkdir -p "$STAGE_DIR/usr/bin"
  cp -a /usr/bin/peacock-splash "$STAGE_DIR/usr/bin/peacock-splash"
  chmod +x "$STAGE_DIR/usr/bin/peacock-splash"
fi

# Ensure peacock-splash binary matches target architecture.
peacock_splash_ok=0
if [[ -x "$STAGE_DIR/usr/bin/peacock-splash" ]]; then
  case "$TARGET_ARCH" in
    aarch64)
      file "$STAGE_DIR/usr/bin/peacock-splash" 2>/dev/null | grep -q "ARM aarch64" && peacock_splash_ok=1 || true
      ;;
    *)
      file "$STAGE_DIR/usr/bin/peacock-splash" 2>/dev/null | grep -q " ARM" && peacock_splash_ok=1 || true
      ;;
  esac
fi

if [[ "$peacock_splash_ok" != "1" ]]; then
  require_cmd zig
  SPLASH_SRC="$PRP_ROOT/../peacock-ports/base/peacock-splash/splash.c"
  [[ -f "$SPLASH_SRC" ]] || die "missing peacock-splash source: $SPLASH_SRC"
  mkdir -p "$STAGE_DIR/usr/bin"
  zig cc -target "$ZIG_TARGET" -static -Os -s \
    -o "$STAGE_DIR/usr/bin/peacock-splash" "$SPLASH_SRC" -lm
  chmod +x "$STAGE_DIR/usr/bin/peacock-splash"
fi

# `msm-fb-refresher` is Qualcomm/MSM-specific. Keep it behind profile flags so
# the generic initramfs path stays platform-neutral.
if [[ "${USE_FB_REFRESHER:-0}" == "1" && "${IS_MSM_FB_REFRESHER:-0}" != "1" ]]; then
  die "USE_FB_REFRESHER=1 requires IS_MSM_FB_REFRESHER=1 in the device profile"
fi

if [[ "${USE_FB_REFRESHER:-0}" == "1" ]]; then
  if [[ ! -x "$STAGE_DIR/usr/bin/msm-fb-refresher" ]]; then
    FB_TOOL_DIR="$OUT_DIR/tools/fb-refresher/${TARGET_ARCH}"
    FB_TOOL_BIN="$FB_TOOL_DIR/msm-fb-refresher"
    mkdir -p "$FB_TOOL_DIR" "$STAGE_DIR/usr/bin"
    "$SCRIPT_DIR/build-fb-refresher.sh" "$CFG" "$OUT_DIR" "$FB_TOOL_BIN"
    cp -a "$FB_TOOL_BIN" "$STAGE_DIR/usr/bin/msm-fb-refresher"
    chmod +x "$STAGE_DIR/usr/bin/msm-fb-refresher"
  fi
  if [[ -x "$STAGE_DIR/usr/bin/msm-fb-refresher" ]]; then
    mkdir -p "$STAGE_DIR/sbin"
    ln -snf /usr/bin/msm-fb-refresher "$STAGE_DIR/sbin/msm-fb-refresher"
  fi
else
  rm -f "$STAGE_DIR/usr/bin/msm-fb-refresher" "$STAGE_DIR/sbin/msm-fb-refresher"
fi

# Android adbd is opt-in (USE_ADB=1). PRP handles remote access over SSH
# (dropbear) via USB-RNDIS or Wi-Fi, so adbd — the only Android/TWRP-scavenged
# component left — is off by default. start_adbd_usb in init still brings up the
# USB gadget for SSH; it just won't find/launch adbd (already guarded there).
if [[ "${USE_ADB:-0}" == "1" ]]; then
  twrp_runtime=(
    adbd linker libc.so libcutils.so libm.so libc++.so libdl.so liblog.so libminadbd.so
  )
  for f in "${twrp_runtime[@]}"; do
    if [[ -e "$TWRP_SBIN_DIR/$f" || -L "$TWRP_SBIN_DIR/$f" ]]; then
      cp -a "$TWRP_SBIN_DIR/$f" "$STAGE_DIR/sbin/$f"
    fi
  done
fi

# The runtime brings the feather busybox, which pick_working_busybox prefers but cannot
# find inside a package sandbox. A busybox built with zig can have crashing applets (awk
# and netstat on the Galaxy A15), and without an emulator nothing notices here.
RUNTIME_BB="$STAGE_DIR/usr/bin/busybox"
if [[ -f "$RUNTIME_BB" && ! -L "$RUNTIME_BB" ]] &&
  file "$RUNTIME_BB" | grep "statically linked" | grep -q "$(file -b "$BB_PATH" | cut -d, -f2)"; then
  echo "initramfs: using the runtime's busybox"
  BB_PATH="$RUNTIME_BB"
fi

# Ensure shebang interpreter for /init is executable and not overwritten.
cp -a "$BB_PATH" "$STAGE_DIR/sbin/busybox"
chmod +x "$STAGE_DIR/sbin/busybox"
ln -snf /sbin/busybox "$STAGE_DIR/bin/sh"

if [[ -f "$INIT_SCRIPT" ]]; then
  chmod +x "$INIT_SCRIPT"
fi

# The shared PRP version must exist even on the standalone initramfs path,
# where no feather-assembled rootfs is folded in.
write_prp_version "$STAGE_DIR"

stage_early_modules "$STAGE_DIR"
if [[ -n "${GUI_MODULES:-}" ]]; then
  mkdir -p "$STAGE_DIR/etc/prp"
  tr -s ' ' '\n' <<<"$GUI_MODULES" >"$STAGE_DIR/etc/prp/modules.gui"
fi

if [[ "${SHELLS_USB_ONLY:-0}" == "1" ]]; then
  mkdir -p "$STAGE_DIR/etc/prp"
  # The address init gives the USB interface.
  sed -n 's#^RNDIS_ADDR="\(.*\)/.*"$#\1#p' "$INIT_SCRIPT" >"$STAGE_DIR/etc/prp/shell-addr"
  [[ -s "$STAGE_DIR/etc/prp/shell-addr" ]] || die "no USB address found in init"
fi

OUT_RAMDISK="$OUT_DIR/initramfs.cpio.gz"
OUT_RAMDISK_LZMA="$OUT_DIR/initramfs.cpio.lzma"
(
  cd "$STAGE_DIR"
  find . -print0 | cpio --null -o -H newc 2>/dev/null | gzip -9 > "$OUT_RAMDISK"
)

echo "initramfs: $OUT_RAMDISK"
ls -lh "$OUT_RAMDISK"

if [[ "$RAMDISK_FORMAT" == "lzma" || "$RAMDISK_FORMAT" == "auto" ]]; then
  require_cmd xz
  # Some legacy kernels require an LZMA ramdisk blob.
  gzip -dc "$OUT_RAMDISK" | xz --format=lzma -9e -c > "$OUT_RAMDISK_LZMA"
  echo "initramfs (lzma): $OUT_RAMDISK_LZMA"
  ls -lh "$OUT_RAMDISK_LZMA"
fi
