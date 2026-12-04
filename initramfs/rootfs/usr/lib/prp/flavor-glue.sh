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
