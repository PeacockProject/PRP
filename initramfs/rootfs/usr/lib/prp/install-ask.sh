#!/bin/sh
# Shared locking + desktop ask-channel helpers for prp-install.
#
# Sourced by prp-install, and sourced directly by the host regression tests.

PRP_INSTALL_LOCK_FILE="${PRP_INSTALL_LOCK:-/run/prp-install.lock}"
PRP_ASK_ENABLED="${PRP_INSTALL_ASK:-0}"
PRP_CLOCK_ASKED=0
PRP_LOCAL_PKG_DIR=""
PRP_GENMIRROR_PUBKEY="${PRP_GENMIRROR_PUBKEY:-/etc/feather/genmirror.pub}"

# prp_download_fail <message>: fail a download/install step, adding context
# when desktop internet forwarding was carrying the network traffic.
prp_download_fail() {
	if [ -n "${http_proxy:-}${https_proxy:-}${HTTP_PROXY:-}${HTTPS_PROXY:-}" ]; then
		fail "$1 (desktop internet forwarding was active; if the USB cable disconnected, reconnect and retry)"
	fi
	fail "$1"
}

# prp_install_lock: acquire an exclusive non-blocking flock on the install
# lock so direct GUI wizards and prpd-driven installs never overlap. Calls the
# caller's fail() with an ERROR protocol line on contention.
prp_install_lock() {
	lock_dir="$(dirname "$PRP_INSTALL_LOCK_FILE")"
	[ -d "$lock_dir" ] || mkdir -p "$lock_dir" 2>/dev/null || true
	if ! exec 9>"$PRP_INSTALL_LOCK_FILE" 2>/dev/null; then
		fail "Could not open install lock $PRP_INSTALL_LOCK_FILE."
	fi
	if command -v flock >/dev/null 2>&1; then
		flock -n 9 || fail "Another installation is already running."
	elif [ -x "${BB:-/usr/bin/busybox}" ] || [ -x /sbin/busybox ] || [ -x /bin/busybox ]; then
		bb_lock="${BB:-}"
		[ -n "$bb_lock" ] || bb_lock=/sbin/busybox
		[ -x "$bb_lock" ] || bb_lock=/usr/bin/busybox
		[ -x "$bb_lock" ] || bb_lock=/bin/busybox
		"$bb_lock" flock -n 9 || fail "Another installation is already running."
	else
		fail "flock is not available to guard the installation."
	fi
}

# prp_install_ask_init: when PRP_INSTALL_ASK=1, duplicate the real protocol
# stdout on fd 4. ask_request is called inside $(...), where fd 1 is the
# capture pipe; ASK lines must go to the real stdout (fd 4) instead.
prp_install_ask_init() {
	PRP_ASK_ENABLED="${PRP_INSTALL_ASK:-0}"
	if [ "$PRP_ASK_ENABLED" = "1" ]; then
		exec 4>&1
	fi
}

# ask_request <kind> [payload]: print an ASK line to the real protocol stdout
# (fd 4) and print the OK value (if any) on stdout, or fail when the desktop
# replies NO / closes the channel (fd 3).
ask_request() {
	[ "$PRP_ASK_ENABLED" = "1" ] || return 1
	if [ -n "${2:-}" ]; then
		printf 'ASK %s %s\n' "$1" "$2" >&4
	else
		printf 'ASK %s\n' "$1" >&4
	fi
	IFS= read -r ask_reply <&3 || ask_reply=NO
	case "$ask_reply" in
		OK) return 0 ;;
		OK\ *) printf '%s' "${ask_reply#OK }"; return 0 ;;
		*) return 1 ;;
	esac
}

# One-shot clock sync before an HTTPS fetch. prp-ntp owns the feature flag and
# config; it prints disabled|valid <epoch>|synced <epoch>|failed. Best-effort:
# a blocked NTP port must not stop the install; the fetch reports the real error.
clock_is_valid() {
	if command -v prp-ntp >/dev/null 2>&1; then
		ntp_status="$(prp-ntp status 2>/dev/null || true)"
		case "$ntp_status" in
			*clock=valid*) return 0 ;;
		esac
	fi
	return 1
}

