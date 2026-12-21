# PRP (Peacock Recovery Project)

PRP is the recovery environment **and** the on-device installer for PeacockOS.
It boots from a recovery partition (or a container / GRUB setup), brings up a
framebuffer GUI, USB networking, adb/SSH, and partition tools, and installs the
same base/flavor layout that the desktop build path writes.

The build system is intentionally standalone: `make` + shell scripts, no
Soong/manifests or Android build graph, and no runtime dependency on the
Peacock package graph. `peacock-ports` wraps the result as `prp-<device>`
recovery ports for the flash-set path.

## What it does

- **Recovery.** A self-contained initramfs with the PRP GUI, a framebuffer
  console, adb, USB/RNDIS networking, SSH/SCP, partition and filesystem tools,
  `ramoops` inspection, and rescue shells. `peacock-init` also falls back into
  this recovery environment when the active flavor crashes or misses
  `/run/peacock/flavor-ready`.
- **Install.** The GUI install wizard drives `prp-install`, which writes a
  nested GPT inside the selected container partition, installs the Peacock
  base and the device package at `/`, lays the selected distro flavor down
  under `/flavors/<flavor>` from its signed `install.toml` blueprint, and
  stages the boot assets.
- **Debug.** `DEBUG_BOOT=1` skips the GUI and brings up the RNDIS/serial shell
  early, before the graphical session.

## Install model

`prp-install` installs into a **container partition** selected in the wizard.
Inside that container it writes a nested GPT:

- `peacock_boot` — ext2, label `BOOT`; kernel, initramfs, DTB, and extlinux.
- `peacock_root` — ext4, label `ROOT`; Peacock base at `/`, flavor under
  `/flavors/<flavor>`.

The six steps are:

1. **Check network.** Refuse to continue without a working connection.
2. **Resolve packages.** Pre-flight `ftr sync` against genmirror before
   anything destructive happens.
3. **Prepare the target.** Write the nested GPT, format `peacock_boot` and
   `peacock_root`, and mount them.
4. **Install the system.**
   - `ftr install` `peacock-base` + `device-<codename>` at `/`.
   - `peacock-oobe --apply --kind install` fetches the signed
     `blueprints/<channel>/<flavor>/install.toml` and extracts the flavor base
     under `/flavors/<flavor>`.
   - Write `/etc/peacock/active-flavor`, the base-owned trees, `/sbin/init` →
     `peacock-init`, `/etc/fstab`, busybox links, and run `depmod`.
5. **Install the bootloader.**
   - `prp-boot-target` resolves `boot` / `boot_<slot>` and `prp-install`
     exports it as `PEACOCK_BOOT_DEV`. The `lk2nd` / `minkernel` package
     post-install hooks flash their staged image only when that target is set;
     an off-device install just stages the file.
   - `prp-install-bootloader` runs `peacock-mkinitfs` for the installed base
     and stages kernel + initramfs + DTB + `extlinux.conf` into
     `peacock_boot`. lk2nd reads that extlinux config from the container;
     nothing outside the container (`boot_a` / lk2nd) is touched.
6. **Save network for first boot.** Only the connected Wi-Fi is carried over.
   Account, hostname, desktop, display manager, and timezone are asked by the
   first-boot OOBE, not by the installer.

`prp-install --dry-run` simulates every step without formatting or installing.

## Layout

| Path | Purpose |
|---|---|
| `configs/*.env` | per-target boot-image geometry, kernel, flash method, and quirks |
| `initramfs/rootfs/` | minimal busybox initramfs, `init`, `prp-install`, `prp-install-bootloader`, `prp-boot-target`, `prp-net`, … |
| `overlay/rootfs/` | template for the split `PRP_ROOTFS` overlay (config + wrappers) |
| `gui/` | LVGL GUI and the install wizard |
| `scripts/` | `build-initramfs.sh`, `build-bootimg.sh`, `assemble-rootfs-feather.sh`, `build-overlay.sh`, `build-gui.sh`, `build-gui-host.sh`, `sync-runtime-assets.sh`, `flash-recovery.sh`, … |
| `Makefile` | `TARGET` / `CONFIG` / `OUT_DIR` entry points |

The PRP rootfs is feather-built. `assemble-rootfs-feather.sh` collects the
shared ports' prebuilt `.feather` packages (`busybox`, `dropbear`,
`util-linux-prp`, `e2fsprogs-prp`, `wpa_supplicant`, `peacock-splash`,
`feather`, `peacock-mkinitfs`, `peacock-init-wrapper`, `mkbootimg`), packs the
PRP GUI and runtime, generates the `prp-base` meta package, and `ftr install`s
the dependency closure into a staging root. There is no hand-maintained binary
rootfs.

