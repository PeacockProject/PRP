#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PRP_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# Shared PRP runtime version. One value for every device: it is written to
# /etc/prp/version in the recovery rootfs and appended to the recovery image
# as a footer so MinKernel can report it without unpacking the ramdisk.
PRP_VERSION_FILE="${PRP_VERSION_FILE:-$PRP_ROOT/VERSION}"

die() {
  echo "error: $*" >&2
  exit 1
}

require_cmd() {
  command -v "$1" >/dev/null 2>&1 || die "missing required command: $1"
}

load_config() {
  local cfg="$1"
  [[ -f "$cfg" ]] || die "config not found: $cfg"
  # shellcheck disable=SC1090
  source "$cfg"

  # Resolve the shared version after sourcing the profile so a profile or the
  # environment can override it for a one-off build. The file is whitespace-
  # stripped; an explicit override is validated as given.
  if [[ -z "${PRP_VERSION:-}" ]]; then
    [[ -f "$PRP_VERSION_FILE" ]] || die "PRP version file not found: $PRP_VERSION_FILE"
    PRP_VERSION="$(tr -d '[:space:]' <"$PRP_VERSION_FILE")"
  fi
  [[ -n "$PRP_VERSION" ]] || die "PRP_VERSION is empty"
  if [[ ! "$PRP_VERSION" =~ ^[0-9A-Za-z][0-9A-Za-z._+-]*$ ]]; then
    die "invalid PRP_VERSION: $PRP_VERSION"
  fi

  TARGET_NAME="${TARGET_NAME:-unknown}"
  KERNEL_PACKAGE="${KERNEL_PACKAGE:-linux-${TARGET_NAME}}"
  BOARD_NAME="${BOARD_NAME-$TARGET_NAME}"
  TARGET_ARCH="${TARGET_ARCH:-armv7}"
  case "$TARGET_ARCH" in
    arm64) TARGET_ARCH="aarch64" ;;
  esac
  case "$TARGET_ARCH" in
    armv7|armv7h|armhf)
      ZIG_TARGET_DEFAULT="arm-linux-musleabihf"
      ;;
    aarch64)
      ZIG_TARGET_DEFAULT="aarch64-linux-musl"
      ;;
    *)
      ZIG_TARGET_DEFAULT="${TARGET_ARCH}-linux-musl"
      ;;
  esac
  ZIG_TARGET="${ZIG_TARGET:-$ZIG_TARGET_DEFAULT}"
  DROPBEAR_HOST="${DROPBEAR_HOST:-$ZIG_TARGET}"
  CMDLINE="${CMDLINE:-}"
  BASE="${BASE:-0x80200000}"
  KERNEL_OFFSET="${KERNEL_OFFSET:-0x00008000}"
  RAMDISK_OFFSET="${RAMDISK_OFFSET:-0x02000000}"
  SECOND_OFFSET="${SECOND_OFFSET:-0x00f00000}"
  TAGS_OFFSET="${TAGS_OFFSET:-0x00000100}"
  PAGESIZE="${PAGESIZE:-2048}"
  HEADER_VERSION="${HEADER_VERSION:-0}"
  OS_VERSION="${OS_VERSION:-}"
  OS_PATCH_LEVEL="${OS_PATCH_LEVEL:-}"
  APPEND_SEANDROIDENFORCE="${APPEND_SEANDROIDENFORCE:-1}"
  KERNEL_IMAGE="${KERNEL_IMAGE:-}"
  DTB_IMAGE="${DTB_IMAGE:-}"
  # Header v1/v2 recovery images on non-A/B devices carry their own copy of the
  # device tree overlays. Empty = leave the field out.
  RECOVERY_DTBO_IMAGE="${RECOVERY_DTBO_IMAGE:-}"
  # Size of the recovery partition in bytes. build-bootimg.sh refuses to produce
  # a larger image. Empty = no check.
  RECOVERY_PARTITION_SIZE="${RECOVERY_PARTITION_SIZE:-}"
  # Ordered list of kernel modules /init must load before anything else, for GKI
  # devices whose clocks, USB, storage and display drivers are all modules.
  # Relative paths are resolved from the PRP root. Empty = load nothing early.
  EARLY_MODULES_FILE="${EARLY_MODULES_FILE:-}"
  # Modules prp-display loads before the GUI, such as touch drivers.
  GUI_MODULES="${GUI_MODULES:-}"
  RAMDISK_PREBUILT="${RAMDISK_PREBUILT:-}"
  RAMDISK_FORMAT="${RAMDISK_FORMAT:-auto}"
  INITRAMFS_ROOTFS="${INITRAMFS_ROOTFS:-initramfs/rootfs}"
  ROOTFS_IMAGE="${ROOTFS_IMAGE:-$HOME/.local/var/peacock/samsung-jflte.img}"
  ROOTFS_OFFSET_SECTORS="${ROOTFS_OFFSET_SECTORS:-1050624}"
  ROOTFS_SIZE_SECTORS="${ROOTFS_SIZE_SECTORS:-6811648}"
  BUSYBOX_STATIC="${BUSYBOX_STATIC:-$HOME/.local/var/peacock/busybox-cache/busybox-1.36.1-1-armv7h.pkg.tar.gz/busybox}"
  KERNEL_CONFIG="${KERNEL_CONFIG:-$HOME/.local/var/peacock/build-chroot/x86_64/build/linux-samsung-jflte-3.4.113.8-armv7/.config}"
  REQUIRE_TWRP_SBIN="${REQUIRE_TWRP_SBIN:-1}"
  ADB_PREFIX="${ADB_PREFIX:-adb}"
  FLASH_METHOD="${FLASH_METHOD:-adb-dd}"
  FASTBOOT_PREFIX="${FASTBOOT_PREFIX:-fastboot}"
  FASTBOOT_PARTITIONS="${FASTBOOT_PARTITIONS:-boot}"
  FASTBOOT_SET_ACTIVE="${FASTBOOT_SET_ACTIVE:-}"
  # Optional: refuse to flash unless `fastboot getvar product` matches (e.g.
  # daisy must be in MinKernel's fastboot, not stock ABL, for "recovery").
  FASTBOOT_REQUIRE_PRODUCT="${FASTBOOT_REQUIRE_PRODUCT:-}"
  IS_MSM="${IS_MSM:-0}"
  IS_MSM_FB_REFRESHER="${IS_MSM_FB_REFRESHER:-0}"
  IS_MSM_LK2ND_SPLIT_BOOT="${IS_MSM_LK2ND_SPLIT_BOOT:-0}"
  # Generic A/B + lk2nd split-boot layout:
  # - lk2nd lives in the first slice of "boot"
  # - actual boot image is flashed via lk2nd fastboot to "boot" (offset payload)
  FASTBOOT_AB_LK2ND_SPLIT_BOOT="${FASTBOOT_AB_LK2ND_SPLIT_BOOT:-$IS_MSM_LK2ND_SPLIT_BOOT}"
  FASTBOOT_LK2ND_PARTITION="${FASTBOOT_LK2ND_PARTITION:-lk2nd}"
  FASTBOOT_BOOT_PARTITION="${FASTBOOT_BOOT_PARTITION:-boot}"
  FASTBOOT_LK2ND_IMAGE="${FASTBOOT_LK2ND_IMAGE:-}"
  RECOVERY_BLOCK="${RECOVERY_BLOCK:-/dev/block/mmcblk0p21}"
  USB_SERIAL="${USB_SERIAL:-PRP-$TARGET_NAME}"
  USB_GADGET_PATH="${USB_GADGET_PATH:-}"
  USB_UDC_NAME="${USB_UDC_NAME:-}"
  GUI_POWER_INPUT="${GUI_POWER_INPUT:-}"
  GUI_POWER_HINT="${GUI_POWER_HINT:-}"
  GUI_POWER_CODE="${GUI_POWER_CODE:-}"
  DO_MOUNT_SUBPARTS="${DO_MOUNT_SUBPARTS:-1}"
  MOUNT_PRP_ROOTFS="${MOUNT_PRP_ROOTFS:-1}"
  ROOTFS_DEV_HINT="${ROOTFS_DEV_HINT:-}"
  PRP_MONOLITHIC_INITRAMFS="${PRP_MONOLITHIC_INITRAMFS:-0}"
  ENABLE_FB_IO="${ENABLE_FB_IO:-1}"
  USE_FB_REFRESHER_DEFAULT="${IS_MSM_FB_REFRESHER}"
  USE_FB_REFRESHER="${USE_FB_REFRESHER:-$USE_FB_REFRESHER_DEFAULT}"
  DEBUG_BOOT="${DEBUG_BOOT:-0}"
  START_TTY_SHELLS="${START_TTY_SHELLS:-1}"
  TEXT_CONSOLE_LOG="${TEXT_CONSOLE_LOG:-1}"
  SMOKE_ONLY="${SMOKE_ONLY:-0}"

  # genmirror: the on-device feather repo the installer (prp-install) pulls from.
  # Config entries, not hardcoded — override per-device .env or via env. The
  # on-device feather.conf is templated from these at rootfs-assembly time.
  GENMIRROR_URL="${GENMIRROR_URL:-https://genmirror.peacockos.org}"
  GENMIRROR_CHANNEL="${GENMIRROR_CHANNEL:-edge}"
  GENMIRROR_REPO_NAME="${GENMIRROR_REPO_NAME:-peacock-edge}"
  # On-device path to the shipped genmirror trust anchor (public key).
  GENMIRROR_PUBKEY="${GENMIRROR_PUBKEY:-/etc/feather/genmirror.pub}"

  # PRP GUI DPI scale: the UI renders at native/factor and upscales factor× so it
  # is readable + smooth on high-DPI panels. 100 = native; 200 = 2x (e.g. daisy's
  # 1080x2280). Overridable per-device .env.
  GUI_SCALE="${GUI_SCALE:-100}"

  # --- vendor firmware -------------------------------------------------------
  # Two halves, because not all of it fits in a recovery ramdisk.
  #
  # Baked in: a /lib/firmware-shaped tarball, of which only FIRMWARE_INCLUDE is
  # staged. Use this for blobs PRP cannot reconstruct on device — ones that are
  # derived rather than copied (ath10k's board-2.bin is repackaged from a raw
  # BDF; the Novatek touch firmware is renamed), so a runtime mount cannot
  # produce them. Keep the list tight: every byte lands in the boot image.
  FIRMWARE_TARBALL_URL="${FIRMWARE_TARBALL_URL:-}"
  FIRMWARE_TARBALL_SHA256="${FIRMWARE_TARBALL_SHA256:-}"
  FIRMWARE_INCLUDE="${FIRMWARE_INCLUDE:-}"
  #
  # Mounted at runtime: the large remainder, read verbatim off a stock partition
  # the device already carries. init mounts it read-only and hands it to the
  # kernel via firmware_class.path (searched before /lib/firmware), so nothing
  # needs copying. See initramfs/rootfs/usr/lib/prp/firmware-runtime.sh.
  FW_RUNTIME_PART="${FW_RUNTIME_PART:-}"
  FW_RUNTIME_SUBDIR="${FW_RUNTIME_SUBDIR:-}"
  FW_RUNTIME_FSTYPE="${FW_RUNTIME_FSTYPE:-vfat}"
  # Firmware filename of a remoteproc to start once that path is live (only for
  # cores whose PAS descriptor sets auto_boot=false). Empty = start nothing.
  FW_RUNTIME_RPROC_FW="${FW_RUNTIME_RPROC_FW:-}"
  #
  # Small fixed-path blobs that the primary runtime partition cannot provide.
  # They are copied into the baked /lib/firmware tree (the loader's fallback
  # after firmware_class.path), e.g. wcn36xx's per-device NV file on persist.
  # FW_RUNTIME_AUX_FILES is a space-separated source:destination list.
  FW_RUNTIME_AUX_PART="${FW_RUNTIME_AUX_PART:-}"
  FW_RUNTIME_AUX_SUBDIR="${FW_RUNTIME_AUX_SUBDIR:-}"
  FW_RUNTIME_AUX_FSTYPE="${FW_RUNTIME_AUX_FSTYPE:-ext4}"
  FW_RUNTIME_AUX_FILES="${FW_RUNTIME_AUX_FILES:-}"

  # --- Wi-Fi bring-up --------------------------------------------------------
  # Per-device policy, templated into /etc/prp/wifi.conf and consumed by
  # prp-net. The shared helper knows how to apply a MAC source, load a module
  # chain, and recover a wedged supplicant; it knows nothing about any specific
  # board, driver, or partition layout.
  #
  # Ordered module chain for this device's Wi-Fi stack. The module that boots a
  # remoteproc must come last. Empty = the generic cfg80211/mac80211 pair only.
  WIFI_MODULES="${WIFI_MODULES:-}"
  # One command that brings Wi-Fi up by itself, instead of the module chain, for radios
  # that need a helper. Empty = use WIFI_MODULES.
  WIFI_START_CMD="${WIFI_START_CMD:-}"
  # Network driver for prp-wifi-mtk (MediaTek WMT radios). Setting it adds the helpers
  # to the image and makes prp-wifi-mtk the start command.
  WIFI_MTK_MODULE="${WIFI_MTK_MODULE:-}"
  if [[ -n "$WIFI_MTK_MODULE" && -z "$WIFI_START_CMD" ]]; then
    WIFI_START_CMD="/usr/bin/prp-wifi-mtk"
  fi
  # 1 = shells without a password are only reachable over the USB cable. Off by
  # default, so remote access over Wi-Fi keeps working on existing devices.
  SHELLS_USB_ONLY="${SHELLS_USB_ONLY:-0}"
  # Where the per-device WLAN MAC lives, tried in order. Relative paths are
  # resolved under FW_AUX_MNT; absolute paths are used as-is. Empty = leave the
  # driver/DT address alone.
  WIFI_MAC_FILES="${WIFI_MAC_FILES:-}"
  # Byte offset of the 6-byte MAC inside each file above.
  WIFI_MAC_OFFSET="${WIFI_MAC_OFFSET:-0}"
  # Escape hatch for MACs embedded in calibration/NV data (the same blob that
  # can carry IMEI): a trusted shell snippet that prints the MAC. Runs only
  # when WIFI_MAC_FILES yields nothing. FW_AUX_MNT / FW_RUNTIME_MNT are in scope.
  WIFI_MAC_CMD="${WIFI_MAC_CMD:-}"
  # "stable" = if no source yields a valid MAC, derive a locally-administered
  # one from WIFI_MAC_SEED (or the eMMC CID / DT serial). Empty = no fallback.
  WIFI_MAC_FALLBACK="${WIFI_MAC_FALLBACK:-}"
  # Seed file for the fallback MAC. Empty = try eMMC CID, then DT serial.
  WIFI_MAC_SEED="${WIFI_MAC_SEED:-}"
  # Restart a wedged supplicant once per boot when a scan returns nothing
  # (1 = enabled, 0 = disabled). Skipped while associated.
  WIFI_SCAN_RETRY="${WIFI_SCAN_RETRY:-1}"

  # --- clock sync (optional) -------------------------------------------------
  # The installer fetches over HTTPS, which needs a valid date. Some devices
  # boot at 1970 (no writable RTC, or firmware leaves it unset), so prp-ntp
  # can sync once before the first fetch. This is a feature flag, not a
  # board-specific path: set PRP_NTP_ENABLE=0 to disable it, and override the
  # servers/timeouts per device if the defaults don't fit.
  PRP_NTP_ENABLE="${PRP_NTP_ENABLE:-1}"
  PRP_CLOCK_FLOOR="${PRP_CLOCK_FLOOR:-1704067200}" # 2024-01-01 UTC
  PRP_NTP_SERVERS="${PRP_NTP_SERVERS:-pool.ntp.org time.cloudflare.com}"
  PRP_NTP_FALLBACK_SERVERS="${PRP_NTP_FALLBACK_SERVERS:-162.159.200.1 216.239.35.0}"
  PRP_NTP_TIMEOUT="${PRP_NTP_TIMEOUT:-20}"
  PRP_NTP_FALLBACK_TIMEOUT="${PRP_NTP_FALLBACK_TIMEOUT:-10}"
}