sync_clock() {
	ntp_state=""
	if command -v prp-ntp >/dev/null 2>&1; then
		ntp_state="$(prp-ntp sync 2>/dev/null || true)"
	fi
	case "$ntp_state" in
		synced\ *) log "clock synced via NTP"; return 0 ;;
		valid\ *) return 0 ;;
	esac
	if clock_is_valid; then
		return 0
	fi
	# The device clock still looks wrong. When prpd owns the install, ask the
	# desktop for its time (which applies it before replying OK).
	if [ "$PRP_ASK_ENABLED" = "1" ] && [ "$PRP_CLOCK_ASKED" = "0" ]; then
		PRP_CLOCK_ASKED=1
		if ask_clock_value="$(ask_request clock "")"; then
			log "clock synced from desktop${ask_clock_value:+ ($ask_clock_value)}"
			return 0
		fi
		log "WARN: desktop did not supply a clock"
	fi
	case "$ntp_state" in
		disabled) : ;;
		*) log "WARN: clock sync failed; continuing" ;;
	esac
}

# ---- forwarded package directory ---------------------------------------------
# Desktop-supplied packages are extracted by prpd into a directory referenced by
# the ASK packages reply. Each archive has a sidecar .sig that ftr verifies when
# installed as a local archive. order.txt, when present, lists the archive names
# in dependency order; otherwise install every *.feather in sorted order.
local_pkg_archives() {
	dir="$1"
	set --
	if [ -f "$dir/order.txt" ]; then
		while IFS= read -r pkg_name || [ -n "$pkg_name" ]; do
			pkg_name="$(printf '%s' "$pkg_name" | tr -d '\r')"
			case "$pkg_name" in ''|.*|*/*) continue ;; esac
			[ -f "$dir/$pkg_name" ] && set -- "$@" "$dir/$pkg_name"
		done < "$dir/order.txt"
	fi
	if [ $# -eq 0 ]; then
		for pkg_file in "$dir"/*.feather; do
			[ -f "$pkg_file" ] && set -- "$@" "$pkg_file"
		done
	fi
	[ $# -gt 0 ] || return 1
	printf '%s\n' "$@"
}

# prp_local_pkg_pubkey: print the public key for verifying desktop-forwarded
# local archives. ftr has no repo pin for local files and falls back to its
# built-in placeholder key unless $FTR_PUBKEY or its keyring supplies one, so
# prp-install passes the same genmirror trust anchor that feather.conf pins.
prp_local_pkg_pubkey() {
	if [ -n "${FTR_PUBKEY:-}" ]; then
		[ -r "$FTR_PUBKEY" ] || return 1
		printf '%s\n' "$FTR_PUBKEY"
		return 0
	fi
	[ -r "$PRP_GENMIRROR_PUBKEY" ] || return 1
	printf '%s\n' "$PRP_GENMIRROR_PUBKEY"
}

local_packages_valid() {
	dir="$1"
	[ -d "$dir" ] || return 1
	local_pkg_archives "$dir" >/dev/null 2>&1
}

request_forwarded_packages() {
	[ "$PRP_ASK_ENABLED" = "1" ] || return 1
	[ -n "$PRP_LOCAL_PKG_DIR" ] && return 0
	pkg_list=""
	for p in $BASE_PKGS; do
		pkg_list="${pkg_list:+$pkg_list }$p"
	done
	[ -n "$pkg_list" ] || return 1
	if pkg_dir="$(ask_request packages "$pkg_list")"; then
		if [ "$pkg_dir" = "mirror" ]; then
			:
		elif local_packages_valid "$pkg_dir"; then
			PRP_LOCAL_PKG_DIR="$pkg_dir"
			log "using forwarded package set from desktop: $pkg_dir"
			return 0
		else
			log "WARN: forwarded package directory is empty or invalid: $pkg_dir"
		fi
	fi
	log "desktop did not supply packages; falling back to the mirror"
	return 1
}