Monolithic configs (`PRP_MONOLITHIC_INITRAMFS=1`) embed that staging root into
the initramfs. Split configs keep it as a separate `PRP_ROOTFS` ext4 image
(`make overlay`), which the initramfs mounts at boot.

## Targets

`configs/` currently ships five targets. `jflte` is the default.

| Target | Device | Notes |
|---|---|---|
| `jflte` | Samsung Galaxy S4 (MSM8960) | `adb-dd` flash; split `PRP_ROOTFS`; PRP target name is `jflte`, device port is `samsung-jflte` |
| `xiaomi-daisy` | Xiaomi Mi A2 Lite (MSM8953) | fastboot; A/B lk2nd split boot; monolithic; PRP kernel is the `linux-xiaomi-daisy-prp` subpackage |
| `oppo-a16` | OPPO A16 (MT6765) | `adb-dd`; monolithic |
| `xiaomi-ginkgo` | Xiaomi Redmi Note 8 (SM6125) | fastboot to `recovery`; monolithic; separate `linux-xiaomi-ginkgo-prp` port; no lk2nd |
| `qemu-x86_64` | QEMU x86_64 | GRUB + monolithic initramfs; no recovery partition; build the initramfs, not a recovery image |

> The install path resolves `device-<codename>` from the PRP target's
> `DEVICE_CODENAME`. `xiaomi-daisy`, `oppo-a16`, and `xiaomi-ginkgo` match
> their device ports. `jflte` still uses the PRP target name `jflte` while the
> device port is `samsung-jflte`, so on-device install for jflte needs that
> mapping aligned first.

### Wi-Fi bring-up

`prp-net` is device-agnostic: a port declares its policy in
`configs/<target>.env`, and `assemble-rootfs-feather.sh` templates it into
`/etc/prp/wifi.conf`. No board or driver is named in the shared helper.

| Knob | Meaning |
|---|---|
| `WIFI_MODULES` | Ordered module chain. The module that boots a remoteproc goes last. Empty = `cfg80211 mac80211`. |
| `WIFI_MAC_FILES` | Space-separated raw 6-byte MAC sources, tried in order. Relative paths resolve under `FW_AUX_MNT`; absolute paths are used as-is. Empty = leave the driver/DT address alone. |
| `WIFI_MAC_OFFSET` | Byte offset of the 6-byte MAC in each file (default 0). |
| `WIFI_MAC_CMD` | Trusted shell snippet that prints the MAC, for calibration/NV data (often the same blob as the IMEI) where a fixed offset is not enough. Runs only when `WIFI_MAC_FILES` yields nothing; `FW_AUX_MNT`/`FW_RUNTIME_MNT` are in scope. |
| `WIFI_MAC_FALLBACK` | `stable` = derive a locally-administered MAC from `WIFI_MAC_SEED`/eMMC CID/DT serial when no source works. Empty = no fallback. |
| `WIFI_MAC_SEED` | Seed file for the fallback MAC. Empty = eMMC CID, then DT serial. |
| `WIFI_SCAN_RETRY` | Restart a wedged supplicant once per boot when a scan returns nothing (default 1). Skipped while associated. |

A zero `wlan*` MAC is a common porting issue: mac80211 uses the DT
`local-mac-address` if present and otherwise leaves the address at
`00:00:00:00:00:00`, which makes `IFF_UP` fail. Bootloaders generally do not
know the Wi-Fi MAC — it is vendor calibration/NV data, often stored alongside
the IMEI — so point `WIFI_MAC_FILES` at the partition that holds it, or
`WIFI_MAC_CMD` at a parser when the layout is not a fixed 6-byte field. Relative
paths need `FW_RUNTIME_AUX_PART`, which mounts that partition at `FW_AUX_MNT`;
use an absolute path if another mechanism already mounted it. Both are trusted
build-time profile content, not user input.

### Clock sync

HTTPS fetches need a valid date, and not every target starts with one. `prp-ntp`
is an optional one-shot NTP sync, separate from `prp-net`: `prp-install` and
`prp-flavor` call it before their first fetch, and it exits without touching the
clock when disabled or already valid. `PRP_NTP_ENABLE=0` (or `--no-ntp`) turns
it off; the environment overrides the generated `/etc/prp/ntp.conf`.

