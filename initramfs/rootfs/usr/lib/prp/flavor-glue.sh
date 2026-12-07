#!/bin/sh
# Shared Peacock flavor glue for PRP.
#
# A flavor must signal /run/peacock/flavor-ready once its init finishes
# booting; peacock-init uses that marker to tell "booted OK" from "hung" (and
# drops to recovery on a timeout). The service is init-aware so a flavor keeps
# its own init: systemd gets a oneshot unit, openrc an init.d service, runit a
# supervised sv. /run is bind-mounted into the flavor by peacock-init, so the
# path is live.
#
# Used by both prp-install (fresh install) and prp-flavor (adding a flavor to
# an existing system), so the two paths cannot drift.

# Callers (prp-install/prp-flavor) may provide a log() that speaks the GUI line
# protocol; otherwise print to stderr so the library also works standalone.
prp_flavor_log() {
	if type log >/dev/null 2>&1; then
		log "$*"
	else
		printf '%s\n' "$*" >&2
	fi
}

# --- nested blueprint protocol isolation --------------------------------------
# prp-install and `peacock-oobe --apply` use the SAME STEP/PROGRESS/LOG/DONE/
# ERROR line protocol. A child's DONE must never reach the GUI raw: the wizard
# treats it as the whole installer finishing, closes the pipe, and the parent
# dies on its next write (historically before step 4c, leaving an unbootable
# half-install). Run nested protocol children through this translator instead.
# PROGRESS is rescaled into [start,end]; every other line is logged with a
# label (so nested STEP/ERROR/DONE cannot alter the parent's state), and the
# child's exit status is returned for the caller to act on.
prp_protocol_log() {
	if type log >/dev/null 2>&1; then
		log "$*"
	else
		printf '%s\n' "$*" >&2
	fi
}

prp_protocol_progress() {
	if type progress >/dev/null 2>&1; then
		progress "$1"
	fi
}

# Usage: prp_run_protocol <label> <start> <end> -- <command...>
prp_run_protocol() {
	local label start end rcfile rc line pct
	label="$1"; start="$2"; end="$3"
	shift 3
	[ "${1:-}" = "--" ] && shift
	rcfile="${TMPDIR:-/tmp}/prp-protocol-rc.$$"
	rm -f "$rcfile"
	( "$@" 2>&1; printf '%s\n' "$?" > "$rcfile" ) | while IFS= read -r line; do
		case "$line" in
			PROGRESS\ *)
				pct="${line#PROGRESS }"
				case "$pct" in ''|*[!0-9]*) pct=0 ;; esac
				[ "$pct" -le 100 ] || pct=100
				prp_protocol_progress $((start + pct * (end - start) / 100))
				;;
			*) prp_protocol_log "$label: $line" ;;
		esac
	done
	rc="$(cat "$rcfile" 2>/dev/null || echo 1)"
	rm -f "$rcfile"
	return "$rc"
}

apply_flavor_glue() {
	local froot
	froot="$1"
	# Check BOTH systemd paths — peacock-init's flavorInitProfile does, and a flavor that is
	# systemd-shaped to the supervisor but not to us would silently get no ready signal.
	if [ -e "$froot/usr/lib/systemd/systemd" ] || [ -e "$froot/lib/systemd/systemd" ]; then
		prp_flavor_log "flavor glue: systemd flavor-ready unit"
		mkdir -p "$froot/etc/systemd/system/multi-user.target.wants"
		cat > "$froot/etc/systemd/system/peacock-flavor-ready.service" <<'EOF'
[Unit]
Description=Signal the Peacock base that this flavor finished booting

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'mkdir -p /run/peacock && : > /run/peacock/flavor-ready 2>/dev/null || true'

[Install]
WantedBy=multi-user.target
EOF
		ln -sf ../peacock-flavor-ready.service \
			"$froot/etc/systemd/system/multi-user.target.wants/peacock-flavor-ready.service"
	elif [ -e "$froot/sbin/openrc-run" ] || [ -e "$froot/usr/bin/openrc-run" ] || [ -e "$froot/sbin/openrc" ]; then
		prp_flavor_log "flavor glue: openrc flavor-ready service"
		mkdir -p "$froot/etc/init.d" "$froot/etc/runlevels/default"
		cat > "$froot/etc/init.d/peacock-flavor-ready" <<'EOF'
#!/sbin/openrc-run
description="Signal the Peacock base that this flavor finished booting"
depend() { after *; }
start() { mkdir -p /run/peacock; : > /run/peacock/flavor-ready 2>/dev/null || true; }
EOF
		chmod 755 "$froot/etc/init.d/peacock-flavor-ready"
		ln -sf /etc/init.d/peacock-flavor-ready \
			"$froot/etc/runlevels/default/peacock-flavor-ready"
	elif [ -d "$froot/etc/runit" ] || [ -e "$froot/usr/bin/runsvdir" ] || [ -e "$froot/sbin/runit-init" ]; then
		prp_flavor_log "flavor glue: runit flavor-ready service"
		mkdir -p "$froot/etc/sv/peacock-flavor-ready" "$froot/etc/runit/runsvdir/default"
		# runit restarts any service whose run script exits, so signal once and then idle rather
		# than churning. (`sleep infinity` isn't portable to busybox sleep — loop instead.)
		cat > "$froot/etc/sv/peacock-flavor-ready/run" <<'EOF'
#!/bin/sh
exec 2>&1
mkdir -p /run/peacock
: > /run/peacock/flavor-ready 2>/dev/null || true
while :; do sleep 3600; done
EOF
		chmod 755 "$froot/etc/sv/peacock-flavor-ready/run"
		ln -sf /etc/sv/peacock-flavor-ready \
			"$froot/etc/runit/runsvdir/default/peacock-flavor-ready"
	else
		prp_flavor_log "WARN: flavor glue: no systemd/openrc/runit detected in $froot; flavor-ready signal NOT installed — the base will treat this flavor as hung after 90s and drop to recovery"
	fi
}