# Write the on-device version file. /etc/prp/version is read by prpd for its
# hello reply and by the installer diagnostics. Keep it a single line.
write_prp_version() {
  local root="$1"
  [[ -n "${PRP_VERSION:-}" ]] || die "write_prp_version: PRP_VERSION not set (run load_config)"
  mkdir -p "$root/etc/prp"
  printf '%s\n' "$PRP_VERSION" >"$root/etc/prp/version"
}

# Install the profile's early module list as /etc/prp/modules.early, where /init
# reads it. Without these modules the device has no USB, storage or display, so a
# ramdisk that cannot load any of them is a build error.
stage_early_modules() {
  local root="$1" list="${EARLY_MODULES_FILE:-}" dep="" name="" total=0 missing=""
  [[ -n "$list" ]] || return 0
  [[ "$list" == /* ]] || list="$PRP_ROOT/$list"
  [[ -f "$list" ]] || die "early module list not found: $list"
  for dep in "$root"/lib/modules/*/modules.dep "$root"/usr/lib/modules/*/modules.dep; do
    [[ -s "$dep" ]] && break
  done
  [[ -s "$dep" ]] || die "early modules requested but the ramdisk has no modules.dep"

  mkdir -p "$root/etc/prp"
  sed -e 's/#.*//' -e 's/[[:space:]]//g' -e 's/\.ko$//' -e '/^$/d' "$list" \
    >"$root/etc/prp/modules.early"
  while IFS= read -r name; do
    total=$((total + 1))
    # Module file names may use - or _ for the same module.
    grep -Eq "(^|/)${name//[-_]/[-_]}\\.ko(\\.[a-z0-9]+)?:" "$dep" || missing="$missing $name"
  done <"$root/etc/prp/modules.early"
  [[ "$total" -gt 0 ]] || die "early module list is empty: $list"
  [[ -z "$missing" ]] || echo "initramfs: WARN early modules not in this kernel:$missing" >&2
  [[ "$(wc -w <<<"$missing" | tr -d '[:space:]')" -lt "$total" ]] || \
    die "none of the early modules exist in this kernel"
  echo "initramfs: $total early modules listed"
}

# Append the MinKernel-readable marker footer to a finished recovery image.
# MinKernel computes the end of the Android boot image from its header and
# reads the marker there, so the footer must start exactly at that offset.
# Keep it before any SEANDROIDENFORCE footer: Samsung aboot expects that one
# last, and the marker is still the first thing at the computed image end.
append_prp_marker() {
  local img="$1"
  [[ -n "${PRP_VERSION:-}" ]] || die "append_prp_marker: PRP_VERSION not set (run load_config)"
  printf 'PRP-MARKER-1\n%s\n' "$PRP_VERSION" >>"$img"
}

# Substitute the @PRP_*@ template tokens in a copy of /init. Single-sourced so
# the initramfs build (native /init) and the overlay build (the recovery
# re-entry copy installed as /usr/lib/prp/prp-init) can never drift apart.
# Requires load_config to have run. Arg 2 (build tag) is optional; computed from
# the pristine source /init when omitted.
substitute_prp_init() {
  local init_file="$1"
  local build_tag="${2:-}"
  if [[ -z "$build_tag" ]]; then
    local src="$PRP_ROOT/${INITRAMFS_ROOTFS:-initramfs/rootfs}/init"
    build_tag="prp-${PRP_VERSION:-dev}-$(date -u +%Y%m%d)-$(sha256sum "$src" | awk '{print substr($1,1,8)}')"
  fi
  sed -i \
    -e "s/@PRP_BUILD_TAG@/${build_tag}/g" \
    -e "s/@PRP_USB_SERIAL@/${USB_SERIAL}/g" \
    -e "s#@PRP_USB_GADGET_PATH@#${USB_GADGET_PATH}#g" \
    -e "s#@PRP_USB_UDC_NAME@#${USB_UDC_NAME}#g" \
    -e "s#@PRP_USB_NET_MODE@#${USB_NET_MODE:-rndis}#g" \
    -e "s#@PRP_USB_DEVICE_MODE_FALLBACK@#${USB_DEVICE_MODE_FALLBACK:-}#g" \
    -e "s#@PRP_SMOKE_REBOOT@#${SMOKE_REBOOT:-}#g" \
    -e "s/@PRP_ENABLE_DRM_GUI@/${ENABLE_DRM_GUI:-0}/g" \
    -e "s/@PRP_DO_MOUNT_SUBPARTS@/${DO_MOUNT_SUBPARTS}/g" \
    -e "s/@PRP_SUBPARTS_ASYNC@/${SUBPARTS_ASYNC:-0}/g" \
    -e "s/@PRP_SUBPARTS_DELAY_SECS@/${SUBPARTS_DELAY_SECS:-0}/g" \
    -e "s/@PRP_MOUNT_PRP_ROOTFS@/${MOUNT_PRP_ROOTFS}/g" \
    -e "s#@PRP_ROOTFS_DEV_HINT@#${ROOTFS_DEV_HINT}#g" \
    -e "s#@PRP_USERDATA_DEV_HINT@#${USERDATA_DEV_HINT:-}#g" \
    -e "s/@PRP_MONOLITHIC_INITRAMFS@/${PRP_MONOLITHIC_INITRAMFS}/g" \
    -e "s/@PRP_ENABLE_FB_IO@/${ENABLE_FB_IO}/g" \
    -e "s/@PRP_USE_FB_REFRESHER@/${USE_FB_REFRESHER}/g" \
    -e "s/@PRP_DEBUG_BOOT@/${DEBUG_BOOT}/g" \
    -e "s/@PRP_PROBE_DEBUG_PARTITION@/${PROBE_DEBUG_PARTITION:-1}/g" \
    -e "s/@PRP_START_TTY_SHELLS@/${START_TTY_SHELLS}/g" \
    -e "s/@PRP_TEXT_CONSOLE_LOG@/${TEXT_CONSOLE_LOG}/g" \
    -e "s/@PRP_START_SSH@/${START_SSH:-1}/g" \
    -e "s/@PRP_SMOKE_ONLY@/${SMOKE_ONLY}/g" \
    "$init_file"
}

resolve_kernel_image() {
  local kernel_pkg="${KERNEL_PACKAGE:-linux-${TARGET_NAME}}"
  local default_kernel_pkg="linux-${TARGET_NAME}"

  _candidate_matches_kernel_pkg() {
    local path="$1"
    local pkg="$2"
    local -a _parts=()
    local component=""
    local rest=""

    IFS='/' read -r -a _parts <<<"$path"
    for component in "${_parts[@]}"; do
      [[ "$component" == "${pkg}-"* ]] || continue
      rest="${component#${pkg}-}"
      [[ "$rest" =~ ^[0-9] ]] && return 0
    done
    return 1
  }

  if [[ -n "${KERNEL_IMAGE:-}" && -f "$KERNEL_IMAGE" ]]; then
    echo "$KERNEL_IMAGE"
    return 0
  fi

  # Prefer a PRP-trimmed kernel (zImage-prp) when the kernel port built one
  # (peacock-ports linux-<dev> declaring prp_kernel_config stages it beside
  # the full zImage). Recovery images want the trimmed, no-modules kernel.
  # Falls through to the full kernel below when no zImage-prp exists.
  local prp_candidates=(
    "$HOME/.local/var/peacock/build-chroot/*/build/${kernel_pkg}-[0-9]*/zImage-prp"
    "$HOME/.local/var/peacock/kernel-cache/${kernel_pkg}-[0-9]*.pkg.tar.gz/zImage-prp"
    "$HOME/.local/var/peacock/packages/*/${kernel_pkg}-[0-9]*.pkg.tar.gz/zImage-prp"
  )
  local prp_best=""
  local pp=""
  local pc
  shopt -s nullglob
  for pp in "${prp_candidates[@]}"; do
    for pc in $pp; do
      [[ -f "$pc" ]] || continue
      _candidate_matches_kernel_pkg "$pc" "$kernel_pkg" || continue
      if [[ -z "$prp_best" || "$pc" -nt "$prp_best" ]]; then
        prp_best="$pc"
      fi
    done
  done
  shopt -u nullglob
  if [[ -n "$prp_best" ]]; then
    echo "$prp_best"
    return 0
  fi

  local candidates=(
    "$HOME/.local/var/peacock/build-chroot/*/build/${kernel_pkg}-[0-9]*/zImage"
    "$HOME/.local/var/peacock/build-chroot/*/build/${kernel_pkg}-[0-9]*/Image.gz"
    "$HOME/.local/var/peacock/build-chroot/*/build/${kernel_pkg}-[0-9]*/arch/*/boot/zImage"
    "$HOME/.local/var/peacock/build-chroot/*/build/${kernel_pkg}-[0-9]*/arch/*/boot/Image.gz"
    "$HOME/.local/var/peacock/kernel-cache/${kernel_pkg}-[0-9]*.pkg.tar.gz/zImage"
    "$HOME/.local/var/peacock/kernel-cache/${kernel_pkg}-[0-9]*.pkg.tar.gz/Image.gz"
    "$HOME/.local/var/peacock/packages/*/${kernel_pkg}-[0-9]*.pkg.tar.gz/zImage"
    "$HOME/.local/var/peacock/packages/*/${kernel_pkg}-[0-9]*.pkg.tar.gz/Image.gz"
  )
  if [[ "$kernel_pkg" == "$default_kernel_pkg" ]]; then
    candidates+=("$HOME/.local/var/peacock/boot-p1.img")
  fi
  local best=""
  local pat=""
  local c
  shopt -s nullglob
  for pat in "${candidates[@]}"; do
    for c in $pat; do
      [[ -f "$c" ]] || continue
      _candidate_matches_kernel_pkg "$c" "$kernel_pkg" || continue
      if [[ -z "$best" || "$c" -nt "$best" ]]; then
        best="$c"
      fi
    done
  done
  shopt -u nullglob

  if [[ -n "$best" ]]; then
    echo "$best"
    return 0
  fi

  if [[ -d "$HOME/.local/var/peacock/build-chroot" ]]; then
    while IFS= read -r c; do
      [[ -f "$c" ]] || continue
      _candidate_matches_kernel_pkg "$c" "$kernel_pkg" || continue
      best="$c"
      break
    done < <(find "$HOME/.local/var/peacock/build-chroot" -maxdepth 6 -type f \( -name zImage -o -name Image.gz \) -path "*/${kernel_pkg}-*/*" 2>/dev/null)
    if [[ -n "$best" ]]; then
      echo "$best"
      return 0
    fi
  fi

  # Fallback: extract the kernel image from the cached .feather package
  # (kernels are feather-built now; the older candidates only knew .pkg.tar.gz).
  # Several versions can coexist in the store; pick the newest, not the first
  # glob match (e.g. r0 sorts before r1 and would silently boot a stale kernel).
  local feather_best="" fc
  shopt -s nullglob
  for c in "$HOME"/.local/var/peacock/packages/*/"${kernel_pkg}"-[0-9]*.feather; do
    [[ -f "$c" ]] || continue
    if [[ -z "$feather_best" || "$c" -nt "$feather_best" ]]; then
      feather_best="$c"
    fi
  done
  shopt -u nullglob
  if [[ -n "$feather_best" ]]; then
    local exdir="${TMPDIR:-/tmp}/prp-kernel-${kernel_pkg}"
    rm -rf "$exdir"; mkdir -p "$exdir"
    if tar -xzf "$feather_best" -C "$exdir" 2>/dev/null; then
      for k in "$exdir/files/boot/zImage" "$exdir/files/boot/Image.gz" \
               "$exdir/files/boot/zImage-prp" "$exdir/files/zImage"; do
        if [[ -f "$k" ]]; then
          echo "$k"
          return 0
        fi
      done
    fi
  fi

  die "could not resolve kernel image for package ${kernel_pkg}; set KERNEL_IMAGE in config or build ${kernel_pkg}"
}

resolve_ramdisk_image() {
  local out_dir="$1"
  if [[ -n "${RAMDISK_PREBUILT:-}" && -f "$RAMDISK_PREBUILT" ]]; then
    echo "$RAMDISK_PREBUILT"
    return 0
  fi

  local generated="$out_dir/initramfs.cpio.gz"
  local generated_lzma="$out_dir/initramfs.cpio.lzma"
  case "$RAMDISK_FORMAT" in
    lzma)
      [[ -f "$generated_lzma" ]] && { echo "$generated_lzma"; return 0; }
      [[ -f "$generated" ]] && { echo "$generated"; return 0; }
      ;;
    gzip|gz)
      [[ -f "$generated" ]] && { echo "$generated"; return 0; }
      [[ -f "$generated_lzma" ]] && { echo "$generated_lzma"; return 0; }
      ;;
    auto|*)
      [[ -f "$generated_lzma" ]] && { echo "$generated_lzma"; return 0; }
      [[ -f "$generated" ]] && { echo "$generated"; return 0; }
      ;;
  esac

  die "could not resolve ramdisk image; run 'make initramfs' or set RAMDISK_PREBUILT"
}