| Knob | Meaning |
|---|---|
| `PRP_NTP_ENABLE` | `1` = sync before HTTPS fetches (default); `0` = disabled. |
| `PRP_NTP_SERVERS` | Space-separated primary servers (default `pool.ntp.org time.cloudflare.com`). |
| `PRP_NTP_FALLBACK_SERVERS` | Space-separated anycast/fallback servers used if the primary names fail. |
| `PRP_NTP_TIMEOUT` / `PRP_NTP_FALLBACK_TIMEOUT` | Per-attempt timeouts in seconds. |
| `PRP_CLOCK_FLOOR` | Epoch at or above which the clock is considered valid (default 2024-01-01). |

## Building a recovery image

Quick start (standalone):

```sh
cd PRP
make sync-assets TARGET=jflte
make check-kernel TARGET=jflte
make initramfs TARGET=jflte
make bootimg TARGET=jflte
make backup-recovery TARGET=jflte
make flash-recovery TARGET=jflte
```

Artifacts land in `PRP/out/<target>/`:

- `initramfs.cpio.gz`
- `prp-<target>-recovery.img`
- `prp-rootfs.img` for split configs (built with `make overlay`)

Override `TARGET`, `CONFIG=/abs/path/to/device.env`, or `OUT_DIR`.

For Xiaomi Mi A2 Lite:

```sh
cd PRP
make initramfs TARGET=xiaomi-daisy
make bootimg TARGET=xiaomi-daisy
make flash-recovery TARGET=xiaomi-daisy
```

`make sync-assets` pulls the adbd runtime from connected TWRP and
partition-management tools (`dmsetup`, `partx`, `e2fs*`, …) from the local
rootfs image. `make check-kernel` validates the options the nested
subpartition flow needs (`CONFIG_EFI_PARTITION`, `CONFIG_BLK_DEV_LOOP`,
`CONFIG_BLK_DEV_DM`, `CONFIG_EXT4_FS`).

## GUI simulator

The LVGL UI can run on the host with SDL2:

```sh
make gui-host TARGET=jflte        # build + run
make gui-host-build TARGET=jflte  # build only
```

This needs SDL2 development headers/libs (`pkg-config --exists sdl2`).
`GUI_HOST_RUN=0` builds without launching.

## Debug boot

Skip the GUI and bring up the RNDIS/serial shell early:

```sh
make initramfs TARGET=xiaomi-daisy DEBUG_BOOT=1
make bootimg TARGET=xiaomi-daisy DEBUG_BOOT=1
```

A release image still allows the runtime debug flag, but the unauthenticated
telnet/raw shell is gated on `DEBUG_BOOT`.

## PRP SSH/SCP

- Start SSH from the PRP GUI (`Start SSH`) or run `/usr/bin/prp-svc-ssh` on
  the device.
- For file transfers, use `scp`, `sftp`, or the PRP wrapper.

```sh
scp ./local.file root@172.16.42.1:/tmp/remote.file
PRP/scripts/prp-scp.sh root@172.16.42.1:/tmp/remote.file ./local.file
```

For older PRP images without the SFTP server, pass `-O` to `scp` or append
`-O` to the wrapper command.

## A/B devices using the lk2nd split-boot layout

Set these in the device config:

- `FASTBOOT_AB_LK2ND_SPLIT_BOOT=1`
- `FASTBOOT_BOOT_PARTITION=boot`
- `FASTBOOT_LK2ND_PARTITION=lk2nd`

In this mode `flash-recovery` requires lk2nd fastboot (it must expose
`partition-size:lk2nd`).

Keep Qualcomm/MSM quirks explicit:

- `IS_MSM=1` for Qualcomm/MSM targets
- `IS_MSM_FB_REFRESHER=1` only when `msm-fb-refresher` applies
- `IS_MSM_LK2ND_SPLIT_BOOT=1` only when the device uses the lk2nd split-boot
  layout

These flags keep the generic PRP paths platform-neutral while enabling the
MSM-specific helpers from the profile.

## peacock-ports integration

The flash-set path (used by Peacock GUI) builds the bootloader and PRP
recovery through `prp-<device>` ports. A recovery port runs the same Makefile
targets and installs the result at
`/usr/share/peacock/recovery/prp-<device>-recovery.img` (plus
`prp-<device>-rootfs.img` when a split overlay is packaged). PRP is not built
by `peacock build` alone; that command produces the system disk image and
`boot.img`.

The on-device installer and Peacock GUI share the base/flavor model:
`peacock-base` + `device-<codename>` at `/`, and the selected flavor under
`/flavors/<flavor>`. The flavor's `install.toml` is the single source of truth
for how its rootfs is fetched, verified, and extracted.
