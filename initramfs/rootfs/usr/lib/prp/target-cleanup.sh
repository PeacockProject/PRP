#!/bin/sh
# Shared target-container cleanup for prp-install.
#
# PRP's init mounts the existing PeacockOS container's nested partitions
# through loop devices. Rewriting the backing partition while those loop
# mounts stay active aliases old and new filesystem writes and corrupts the
# target, so release every mount and loop backed by the target first.
#
# PRP_SYS_BLOCK_DIR / PRP_PROC_MOUNTS exist for host-side regression tests.

release_target_loops() {
	rel_target="$1"
	rel_target_base="${rel_target##*/}"
	rel_sysblock="${PRP_SYS_BLOCK_DIR:-/sys/class/block}"
	rel_procmounts="${PRP_PROC_MOUNTS:-/proc/mounts}"
	rel_loops=""

	umount "${PEACOCK_BOOT_MNT:-/mnt/peacock_boot}" 2>/dev/null || true
	umount "${PEACOCK_ROOT_MNT:-/mnt/peacock_root}" 2>/dev/null || true
	umount "$TARGET_MNT/boot" 2>/dev/null || true
	umount "$TARGET_MNT" 2>/dev/null || true

	for rel_sys in "$rel_sysblock"/loop*/loop/backing_file; do
		[ -r "$rel_sys" ] || continue
		rel_backing="$(cat "$rel_sys" 2>/dev/null || true)"
		[ -n "$rel_backing" ] || continue
		rel_backing_base="${rel_backing##*/}"
		[ "$rel_backing" = "$rel_target" ] || [ "$rel_backing_base" = "$rel_target_base" ] || continue
		rel_name="${rel_sys#"$rel_sysblock"/}"
		rel_name="${rel_name%%/*}"
		rel_loops="$rel_loops /dev/$rel_name"
	done

	for rel_dev in $rel_loops; do
		rel_mounts="$(awk -v d="$rel_dev" '
			$1 == d || $1 ~ ("^" d "p[0-9]+$") || $1 ~ ("^" d "s[0-9]+$") { print $2 }
		' "$rel_procmounts" 2>/dev/null | sort -r || true)"
		for rel_mnt in $rel_mounts; do
			umount "$rel_mnt" 2>/dev/null || true
		done
	done

	for rel_dev in $rel_loops; do
		rel_mounts="$(awk -v d="$rel_dev" '
			$1 == d || $1 ~ ("^" d "p[0-9]+$") || $1 ~ ("^" d "s[0-9]+$") { print $2 }
		' "$rel_procmounts" 2>/dev/null || true)"
		[ -z "$rel_mounts" ] || fail "Could not unmount container filesystem on $rel_dev."
		busybox losetup -d "$rel_dev" 2>/dev/null || true
		if [ -s "$rel_sysblock/${rel_dev##*/}/loop/backing_file" ]; then
			fail "Could not detach loop device $rel_dev backed by $rel_target."
		fi
	done
}
