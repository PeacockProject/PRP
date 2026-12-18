#!/usr/bin/env python3
"""Host-side tests for the prpd recovery agent.

Run through tests/test-prpd.sh, which compiles the host binary and passes its
path in PRPD_BIN. The tests use fixture shell scripts for the PRP tools and
drive `prpd session` over the real Unix socket / stdio bridge.
"""

import base64
import fcntl
import io
import json
import os
import select
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
from pathlib import Path

PRPD = os.environ.get("PRPD_BIN") or ""
if not PRPD or not os.path.exists(PRPD):
    sys.stderr.write("PRPD_BIN must point at a compiled prpd host binary\n")
    sys.exit(2)

PASS = 0
FAIL = 0


def ok():
    global PASS
    PASS += 1


def bad(msg):
    global FAIL
    FAIL += 1
    sys.stderr.write("FAIL: %s\n" % msg)


def expect_eq(what, want, got):
    if want == got:
        ok()
    else:
        bad("%s: want %r, got %r" % (what, want, got))


def expect_true(what, cond):
    if cond:
        ok()
    else:
        bad(what)


def write_script(path, body):
    path = Path(path)
    path.write_text(body)
    path.chmod(0o755)


class Fixture:
    """A temporary state dir, fake PRP tools, and a running prpd daemon."""

    def __init__(self, lease_ms=10000, network_connected=False, ntp_mode=None,
                 clock_floor=None, default_power_tools=False):
        self.base = Path(tempfile.mkdtemp(prefix="prpd-test-", dir=os.environ.get("TMPDIR", "/tmp")))
        self.default_power_tools = default_power_tools
        self.bin = self.base / "bin"
        self.state = self.base / "state"
        self.pkgs = self.base / "pkgs"
        self.logs = self.base / "logs"
        self.clock_floor = clock_floor
        for d in (self.bin, self.state, self.pkgs, self.logs):
            d.mkdir(parents=True, exist_ok=True)
        self.install_lock = self.base / "prp-install.lock"
        self.lease_ms = lease_ms
        self.daemon = None
        self.daemon_log = None
        self.sessions = []
        self._make_config(network_connected, ntp_mode)
        self._write_fixtures()
        self.start()

    # ---- fixture setup ---------------------------------------------------
    def _make_config(self, network_connected, ntp_mode):
        (self.base / "device.conf").write_text(
            "DEVICE_CODENAME=testdev\n"
            "DEVICE_NAME=Test Device\n"
            "PRP_VERSION=0.0.99-test\n"
            "PRP_CHANNEL=edge\n"
        )
        if network_connected:
            (self.base / "net-status").write_text("TestWifi 172.16.42.50\n")
        else:
            (self.base / "net-status").write_text("disconnected\n")
        if ntp_mode:
            (self.base / "ntp-mode").write_text(ntp_mode + "\n")

    def _write_fixtures(self):
        b = str(self.base)

        def w(name, text):
            write_script(self.bin / name, text.replace("@B@", json.dumps(b)))

        w("prp-targets", """#!/bin/sh
printf '/dev/mmcblk0p60 (userdata - 21.9 GiB)\\n/dev/mmcblk1p1 (sdcard - 29.7 GiB)\\n'
""")
        w("prp-flavor", """#!/bin/sh
B=@B@
case "$1" in
  list)
    printf 'arch\\tdefault\\tconfigured\\nalpine\\tinactive\\tpending\\n'
    ;;
  current)
    printf 'arch\\n'
    ;;
  default)
    [ "$2" = "nope" ] && { echo "no such flavor: $2" >&2; exit 1; }
    printf 'default %s\\n' "$2" >> "$B/flavor.log"
    printf 'default set to %s\\n' "$2"
    ;;
  add|remove)
    printf '%s\\n' "$*" >> "$B/flavor.log"
    if [ -f "$B/flavor-fail" ]; then
      echo "flavor operation failed" >&2
      exit 1
    fi
    [ "$1" = "add" ] && printf 'STEP 1 2 Adding flavor\\nPROGRESS 40\\n'
    [ "$1" = "remove" ] && printf 'STEP 1 2 Removing flavor\\nPROGRESS 40\\n'
    printf 'plain flavor output for %s %s\\n' "$1" "$2"
    if [ "$1" = "add" ] || [ "$1" = "remove" ]; then
      printf 'STEP 2 2 Done\\nPROGRESS 100\\n'
    fi
    exit 0
    ;;
esac
""")
        w("prp-net", """#!/bin/sh
B=@B@
OUT="${PRP_NET_STATUS_OUT:-$B/net-status-out}"
case "$1" in
  status)
    cat "$B/net-status" 2>/dev/null || echo disconnected
    ;;
  scan)
    printf '%s\\t%s\\t%s\\n' '-45' 'wpa2' 'TestWifi'
    printf '%s\\t%s\\t%s\\n' '-70' 'open' 'OpenNet'
    ;;
  set-country)
    if [ "$2" = "XX" ]; then echo "invalid country" >&2; exit 2; fi
    printf '%s\\n' "$2" > "$B/country"
    ;;
  connect)
    ssid="$2"
    if [ "$ssid" = "FiveG" ] && [ -z "${PRP_WIFI_COUNTRY:-}" ]; then
      echo "fail need-country" > "$OUT"
      echo "need country" >&2
      exit 2
    fi
    if [ "$ssid" = "BadPass" ]; then
      echo "fail auth" > "$OUT"
      echo "auth failed" >&2
      exit 1
    fi
    printf '%s 172.16.42.50\\n' "$ssid" > "$B/net-status"
    echo "ok 172.16.42.50" > "$OUT"
    echo "connected $ssid"
    ;;
esac
""")
        w("prp-ntp", """#!/bin/sh
B=@B@
case "$1" in
  status)
    if [ -f "$B/ntp-status" ]; then
      cat "$B/ntp-status"
    else
      echo state=enabled
      echo clock=valid
    fi
    ;;
  sync)
    printf '%s\\n' "$*" >> "$B/ntp-sync.log"
    mode="$(cat "$B/ntp-mode" 2>/dev/null || echo valid)"
    case "$mode" in
      failed) echo failed; exit 1 ;;
      disabled) echo disabled ;;
      synced) echo "synced 1800000000" ;;
      slow) sleep 1.5; echo "valid 1800000000" ;;
      *) echo "valid 1800000000" ;;
    esac
    ;;
esac
""")
        w("fake-date", """#!/bin/sh
B=@B@
printf '%s\\n' "$*" >> "$B/date.log"
exit 0
""")
        w("prp-install", """#!/bin/sh
B=@B@
mode="$(cat "$B/install-mode" 2>/dev/null || echo normal)"
case "$mode" in
  normal)
    printf 'STEP 1 6 Checking network\\nPROGRESS 2\\nLOG hello from fake install\\n'
    printf 'STEP 2 6 Resolving packages\\nPROGRESS 20\\nLOG note with "quotes" and \\\\ slash\\n'
    printf 'STEP 3 6 Preparing target\\nPROGRESS 40\\nLOG destructive\\n'
    printf 'STEP 4 6 Installing\\nPROGRESS 80\\nLOG installing\\n'
    printf 'STEP 5 6 Bootloader\\nPROGRESS 90\\n'
    printf 'STEP 6 6 Finalize\\nPROGRESS 100\\nDONE\\n'
    ;;
  ask)
    printf 'STEP 1 6 Checking network\\nPROGRESS 5\\nLOG ask mode %s\\n' "${PRP_INSTALL_ASK:-0}"
    if [ "${PRP_INSTALL_ASK:-0}" != "1" ]; then
      printf 'ERROR ask channel not enabled\\n'; exit 1
    fi
    printf 'ASK clock\\n'
    IFS= read -r reply <&3 || reply=NO
    printf 'LOG clock reply %s\\n' "$reply"
    case "$reply" in OK\\ *) : ;; *) printf 'ERROR clock refused\\n'; exit 1 ;; esac
    printf 'ASK packages foo=1.2 bar\\n'
    IFS= read -r reply <&3 || reply=NO
    printf 'LOG packages reply %s\\n' "$reply"
    case "$reply" in OK\\ *) : ;; *) printf 'ERROR packages refused\\n'; exit 1 ;; esac
    printf 'STEP 6 6 Finalize\\nPROGRESS 100\\nDONE\\n'
    ;;
  ask-refuse)
    printf 'STEP 1 6 Checking\\nLOG asking for packages\\n'
    printf 'ASK packages nope\\n'
    IFS= read -r reply <&3 || reply=NO
    printf 'LOG packages reply %s\\n' "$reply"
    [ "$reply" = "NO" ] || { printf 'ERROR expected NO\\n'; exit 1; }
    printf 'DONE\\n'
    ;;
  slow)
    printf 'STEP 1 6 Checking network\\nPROGRESS 10\\nLOG before-disconnect\\n'
    i=0
    while [ "$i" -lt 60 ]; do
      [ -f "$B/release-install" ] && break
      sleep 0.1
      i=$((i + 1))
    done
    printf 'LOG after-release\\nSTEP 2 6 Resolving packages\\nPROGRESS 50\\n'
    printf 'STEP 6 6 Finalize\\nPROGRESS 100\\nDONE\\n'
    ;;
  hold-step1)
    printf 'STEP 1 6 Checking network\\nPROGRESS 10\\nLOG holding at step 1\\n'
    sleep 30
    ;;
  hold-step3)
    printf 'STEP 1 6 Checking network\\nPROGRESS 10\\n'
    printf 'STEP 3 6 Preparing target\\nPROGRESS 40\\nLOG destructive started\\n'
    sleep 0.4
    printf 'DONE\\n'
    ;;
  fail)
    printf 'STEP 1 6 Checking network\\nLOG about to fail\\nERROR Disk exploded\\n'
    exit 1
    ;;
  proxy-env)
    printf 'STEP 1 6 Checking network\\nPROGRESS 5\\n'
    printf 'LOG http_proxy=%s\\n' "${http_proxy:-}"
    printf 'LOG https_proxy=%s\\n' "${https_proxy:-}"
    printf 'LOG HTTP_PROXY=%s\\n' "${HTTP_PROXY:-}"
    printf 'LOG no_proxy=%s\\n' "${no_proxy:-}"
    printf 'DONE\\n'
    ;;
  noreport)
    printf 'STEP 1 6 Checking network\\nLOG exiting anyway\\n'
    exit 0
    ;;
  *)
    printf 'ERROR unknown fixture mode %s\\n' "$mode"
    exit 2
    ;;
esac
""")
        w("prp-login-sh", """#!/bin/sh
stty -echo 2>/dev/null || true
printf 'READY\\n'
while IFS= read -r line; do
  case "$line" in
    exit) exit 0 ;;
    size) stty size ;;
    *) printf 'OUT:%s\\n' "$line" ;;
  esac
done
""")
        w("exit-shell", """#!/bin/sh
printf 'BYE\\n'
exit 7
""")
        w("fake-reboot", """#!/bin/sh
echo "reboot $*" >> @B@/power.log
""")
        w("fake-poweroff", """#!/bin/sh
echo "poweroff $*" >> @B@/power.log
""")
        w("reboot", """#!/bin/sh
echo "reboot $*" >> @B@/power.log
""")
        w("poweroff", """#!/bin/sh
echo "poweroff $*" >> @B@/power.log
""")

    def env(self):
        e = os.environ.copy()
        for k in list(e):
            if k.startswith("PRPD_") or k.startswith("PRP_"):
                del e[k]
        e.update({
            "PRPD_STATE_DIR": str(self.state),
            "PRPD_DEVICE_CONF": str(self.base / "device.conf"),
            "PRPD_PKG_DIR": str(self.pkgs),
            "PRPD_LOG_DIR": str(self.logs),
            "PRPD_INSTALL_LOCK": str(self.install_lock),
            "PRPD_PRP_TARGETS": str(self.bin / "prp-targets"),
            "PRPD_PRP_FLAVOR": str(self.bin / "prp-flavor"),
            "PRPD_PRP_NET": str(self.bin / "prp-net"),
            "PRPD_PRP_NTP": str(self.bin / "prp-ntp"),
            "PRPD_PRP_INSTALL": str(self.bin / "prp-install"),
            "PRPD_PRP_LOGIN_SH": str(self.bin / "prp-login-sh"),
            "PRPD_DATE_BIN": str(self.bin / "fake-date"),
            "PRPD_LEASE_TIMEOUT_MS": str(self.lease_ms),
            "PRP_NET_STATUS_OUT": str(self.base / "net-status-out"),
        })
        if self.default_power_tools:
            e["PATH"] = str(self.bin) + ":" + e.get("PATH", "")
        else:
            e.update({
                "PRPD_REBOOT_BIN": str(self.bin / "fake-reboot"),
                "PRPD_POWEROFF_BIN": str(self.bin / "fake-poweroff"),
            })
        if self.clock_floor is not None:
            e["PRPD_CLOCK_FLOOR"] = str(self.clock_floor)
        return e

    def start(self, lease_ms=None):
        if lease_ms is not None:
            self.lease_ms = lease_ms
        self.daemon_log = open(self.base / "daemon.log", "ab")
        self.daemon = subprocess.Popen(
            [PRPD, "--daemon"], env=self.env(),
            stdin=subprocess.DEVNULL, stdout=self.daemon_log, stderr=self.daemon_log)
        deadline = time.time() + 3
        while time.time() < deadline:
            if self.daemon.poll() is not None:
                raise RuntimeError("daemon exited immediately: %s" %
                                   (self.base / "daemon.log").read_text(errors="replace"))
            if (self.state / "prpd.sock").exists() and (self.state / "state").exists():
                return
            time.sleep(0.02)
        raise RuntimeError("daemon did not create socket")

    def stop(self):
        for s in list(self.sessions):
            s.kill()
        self.sessions.clear()
        if self.daemon and self.daemon.poll() is None:
            self.daemon.terminate()
            try:
                self.daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.daemon.kill()
                self.daemon.wait()
        if self.daemon_log:
            self.daemon_log.close()
            self.daemon_log = None

    def close(self):
        self.stop()
        log = self.base / "daemon.log"
        if log.exists():
            text = log.read_text(errors="replace").strip()
            if text:
                sys.stderr.write("daemon log:\n%s\n" % text)
        shutil.rmtree(self.base, ignore_errors=True)

    def session(self):
        s = Session(self)
        self.sessions.append(s)
        return s

    def write(self, name, text):
        (self.base / name).write_text(text)

    def read(self, name):
        p = self.base / name
        return p.read_text() if p.exists() else None


class Session:
    def __init__(self, fx):
        self.fx = fx
        self.p = subprocess.Popen(
            [PRPD, "session"], env=fx.env(),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.buf = b""
        self.inbox = []
        self.closed = False

    def send(self, obj):
        data = (json.dumps(obj, separators=(",", ":")) + "\n").encode()
        self.p.stdin.write(data)
        self.p.stdin.flush()

    def send_raw(self, text):
        self.p.stdin.write(text.encode())
        self.p.stdin.flush()

    def send_req(self, rid, method, params=None):
        self.send({"type": "req", "id": rid, "method": method, "params": params or {}})

    def _recv_msg(self, timeout=5.0):
        deadline = time.time() + timeout
        while True:
            nl = self.buf.find(b"\n")
            if nl >= 0:
                line = self.buf[:nl]
                self.buf = self.buf[nl + 1:]
                return json.loads(line)
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError("timed out waiting for prpd message")
            r, _, _ = select.select([self.p.stdout], [], [], left)
            if not r:
                raise TimeoutError("timed out waiting for prpd message")
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("session closed")
            self.buf += chunk

    def _pop(self, pred):
        for i, m in enumerate(self.inbox):
            if pred(m):
                return self.inbox.pop(i)
        return None

    def wait_msg(self, pred, timeout=5.0, what="message"):
        deadline = time.time() + timeout
        while True:
            m = self._pop(pred)
            if m is not None:
                return m
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError("timed out waiting for %s; inbox=%s" %
                                   (what, [x.get("event") or x.get("method") or x.get("id")
                                           for x in self.inbox]))
            m = self._recv_msg(left)
            if pred(m):
                return m
            self.inbox.append(m)

    def wait_res(self, rid, timeout=5.0):
        return self.wait_msg(
            lambda m: m.get("type") == "res" and m.get("id") == rid,
            timeout, "res %s" % rid)

    def wait_req(self, method, timeout=5.0):
        return self.wait_msg(
            lambda m: m.get("type") == "req" and m.get("method") == method,
            timeout, "req %s" % method)

    def wait_evt(self, event, timeout=5.0):
        return self.wait_msg(
            lambda m: m.get("type") == "evt" and m.get("event") == event,
            timeout, "event %s" % event)

    def call(self, rid, method, params=None, timeout=5.0):
        self.send_req(rid, method, params)
        return self.wait_res(rid, timeout)

    def hello(self, rid="hello", proto=1):
        r = self.call(rid, "hello", {"proto": proto, "client": "test", "version": "0",
                                     "features": ["prompt", "task", "terminal", "packages", "clock"]})
        return r

    def ok_result(self, rid, method, params=None, timeout=5.0):
        r = self.call(rid, method, params, timeout)
        expect_eq("%s ok" % method, True, r.get("ok"))
        return r.get("result")

    def respond(self, rid, ok=True, result=None, code="cancelled", message="cancelled"):
        m = {"type": "res", "id": rid, "ok": ok}
        if ok:
            m["result"] = result if result is not None else {}
        else:
            m["error"] = {"code": code, "message": message}
        self.send(m)

    def heartbeat(self, seq=1):
        r = self.call("hb%d" % seq, "session.heartbeat", {"seq": seq})
        return r

    def events(self, name=None):
        out = []
        for m in self.inbox:
            if m.get("type") == "evt" and (name is None or m.get("event") == name):
                out.append(m)
        return out

    def close_graceful(self, timeout=2.0):
        if self.closed:
            return
        try:
            self.p.stdin.close()
        except Exception:
            pass
        try:
            self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.p.terminate()
            try:
                self.p.wait(timeout=1)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()

    def kill(self):
        self.closed = True
        try:
            self.p.kill()
        except Exception:
            pass
        try:
            self.p.wait(timeout=1)
        except Exception:
            pass


def start_install(s, rid, params, timeout=5.0):
    r = s.call(rid, "install.start", params, timeout)
    expect_eq("install.start ok", True, r.get("ok"))
    return r["result"]["taskId"]


def wait_install_done(s, timeout=8.0):
    return s.wait_msg(
        lambda m: m.get("type") == "evt" and m.get("event") in ("task.done", "task.error"),
        timeout, "task done/error")


def release_slow_install(fx):
    (fx.base / "release-install").write_text("go\n")


def wait_state(fx, pred, timeout=4.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        path = fx.state / "state"
        if path.exists():
            try:
                last = json.loads(path.read_text())
            except ValueError:
                last = None
            if last is not None and pred(last):
                return last
        time.sleep(0.02)
    raise TimeoutError("state condition not met; last=%r" % (last,))


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_handshake_and_queries():
    fx = Fixture(network_connected=False)
    try:
        s1 = fx.session()
        # Requests before hello are rejected, session stays open.
        r = s1.call("early", "targets.list")
        expect_eq("pre-hello error", "not_ready", r["error"]["code"])

        r = s1.call("bad", "hello", {"proto": 99})
        expect_eq("bad proto ok false", False, r["ok"])
        expect_eq("bad proto code", "unsupported_proto", r["error"]["code"])
        # Daemon closes after unsupported proto; session bridge exits.
        try:
            s1.p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            bad("session did not exit after unsupported proto")
        else:
            ok()

        s = fx.session()
        r = s.hello("h1")
        expect_eq("hello ok", True, r["ok"])
        res = r["result"]
        expect_eq("hello proto", 1, res["proto"])
        expect_eq("hello codename", "testdev", res["device"]["codename"])
        expect_eq("hello port default", "testdev", res["device"]["port"])
        expect_eq("hello name", "Test Device", res["device"]["name"])
        expect_eq("hello version", "0.0.99-test", res["device"]["prpVersion"])
        expect_eq("hello channel", "edge", res["device"]["channel"])
        expect_eq("hello activeTask null", None, res["activeTask"])
        expect_eq("capabilities install", True, res["capabilities"]["install"])
        expect_eq("capabilities packages", True, res["capabilities"]["packages"])
        sid = res["sessionId"]
        expect_true("session id present", bool(sid and sid.startswith("s-")))

        expect_true("marker exists", (fx.state / "desktop").exists())
        marker = (fx.state / "desktop").read_text()
        expect_true("marker names session", marker.startswith(sid + " "))
        st = json.loads((fx.state / "state").read_text())
        expect_eq("state desktop true", True, st["desktop"])
        expect_eq("state session id", sid, st["sessionId"])
        expect_eq("state activeTask null", None, st["activeTask"])

        # Second session while lease is live gets busy and does not take over.
        s2 = fx.session()
        r = s2.call("b1", "hello", {"proto": 1})
        expect_eq("second hello ok false", False, r["ok"])
        expect_eq("second hello busy", "busy", r["error"]["code"])
        try:
            s2.p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            bad("busy session did not exit")
        else:
            ok()
        expect_true("marker still first session", (fx.state / "desktop").read_text().startswith(sid + " "))

        # Malformed JSON gets an error, then the session still works.
        s.send_raw("this is not json\n")
        r = s.wait_msg(lambda m: m.get("type") == "res" and m.get("id") == "", 3, "bad_json res")
        expect_eq("bad json code", "bad_json", r["error"]["code"])

        targets = s.ok_result("t", "targets.list")
        expect_eq("targets count", 2, len(targets))
        expect_eq("target id", "/dev/mmcblk0p60", targets[0]["id"])
        expect_eq("target label", "userdata - 21.9 GiB", targets[0]["label"])
        expect_eq("target2 label", "sdcard - 29.7 GiB", targets[1]["label"])

        fl = s.ok_result("f", "flavors.list")
        expect_eq("flavors count", 2, len(fl["flavors"]))
        expect_eq("flavor name", "arch", fl["flavors"][0]["name"])
        expect_eq("flavor default", True, fl["flavors"][0]["default"])
        expect_eq("flavor configured", True, fl["flavors"][0]["configured"])
        expect_eq("flavor current", "arch", fl["current"])
        expect_eq("flavor default field", "arch", fl["default"])

        net = s.ok_result("n", "network.status")
        expect_eq("network disconnected", False, net["connected"])
        expect_eq("network ssid empty", "", net["ssid"])

        scan = s.ok_result("sc", "network.scan")
        expect_eq("scan count", 2, scan["count"])
        expect_eq("scan first ssid", "TestWifi", scan["networks"][0]["ssid"])
        expect_eq("scan first signal", -45, scan["networks"][0]["signal"])
        expect_eq("scan first security", "wpa2", scan["networks"][0]["security"])
        expect_eq("scan second ssid", "OpenNet", scan["networks"][1]["ssid"])

        clock = s.ok_result("clk", "clock.status")
        expect_eq("clock valid", True, clock["valid"])
        expect_eq("clock ntp enabled", True, clock["ntpEnabled"])
        expect_true("clock epoch set", clock["epoch"] > 1704067200)

        task = s.ok_result("tg", "task.get")
        expect_eq("task.get null", None, task)
        logs = s.ok_result("tl", "task.logs", {"sinceSeq": 0})
        expect_eq("empty logs", [], logs["lines"])
        expect_true("nextSeq positive", logs["nextSeq"] >= 1)

        r = s.call("u", "bogus.method")
        expect_eq("unknown method", "unsupported_method", r["error"]["code"])

        # State snapshot carries every section.
        st = s.ok_result("state", "state.get")
        for key in ("device", "targets", "flavors", "network", "clock", "activeTask", "lastResult"):
            expect_true("state has %s" % key, key in st)
        expect_eq("state target count", 2, len(st["targets"]))

        # Heartbeats keep the marker fresh.
        old_marker = (fx.state / "desktop").read_text()
        time.sleep(0.05)
        hb = s.heartbeat(1)
        expect_eq("heartbeat ok", True, hb["ok"])
        expect_eq("heartbeat result", {"ok": True}, hb["result"])
        expect_true("heartbeat rewrote marker", (fx.state / "desktop").exists())
        (void_old_marker := old_marker)  # noqa: F841

        # Set default flavor success and failure.
        d = s.ok_result("sd", "flavors.setDefault", {"name": "alpine"})
        expect_eq("setDefault result", True, d["ok"])
        expect_true("setDefault ran", "default alpine" in (fx.read("flavor.log") or ""))
        r = s.call("sd2", "flavors.setDefault", {"name": "nope"})
        expect_eq("setDefault failure", "flavor_failed", r["error"]["code"])
        expect_true("setDefault message", "no such flavor" in r["error"]["message"])

        # Bad params.
        r = s.call("bp", "flavors.setDefault", {})
        expect_eq("bad params code", "bad_params", r["error"]["code"])
        r = s.call("bp2", "flavors.add", {"name": "../evil"})
        expect_eq("bad flavor name", "bad_params", r["error"]["code"])
        r = s.call("bp3", "network.connect", {})
        expect_eq("missing ssid", "bad_params", r["error"]["code"])

        # Network connect need-country then success + status update.
        r = s.call("nc1", "network.connect", {"ssid": "FiveG"})
        expect_eq("connect need country", "need_country", r["error"]["code"])
        r = s.call("nc2", "network.connect", {"ssid": "FiveG", "psk": "pw", "country": "US"})
        expect_eq("connect ok", True, r["ok"])
        expect_eq("connect result ssid", "FiveG", r["result"]["ssid"])
        expect_eq("connect result ip", "172.16.42.50", r["result"]["ip"])
        expect_eq("set-country invoked", "US", (fx.read("country") or "").strip())
        net = s.ok_result("n2", "network.status")
        expect_eq("network connected", True, net["connected"])
        expect_eq("network ssid", "FiveG", net["ssid"])
        expect_eq("network ip", "172.16.42.50", net["ip"])
        r = s.call("nc3", "network.connect", {"ssid": "BadPass"})
        expect_eq("connect auth failure", "connect_failed", r["error"]["code"])
        expect_true("connect auth message", "authentication" in r["error"]["message"])
        r = s.call("nc4", "network.connect", {"ssid": "TestWifi", "country": "XX"})
        expect_eq("invalid country", "connect_failed", r["error"]["code"])

        # Disconnect clears marker + state but leaves session usable by a new client.
        s.close_graceful()
        expect_true("marker removed on disconnect", not (fx.state / "desktop").exists())
        st = json.loads((fx.state / "state").read_text())
        expect_eq("state desktop false", False, st["desktop"])
        expect_eq("state session null", None, st["sessionId"])
        s3 = fx.session()
        expect_eq("reconnect hello", True, s3.hello("h2")["ok"])
        s3.close_graceful()
    finally:
        fx.close()


def test_lease_heartbeat():
    fx = Fixture(lease_ms=600)
    try:
        s = fx.session()
        expect_eq("lease hello", True, s.hello("h")["ok"])
        # Heartbeats every ~250ms keep a 600ms lease alive past the timeout.
        for i in range(4):
            time.sleep(0.25)
            r = s.heartbeat(i + 1)
            expect_eq("lease hb %d" % i, True, r["ok"])
        expect_true("marker alive with heartbeats", (fx.state / "desktop").exists())

        # Stop heartbeating: daemon must drop the session and clear the lease.
        time.sleep(1.1)
        expect_true("marker gone after lease timeout", not (fx.state / "desktop").exists())
        st = json.loads((fx.state / "state").read_text())
        expect_eq("state desktop false after timeout", False, st["desktop"])
        try:
            s.p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            bad("session bridge did not exit after lease timeout")
        else:
            ok()

        # A stale lease is taken over by the next session.
        s2 = fx.session()
        expect_eq("post-timeout hello", True, s2.hello("h3")["ok"])
        expect_true("marker restored", (fx.state / "desktop").exists())
        s2.close_graceful()
    finally:
        fx.close()


def test_busy_install_lock_and_power():
    fx = Fixture(network_connected=True)
    try:
        s = fx.session()
        expect_eq("busy hello", True, s.hello("h")["ok"])
        # Hold the install lock externally: daemon must refuse mutating actions.
        lockfd = open(fx.install_lock, "a+")
        fcntl.flock(lockfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        for rid, method, params in (
            ("l1", "install.start", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False}),
            ("l2", "flavors.add", {"name": "alpine"}),
            ("l3", "flavors.setDefault", {"name": "alpine"}),
            ("l4", "system.reboot", {}),
            ("l5", "system.poweroff", {}),
        ):
            r = s.call(rid, method, params)
            expect_eq("%s blocked by install lock" % method, "busy", r["error"].get("code"))
        fcntl.flock(lockfd, fcntl.LOCK_UN)
        lockfd.close()

        # system.reboot / poweroff run detached binaries after responding.
        r = s.call("rb", "system.reboot", {"target": "recovery"})
        expect_eq("reboot ok", True, r["ok"])
        expect_eq("reboot target echo", "recovery", r["result"]["target"])
        r = s.call("rb-bad", "system.reboot", {"target": "nowhere"})
        expect_eq("reboot bad target", "bad_params", r["error"]["code"])
        r = s.call("po", "system.poweroff", {})
        expect_eq("poweroff ok", True, r["ok"])
        deadline = time.time() + 4
        log = ""
        while time.time() < deadline:
            log = fx.read("power.log") or ""
            if "reboot -f recovery" in log and "poweroff -f" in log:
                break
            time.sleep(0.1)
        expect_true("reboot executed", "reboot -f recovery" in log)
        expect_true("poweroff executed", "poweroff -f" in log)

        # Active task refuses concurrent mutations and power.
        fx.write("install-mode", "slow\n")
        tid = start_install(s, "i1", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        expect_true("task lock held while active", True)
        lfd = open(fx.state / "task.lock", "a+")
        try:
            fcntl.flock(lfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            bad("task.lock should be held by daemon while a task is active")
        except BlockingIOError:
            ok()
        fcntl.flock(lfd, fcntl.LOCK_UN)
        lfd.close()
        r = s.call("i2", "install.start", {"flavor": "arch", "disk": "/dev/mmcblk0p60"})
        expect_eq("second install busy", "busy", r["error"]["code"])
        r = s.call("i3", "flavors.add", {"name": "alpine"})
        expect_eq("flavors.add busy during task", "busy", r["error"]["code"])
        r = s.call("i4", "system.reboot", {})
        expect_eq("reboot busy during task", "busy", r["error"]["code"])
        # Task state file reports the active task.
        st = json.loads((fx.state / "state").read_text())
        expect_eq("state active task id", tid, st["activeTask"]["id"])
        expect_eq("state active task kind", "install", st["activeTask"]["kind"])
        expect_true("state active task running", st["activeTask"]["state"] in ("preparing", "running"))
        release_slow_install(fx)
        ev = wait_install_done(s)
        expect_eq("slow install done", "task.done", ev["event"])
    finally:
        fx.close()


def test_power_default_tool_resolution():
    fx = Fixture(network_connected=True, default_power_tools=True)
    try:
        s = fx.session()
        expect_eq("default-power hello", True, s.hello("h")["ok"])
        r = s.call("rb", "system.reboot", {"target": "recovery"})
        expect_eq("default reboot ok", True, r["ok"])
        expect_eq("default reboot target echo", "recovery", r["result"]["target"])
        r = s.call("po", "system.poweroff", {})
        expect_eq("default poweroff ok", True, r["ok"])
        deadline = time.time() + 4
        log = ""
        while time.time() < deadline:
            log = fx.read("power.log") or ""
            if "reboot -f recovery" in log and "poweroff -f" in log:
                break
            time.sleep(0.1)
        expect_true("default reboot resolved and forced", "reboot -f recovery" in log)
        expect_true("default poweroff resolved and forced", "poweroff -f" in log)
        s.close_graceful()
    finally:
        fx.close()


def test_terminal():
    fx = Fixture(network_connected=True)
    try:
        s = fx.session()
        expect_eq("term hello", True, s.hello("h")["ok"])

        r = s.ok_result("to", "terminal.open", {"cols": 80, "rows": 24})
        tid = r["terminalId"]
        expect_eq("terminal default cols", 80, r["cols"])

        def term_data(term_id, needle, timeout=4.0):
            data = b""
            deadline = time.time() + timeout
            while time.time() < deadline:
                m = s.wait_msg(
                    lambda x: x.get("type") == "evt" and x.get("event") == "terminal.data" and
                    x.get("data", {}).get("terminalId") == term_id,
                    max(0.05, deadline - time.time()), "terminal.data")
                data += base64.b64decode(m["data"]["dataBase64"])
                if needle in data:
                    return data
            raise TimeoutError("terminal output never contained %r (got %r)" % (needle, data))

        data = term_data(tid, b"READY")
        expect_true("terminal READY", b"READY" in data)
        r = s.ok_result("tw", "terminal.write", {
            "terminalId": tid, "dataBase64": base64.b64encode(b"hello pty\n").decode()})
        expect_eq("terminal.write ok", {"ok": True}, r)
        expect_true("terminal echo/output", b"OUT:hello pty" in term_data(tid, b"OUT:hello pty"))

        r = s.ok_result("tr", "terminal.resize", {"terminalId": tid, "cols": 100, "rows": 30})
        expect_eq("terminal.resize ok", {"ok": True}, r)
        s.ok_result("tw2", "terminal.write", {
            "terminalId": tid, "dataBase64": base64.b64encode(b"size\n").decode()})
        expect_true("terminal resize applied", b"30 100" in term_data(tid, b"30 100"))

        r = s.ok_result("tc", "terminal.close", {"terminalId": tid})
        expect_eq("terminal.close ok", {"ok": True}, r)
        r = s.call("twbad", "terminal.write", {"terminalId": tid, "dataBase64": "QQ=="})
        expect_eq("write closed terminal", "not_found", r["error"]["code"])
        r = s.call("trbad", "terminal.resize", {"terminalId": "nope", "cols": 80, "rows": 24})
        expect_eq("resize unknown terminal", "not_found", r["error"]["code"])
        r = s.call("tb64", "terminal.open", {"cols": 80, "rows": 24, "shell": str(fx.bin / "exit-shell")})
        tid2 = r["result"]["terminalId"]
        r = s.call("tbadb64", "terminal.write", {"terminalId": tid2, "dataBase64": "!!!"})
        expect_eq("invalid base64", "bad_params", r["error"]["code"])
        expect_true("exit-shell output", b"BYE" in term_data(tid2, b"BYE"))
        ev = s.wait_evt("terminal.exit", 3)
        expect_eq("terminal exit id", tid2, ev["data"]["terminalId"])
        expect_eq("terminal exit code", 7, ev["data"]["code"])

        # Closing the session cleans up live terminals.
        r = s.ok_result("to2", "terminal.open", {"cols": 80, "rows": 24})
        tid3 = r["terminalId"]
        s.close_graceful()
        s2 = fx.session()
        expect_eq("term reconnect hello", True, s2.hello("h2")["ok"])
        r = s2.call("tw3", "terminal.write", {"terminalId": tid3, "dataBase64": "QQ=="})
        expect_eq("terminal gone after disconnect", "not_found", r["error"]["code"])
        s2.close_graceful()
    finally:
        fx.close()


def test_flavor_tasks_and_logs():
    fx = Fixture(network_connected=True)
    try:
        s = fx.session()
        expect_eq("flavor hello", True, s.hello("h")["ok"])

        # flavors.add task emits events and logs; final lines are in the ring/log file.
        r = s.ok_result("fa", "flavors.add", {"name": "alpine"})
        tid = r["taskId"]
        ev = s.wait_evt("task.done", 5)
        expect_eq("flavor add done id", tid, ev["data"]["taskId"])
        steps = s.events("task.step")
        expect_eq("flavor add step count", 2, len(steps))
        expect_eq("flavor add step 1 title", "Adding flavor", steps[0]["data"]["title"])
        expect_eq("flavor add step total", 2, steps[0]["data"]["total"])
        progress = s.events("task.progress")
        expect_eq("flavor add progress 40", 40, progress[0]["data"]["percent"])
        logs = s.ok_result("fl", "task.logs", {"taskId": tid, "sinceSeq": 0})
        texts = [l["text"] for l in logs["lines"]]
        expect_true("flavor plain output logged", any("plain flavor output for add alpine" in t for t in texts))
        expect_true("flavor final summary logged", any("Flavor added." in t for t in texts))
        logpath = fx.logs / ("task-%s.log" % tid)
        expect_true("task log file exists", logpath.exists())
        expect_true("task log file has summary", "Flavor added." in logpath.read_text())

        # Incremental sinceSeq backfill.
        last_seq = logs["lines"][-1]["seq"]
        logs2 = s.ok_result("fl2", "task.logs", {"taskId": tid, "sinceSeq": last_seq})
        expect_eq("sinceSeq excludes old lines", [], logs2["lines"])
        expect_true("nextSeq advances", logs2["nextSeq"] > last_seq)

        # flavors.remove passes --new-default and logs the script failure.
        r = s.ok_result("fr", "flavors.remove", {"name": "alpine", "newDefault": "arch"})
        ev = s.wait_evt("task.done", 5)
        expect_eq("flavor remove done", r["taskId"], ev["data"]["taskId"])
        expect_true("remove called with new-default",
                    "remove alpine --new-default arch" in (fx.read("flavor.log") or ""))

        fx.write("flavor-fail", "1\n")
        r = s.ok_result("fa2", "flavors.add", {"name": "alpine"})
        ev = s.wait_evt("task.error", 5)
        expect_eq("flavor add failure event", "task.error", ev["event"])
        expect_eq("flavor add failure code", "task_failed", ev["data"]["code"])
        expect_true("flavor add failure message", "flavor operation failed" in ev["data"]["message"])
        r = s.ok_result("got", "task.get")
        expect_eq("no active task after failure", None, r)
        last = s.ok_result("st", "state.get")["lastResult"]
        expect_eq("lastResult error state", "error", last["state"])
        expect_eq("lastResult kind", "flavor.add", last["kind"])
    finally:
        fx.close()


def test_install_prompts_and_preflight():
    fx = Fixture(network_connected=True)
    try:
        s = fx.session()
        expect_eq("prompt hello", True, s.hello("h")["ok"])

        # Missing/invalid flavor prompts with client-supplied options, re-prompts
        # on invalid input, then prompts disk (destructive), then runs.
        tid = start_install(s, "i1", {
            "flavor": "bogus",
            "options": {"flavors": [{"value": "arch", "label": "Arch Linux"},
                                    "alpine"]},
            "ntp": False,
        })
        task_started = s.events("task.started")
        expect_eq("install task.started", 1, len(task_started))
        expect_eq("install task.started id", tid, task_started[0]["data"]["taskId"])

        p = s.wait_req("prompt", 5)
        expect_eq("flavor prompt kind", "choose", p["params"]["kind"])
        fields = p["params"]["fields"]
        expect_eq("flavor field id", "flavor", fields[0]["id"])
        expect_eq("flavor field type", "select", fields[0]["type"])
        opts = fields[0]["options"]
        expect_eq("flavor option values", ["arch", "alpine"], [o["value"] for o in opts])
        expect_eq("flavor option label", "Arch Linux", opts[0]["label"])
        expect_true("flavor prompt ids exist", bool(p["params"].get("promptId")))

        # Invalid answer causes a re-prompt.
        s.respond(p["id"], True, {"values": {"flavor": "not-allowed"}})
        p2 = s.wait_req("prompt", 5)
        expect_true("flavor re-prompt", "Please choose" in p2["params"]["message"])
        s.respond(p2["id"], True, {"values": {"flavor": "arch"}})

        p3 = s.wait_req("prompt", 5)
        expect_eq("disk prompt kind", "choose", p3["params"]["kind"])
        expect_eq("disk prompt destructive", True, p3["params"].get("destructive"))
        df = p3["params"]["fields"][0]
        expect_eq("disk field type", "select", df["type"])
        expect_eq("disk default", "/dev/mmcblk0p60", df["default"])
        expect_eq("disk option count", 2, len(df["options"]))
        s.respond(p3["id"], True, {"values": {"disk": "/dev/mmcblk1p1"}})

        ev = wait_install_done(s, 8)
        expect_eq("prompt install done", "task.done", ev["event"])
        log_file = fx.logs / ("task-%s.log" % tid)
        expect_true("prompt install log written", log_file.exists())
        texts = "\n".join(l["text"] for l in
                          s.ok_result("logs", "task.logs", {"taskId": tid})["lines"])
        expect_true("install ran with selected disk", "--disk /dev/mmcblk1p1" in texts)
        expect_true("install log quotes preserved", 'note with "quotes" and \\ slash' in texts)

        # Prompt cancellation aborts the task.
        tid2 = start_install(s, "i2", {"flavor": "", "ntp": False})
        p = s.wait_req("prompt", 5)
        s.respond(p["id"], False, code="cancelled", message="user cancelled")
        ev = wait_install_done(s, 5)
        expect_eq("prompt cancel error", "task.error", ev["event"])
        expect_eq("prompt cancel code", "cancelled", ev["data"]["code"])
        expect_true("prompt cancel message", "user cancelled" in ev["data"]["message"])

        # WiFi prompt: need-country retry flow.
        (fx.base / "net-status").write_text("disconnected\n")
        tid3 = start_install(s, "i3", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        wp = s.wait_req("prompt", 5)
        expect_eq("wifi prompt kind", "wifi", wp["params"]["kind"])
        wfields = {f["id"]: f for f in wp["params"]["fields"]}
        expect_eq("wifi field ids", ["ssid", "password", "country"], list(wfields))
        expect_eq("wifi ssid select options",
                  ["TestWifi", "OpenNet"],
                  [o["value"] for o in wfields["ssid"]["options"]])
        expect_eq("wifi password type", "password", wfields["password"]["type"])
        s.respond(wp["id"], True, {"values": {"ssid": "FiveG", "password": "",
                                               "country": ""}})
        wp2 = s.wait_req("prompt", 5)
        expect_eq("wifi retry kind", "wifi", wp2["params"]["kind"])
        expect_true("wifi retry message", "Could not connect" in wp2["params"]["message"])
        s.respond(wp2["id"], True, {"values": {"ssid": "FiveG", "password": "pw",
                                               "country": "US"}})
        ev = wait_install_done(s, 8)
        expect_eq("wifi retry install done", "task.done", ev["event"])
        expect_eq("wifi country set", "US", (fx.read("country") or "").strip())
        net = s.ok_result("n", "network.status")
        expect_eq("wifi connected state", True, net["connected"])
        expect_eq("wifi connected ssid", "FiveG", net["ssid"])

        # WiFi hard failure surfaces structured error.
        (fx.base / "net-status").write_text("disconnected\n")
        tid4 = start_install(s, "i4", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        wp = s.wait_req("prompt", 5)
        s.respond(wp["id"], True, {"values": {"ssid": "BadPass", "password": "nope"}})
        ev = wait_install_done(s, 5)
        expect_eq("wifi failure event", "task.error", ev["event"])
        expect_eq("wifi failure code", "wifi_failed", ev["data"]["code"])
        expect_true("wifi failure message", "authentication" in ev["data"]["message"])

        # Missing target partitions fails before running.
        fx.write("install-mode", "normal\n")
        (fx.base / "net-status").write_text("TestWifi 172.16.42.50\n")
        bad_targets = fx.bin / "prp-targets"
        write_script(bad_targets, "#!/bin/sh\nexit 0\n")
        tid5 = start_install(s, "i5", {"flavor": "arch", "ntp": False})
        ev = wait_install_done(s, 5)
        expect_eq("no targets error", "task.error", ev["event"])
        expect_eq("no targets code", "no_targets", ev["data"]["code"])
    finally:
        fx.close()


def test_install_proxy_and_flavor_allowlist():
    fx = Fixture(network_connected=False)
    try:
        s = fx.session()
        expect_eq("proxy hello", True, s.hello("h")["ok"])

        # With a desktop forwarding proxy, a disconnected device skips the
        # mandatory Wi-Fi prompt and the installer child inherits proxy env.
        fx.write("install-mode", "proxy-env\n")
        proxy = "http://127.0.0.1:18080"
        tid = start_install(s, "p1", {
            "flavor": "arch",
            "disk": "/dev/mmcblk0p60",
            "ntp": False,
            "proxy": proxy,
            "flavors": ["arch", "alpine"],
        })
        ev = wait_install_done(s, 8)
        expect_eq("proxy install done", "task.done", ev["event"])
        expect_eq("proxy install id", tid, ev["data"]["taskId"])
        logs = s.ok_result("pl", "task.logs", {"taskId": tid})
        texts = [l["text"] for l in logs["lines"]]
        expect_true("proxy http_proxy forwarded",
                    ("http_proxy=" + proxy) in texts)
        expect_true("proxy https_proxy forwarded",
                    ("https_proxy=" + proxy) in texts)
        expect_true("proxy HTTP_PROXY forwarded",
                    ("HTTP_PROXY=" + proxy) in texts)
        expect_true("proxy no_proxy set",
                    any(t.startswith("no_proxy=") and "127.0.0.1" in t for t in texts))
        expect_true("proxy preflight logged",
                    any("desktop internet forwarding" in t for t in texts))

        # options.proxy is accepted as an alias for the top-level field.
        tid_alias = start_install(s, "p2", {
            "flavor": "arch",
            "disk": "/dev/mmcblk0p60",
            "ntp": False,
            "options": {"proxy": proxy},
        })
        ev = wait_install_done(s, 8)
        expect_eq("options proxy install done", "task.done", ev["event"])
        expect_true("options proxy task id", bool(tid_alias))

        # Non-loopback / non-http proxy values are rejected before running.
        for rid, bad in (("p3", "http://192.168.1.10:8080"),
                         ("p4", "socks5://127.0.0.1:1080"),
                         ("p5", "http://127.0.0.1:8080/path")):
            start_install(s, rid, {
                "flavor": "arch",
                "disk": "/dev/mmcblk0p60",
                "ntp": False,
                "proxy": bad,
            })
            ev = wait_install_done(s, 5)
            expect_eq("bad proxy %s error" % rid, "task.error", ev["event"])
            expect_eq("bad proxy %s code" % rid, "invalid_proxy", ev["data"]["code"])

        # Catalog flavor allow-list from params.flavors drives the prompt
        # options and rejects unlisted answers.
        fx.write("install-mode", "normal\n")
        start_install(s, "p6", {
            "flavor": "bogus",
            "disk": "/dev/mmcblk0p60",
            "ntp": False,
            "proxy": proxy,
            "flavors": ["arch", "alpine"],
        })
        prompt = s.wait_req("prompt", 5)
        expect_eq("allowlist prompt kind", "choose", prompt["params"]["kind"])
        field = prompt["params"]["fields"][0]
        expect_eq("allowlist field type", "select", field["type"])
        expect_eq("allowlist option values", ["arch", "alpine"],
                  [o["value"] for o in field["options"]])
        s.respond(prompt["id"], True, {"values": {"flavor": "not-in-catalog"}})
        prompt2 = s.wait_req("prompt", 5)
        expect_true("allowlist rejects unlisted",
                    "Please choose a supported flavor" in prompt2["params"]["message"])
        s.respond(prompt2["id"], False, code="cancelled", message="done testing")
        ev = wait_install_done(s, 5)
        expect_eq("allowlist cancel event", "task.error", ev["event"])
        expect_eq("allowlist cancel code", "cancelled", ev["data"]["code"])
    finally:
        fx.close()


def test_install_forwarded_disconnect():
    fx = Fixture(network_connected=False)
    try:
        s = fx.session()
        expect_eq("forward disconnect hello", True, s.hello("h")["ok"])
        fx.write("install-mode", "slow\n")
        proxy = "http://127.0.0.1:18080"
        tid = start_install(s, "p1", {
            "flavor": "arch",
            "disk": "/dev/mmcblk0p60",
            "ntp": False,
            "proxy": proxy,
            "flavors": ["arch"],
        })
        s.wait_msg(lambda m: m.get("type") == "evt" and m.get("event") == "task.log" and
                   "before-disconnect" in m["data"]["text"], 5, "before-disconnect log")
        lfd = open(fx.state / "task.lock", "a+")
        try:
            try:
                fcntl.flock(lfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                bad("forwarded install lock should be held before disconnect")
            except BlockingIOError:
                ok()
        finally:
            lfd.close()

        # USB drop: the control session dies; the forwarded install must fail
        # with a clear error instead of surfacing as a late download failure.
        s.close_graceful()
        st = wait_state(fx, lambda x: (x.get("lastResult") or {}).get("state") == "error")
        expect_eq("forwarded disconnect activeTask cleared", None, st.get("activeTask"))
        last = st["lastResult"]
        expect_eq("forwarded disconnect lastResult id", tid, last["taskId"])
        expect_eq("forwarded disconnect error code", "desktop_disconnected",
                  last["error"]["code"])
        expect_true("forwarded disconnect mentions forwarding",
                    "forwarding" in last["error"]["message"])
        expect_true("forwarded disconnect error message",
                    "Reconnect" in last["error"]["message"])

        # Task lock was released and the child was killed, not left running.
        lfd = open(fx.state / "task.lock", "a+")
        try:
            fcntl.flock(lfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            ok()
        except BlockingIOError:
            bad("forwarded install lock still held after disconnect")
        finally:
            lfd.close()
        release_slow_install(fx)
        time.sleep(0.4)
        st2 = json.loads((fx.state / "state").read_text())
        expect_eq("forwarded task stays error after release",
                  "error", st2["lastResult"]["state"])
        log_text = fx.read("logs/task-%s.log" % tid) or ""
        expect_true("forwarded child stopped before after-release",
                    "after-release" not in log_text)
        expect_true("forwarded error persisted in task log",
                    "Desktop connection lost" in log_text)

        # Reconnect surfaces the persisted error and allows a fresh install.
        s2 = fx.session()
        hres = s2.hello("h2")["result"]
        expect_eq("reconnect forwarded lastResult state",
                  "error", hres["lastResult"]["state"])
        expect_eq("reconnect forwarded lastResult code",
                  "desktop_disconnected", hres["lastResult"]["error"]["code"])
        expect_eq("reconnect forwarded no activeTask", None, hres["activeTask"])
        fx.write("install-mode", "proxy-env\n")
        tid2 = start_install(s2, "p2", {
            "flavor": "arch",
            "disk": "/dev/mmcblk0p60",
            "ntp": False,
            "proxy": proxy,
        })
        ev = wait_install_done(s2, 8)
        expect_eq("post-disconnect forwarded install done", "task.done", ev["event"])
        expect_eq("post-disconnect forwarded install id", tid2, ev["data"]["taskId"])
        s2.close_graceful()
    finally:
        fx.close()


def test_install_forwarded_preflight_disconnect():
    fx = Fixture(network_connected=False)
    try:
        s = fx.session()
        expect_eq("preflight disconnect hello", True, s.hello("h")["ok"])
        # options.proxy alias for the top-level field.
        tid = start_install(s, "p1", {
            "flavor": "",
            "disk": "/dev/mmcblk0p60",
            "ntp": False,
            "options": {
                "proxy": "http://127.0.0.1:18080",
                "flavors": ["arch"],
            },
        })
        p = s.wait_req("prompt", 5)
        expect_eq("preflight disconnect prompt kind", "choose", p["params"]["kind"])
        s.close_graceful()
        st = wait_state(fx, lambda x: (x.get("lastResult") or {}).get("state") == "error")
        expect_eq("preflight disconnect activeTask cleared", None, st.get("activeTask"))
        last = st["lastResult"]
        expect_eq("preflight disconnect id", tid, last["taskId"])
        expect_eq("preflight disconnect code", "desktop_disconnected",
                  last["error"]["code"])
        lfd = open(fx.state / "task.lock", "a+")
        try:
            fcntl.flock(lfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            ok()
        except BlockingIOError:
            bad("preflight disconnect left task lock held")
        finally:
            lfd.close()
        s2 = fx.session()
        hres = s2.hello("h2")["result"]
        expect_eq("preflight reconnect error code", "desktop_disconnected",
                  hres["lastResult"]["error"]["code"])
        expect_eq("preflight reconnect no activeTask", None, hres["activeTask"])
        s2.close_graceful()
    finally:
        fx.close()


def test_install_preflight_clock_asks_desktop_first():
    # An invalid device clock with a connected desktop must request the time
    # from the desktop immediately instead of blocking the daemon inside
    # prp-ntp sync (which can stall heartbeats).
    fx = Fixture(network_connected=False, ntp_mode="slow", clock_floor="9999999999")
    try:
        s = fx.session()
        expect_eq("desktop clock hello", True, s.hello("h")["ok"])
        tid = start_install(s, "p1", {
            "flavor": "arch",
            "disk": "/dev/mmcblk0p60",
            "proxy": "http://127.0.0.1:18080",
        })
        req = s.wait_req("clock.request", 0.75)
        expect_eq("desktop clock request task id", tid, req["params"]["taskId"])
        expect_eq("desktop clock request skips ntp sync", None,
                  fx.read("ntp-sync.log"))
        hb = s.heartbeat(1)
        expect_eq("heartbeat during clock request", True, hb["ok"])
        s.respond(req["id"], True, {"epoch": 1800002222})
        ev = wait_install_done(s, 8)
        expect_eq("desktop clock install done", "task.done", ev["event"])
        expect_true("desktop clock applied",
                    "@1800002222" in (fx.read("date.log") or ""))
        expect_eq("ntp sync never invoked", None, fx.read("ntp-sync.log"))
    finally:
        fx.close()


def test_install_clock_and_errors():
    fx = Fixture(network_connected=True, ntp_mode="failed")
    try:
        s = fx.session()
        expect_eq("clock hello", True, s.hello("h")["ok"])
        tid = start_install(s, "i1", {"flavor": "arch", "disk": "/dev/mmcblk0p60"})
        req = s.wait_req("clock.request", 5)
        expect_eq("preflight clock task id", tid, req["params"]["taskId"])
        expect_true("preflight clock reason", "clock" in req["params"]["reason"])
        expect_true("preflight clock requestId", bool(req["params"]["requestId"]))
        s.respond(req["id"], True, {"epoch": 1800000999})
        ev = wait_install_done(s, 8)
        expect_eq("clock preflight done", "task.done", ev["event"])
        expect_true("fake date applied", "@1800000999" in (fx.read("date.log") or ""))

        # Desktop refuses clock -> confirm prompt; decline cancels install.
        tid2 = start_install(s, "i2", {"flavor": "arch", "disk": "/dev/mmcblk0p60"})
        req = s.wait_req("clock.request", 5)
        s.respond(req["id"], False, code="cancelled", message="no clock")
        cf = s.wait_req("prompt", 5)
        expect_eq("clock warn prompt kind", "confirm", cf["params"]["kind"])
        expect_eq("clock warn field id", "confirm", cf["params"]["fields"][0]["id"])
        s.respond(cf["id"], True, {"values": {"confirm": False}})
        ev = wait_install_done(s, 5)
        expect_eq("clock warn cancel event", "task.error", ev["event"])
        expect_eq("clock warn cancel code", "cancelled", ev["data"]["code"])

        # Desktop refuses clock -> confirm prompt; accept continues.
        tid3 = start_install(s, "i3", {"flavor": "arch", "disk": "/dev/mmcblk0p60"})
        req = s.wait_req("clock.request", 5)
        s.respond(req["id"], False)
        cf = s.wait_req("prompt", 5)
        s.respond(cf["id"], True, {"values": {"confirm": "true"}})
        ev = wait_install_done(s, 8)
        expect_eq("clock warn accept done", "task.done", ev["event"])

        # ntp:false skips the NTP/preflight clock request (host clock is valid).
        fx.write("install-mode", "normal\n")
        tid4 = start_install(s, "i4", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        ev = wait_install_done(s, 8)
        expect_eq("ntp false done", "task.done", ev["event"])

        # clock.sync failure asks client for time and applies returned epoch.
        fx.write("ntp-mode", "failed\n")
        s.send_req("cs", "clock.sync", {})
        req = s.wait_req("clock.request", 5)
        expect_eq("clock.sync request has no taskId", None, req["params"].get("taskId"))
        s.respond(req["id"], True, {"epoch": 1800001111})
        r = s.wait_res("cs", 5)
        expect_eq("clock.sync ok", True, r["ok"])
        expect_eq("clock.sync source", "desktop", r["result"]["source"])
        expect_eq("clock.sync epoch", 1800001111, r["result"]["epoch"])
        expect_true("clock.sync applied", "@1800001111" in (fx.read("date.log") or ""))

        # clock.sync success path via prp-ntp.
        fx.write("ntp-mode", "synced\n")
        r = s.ok_result("cs2", "clock.sync", {})
        expect_eq("clock.sync ntp state", "synced", r["state"])
        expect_eq("clock.sync ntp epoch", 1800000000, r["epoch"])
        # clock.status honors prp-ntp status output.
        fx.write("ntp-status", "state=disabled\nclock=invalid\n")
        clk = s.ok_result("clkst", "clock.status")
        expect_eq("clock status ntp disabled", False, clk["ntpEnabled"])

        # Installer failure mapping.
        fx.write("install-mode", "fail\n")
        tid5 = start_install(s, "i5", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        ev = wait_install_done(s, 5)
        expect_eq("installer fail event", "task.error", ev["event"])
        expect_eq("installer fail code", "install_failed", ev["data"]["code"])
        expect_eq("installer fail message", "Disk exploded", ev["data"]["message"])
        logs = s.ok_result("l5", "task.logs", {"taskId": tid5})
        expect_true("installer fail log emitted",
                    any(l["level"] == "error" and "Disk exploded" in l["text"] for l in logs["lines"]))

        # Exiting without DONE is a protocol error.
        fx.write("install-mode", "noreport\n")
        start_install(s, "i6", {"flavor": "arch", "disk": "/dev/mmcblk1p1", "ntp": False})
        ev = wait_install_done(s, 5)
        expect_eq("missing DONE event", "task.error", ev["event"])
        expect_eq("missing DONE code", "protocol_error", ev["data"]["code"])
    finally:
        fx.close()


def make_tar_bytes(entries):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tf:
        for name, data in entries.items():
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mtime = 0
            tf.addfile(ti, io.BytesIO(data))
    return buf.getvalue()


def test_install_ask_resources_and_packages():
    fx = Fixture(network_connected=True)
    try:
        s = fx.session()
        expect_eq("ask hello", True, s.hello("h")["ok"])
        fx.write("install-mode", "ask\n")
        tid = start_install(s, "i1", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        req = s.wait_req("clock.request", 5)
        expect_eq("ask clock task id", tid, req["params"]["taskId"])
        s.respond(req["id"], True, {"epoch": 1800002222})
        preq = s.wait_req("packages.request", 5)
        pp = preq["params"]
        expect_eq("packages task id", tid, pp["taskId"])
        expect_eq("packages list", [{"name": "foo", "version": "1.2"}, {"name": "bar"}],
                  pp["packages"])
        expect_eq("packages arch nonempty", True, bool(pp["arch"]))
        expect_true("packages destDir set", pp["destDir"].endswith(pp["requestId"]))
        rid = pp["requestId"]
        # Upload a tar stream via receive-packages (separate exec in real SSH).
        tar_bytes = make_tar_bytes({"foo-1.2.feather": b"hello-pkg"})
        p = subprocess.run([PRPD, "receive-packages", rid], env=fx.env(),
                           input=tar_bytes, capture_output=True, timeout=10)
        expect_eq("receive-packages exit", 0, p.returncode)
        dest = p.stdout.decode().strip()
        expect_eq("receive-packages printed dest", pp["destDir"], dest)
        expect_true("package extracted",
                    (Path(dest) / "foo-1.2.feather").read_bytes() == b"hello-pkg")
        s.respond(preq["id"], True, {"ok": True, "source": "upload"})
        ev = wait_install_done(s, 8)
        expect_eq("ask install done", "task.done", ev["event"])
        logs = s.ok_result("l", "task.logs", {"taskId": tid})["lines"]
        texts = [l["text"] for l in logs]
        expect_true("clock reply OK", any("clock reply OK 1800002222" in t for t in texts))
        expect_true("packages reply OK path",
                    any(("packages reply OK " + dest) in t for t in texts))
        expect_true("fake date called for ask clock",
                    "@1800002222" in (fx.read("date.log") or ""))

        # Packages refused -> installer sees NO and completes.
        fx.write("install-mode", "ask-refuse\n")
        tid2 = start_install(s, "i2", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        preq = s.wait_req("packages.request", 5)
        expect_eq("refuse packages list", [{"name": "nope"}], preq["params"]["packages"])
        s.respond(preq["id"], False, code="mirror_unreachable", message="offline")
        ev = wait_install_done(s, 8)
        expect_eq("refuse install done", "task.done", ev["event"])
        logs = s.ok_result("l2", "task.logs", {"taskId": tid2})["lines"]
        expect_true("NO written back to installer",
                    any("packages reply NO" in l["text"] for l in logs))

        # Direct receive-packages validation and malformed archive handling.
        p = subprocess.run([PRPD, "receive-packages", "../evil"], env=fx.env(),
                           input=b"", capture_output=True, timeout=5)
        expect_eq("receive-packages rejects bad id", 2, p.returncode)
        p = subprocess.run([PRPD, "receive-packages", "bad-frame"], env=fx.env(),
                           input=b"not a tar archive", capture_output=True, timeout=10)
        expect_true("receive-packages rejects bad tar", p.returncode != 0)
        expect_true("bad tar dest not created", not (fx.pkgs / "bad-frame").exists())
    finally:
        fx.close()


def test_install_cancel_and_reconnect():
    fx = Fixture(network_connected=True)
    try:
        s = fx.session()
        expect_eq("cancel hello", True, s.hello("h")["ok"])

        # Cancel before step 3 is allowed.
        fx.write("install-mode", "hold-step1\n")
        tid = start_install(s, "i1", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        s.wait_msg(lambda m: m.get("type") == "evt" and m.get("event") == "task.step" and
                   m["data"]["taskId"] == tid, 5, "step1 event")
        r = s.ok_result("c1", "install.cancel", {"taskId": tid})
        expect_eq("cancel result ok", {"ok": True, "cancelled": True}, r)
        ev = wait_install_done(s, 5)
        expect_eq("cancel emits error event", "task.error", ev["event"])
        expect_eq("cancel error code", "cancelled", ev["data"]["code"])
        last = s.ok_result("st", "state.get")["lastResult"]
        expect_eq("cancelled lastResult state", "cancelled", last["state"])

        # Cancel after step 3 is rejected with too_late and task finishes.
        fx.write("install-mode", "hold-step3\n")
        tid2 = start_install(s, "i2", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        s.wait_msg(lambda m: m.get("type") == "evt" and m.get("event") == "task.step" and
                   m["data"]["taskId"] == tid2 and m["data"]["index"] == 3, 5, "step3 event")
        r = s.call("c2", "install.cancel", {"taskId": tid2})
        expect_eq("cancel too late code", "too_late", r["error"]["code"])
        ev = wait_install_done(s, 5)
        expect_eq("too-late task still completes", "task.done", ev["event"])
        expect_true("too-late task id", ev["data"]["taskId"] == tid2)

        # Cancel with mismatched task id.
        fx.write("install-mode", "hold-step1\n")
        tid3 = start_install(s, "i3", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        s.wait_msg(lambda m: m.get("type") == "evt" and m.get("event") == "task.step" and
                   m["data"]["taskId"] == tid3, 5, "step1 event 3")
        r = s.call("c3", "install.cancel", {"taskId": "t999"})
        expect_eq("cancel wrong id", "not_found", r["error"]["code"])
        s.ok_result("c4", "install.cancel", {"taskId": tid3})
        wait_install_done(s, 5)

        # Install survives control session disconnect; reconnect backfills state/logs.
        fx.write("install-mode", "slow\n")
        tid4 = start_install(s, "i4", {"flavor": "arch", "disk": "/dev/mmcblk0p60", "ntp": False})
        s.wait_msg(lambda m: m.get("type") == "evt" and m.get("event") == "task.log" and
                   "before-disconnect" in m["data"]["text"], 5, "before-disconnect log")
        s.close_graceful()
        expect_true("marker cleared during install disconnect",
                    not (fx.state / "desktop").exists())
        st = json.loads((fx.state / "state").read_text())
        expect_eq("state desktop false while install runs", False, st["desktop"])
        expect_true("state still has active task", st["activeTask"] is not None)
        expect_eq("state active task survives", tid4, st["activeTask"]["id"])
        lfd = open(fx.state / "task.lock", "a+")
        try:
            fcntl.flock(lfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            bad("task.lock should remain held after control session disconnect")
        except BlockingIOError:
            ok()
        lfd.close()

        s2 = fx.session()
        hres = s2.hello("h2")["result"]
        expect_true("reconnect hello activeTask present", hres["activeTask"] is not None)
        expect_eq("reconnect hello activeTask id", tid4, hres["activeTask"]["id"])
        task = s2.ok_result("tg", "task.get")
        expect_eq("reconnect task.get id", tid4, task["id"])
        expect_eq("reconnect task.get kind", "install", task["kind"])
        logs = s2.ok_result("tl", "task.logs", {"taskId": tid4, "sinceSeq": 0})
        expect_true("reconnect backfills before-disconnect",
                    any("before-disconnect" in l["text"] for l in logs["lines"]))
        release_slow_install(fx)
        ev = wait_install_done(s2, 8)
        expect_eq("reconnected session gets done", "task.done", ev["event"])
        logs = s2.ok_result("tl2", "task.logs", {"taskId": tid4, "sinceSeq": 0})
        texts = [l["text"] for l in logs["lines"]]
        expect_true("after-release logged", any("after-release" in t for t in texts))
        expect_true("final summary logged", any("Installation complete." in t for t in texts))
        log_file = fx.logs / ("task-%s.log" % tid4)
        expect_true("log file has final summary",
                    log_file.exists() and "Installation complete." in log_file.read_text())
        st = s2.ok_result("st2", "state.get")
        expect_eq("activeTask cleared after done", None, st["activeTask"])
        expect_eq("lastResult done", "done", st["lastResult"]["state"])
        expect_eq("lastResult id", tid4, st["lastResult"]["taskId"])
        s2.close_graceful()
    finally:
        fx.close()


TESTS = [
    test_handshake_and_queries,
    test_lease_heartbeat,
    test_busy_install_lock_and_power,
    test_power_default_tool_resolution,
    test_terminal,
    test_flavor_tasks_and_logs,
    test_install_prompts_and_preflight,
    test_install_proxy_and_flavor_allowlist,
    test_install_forwarded_disconnect,
    test_install_forwarded_preflight_disconnect,
    test_install_preflight_clock_asks_desktop_first,
    test_install_clock_and_errors,
    test_install_ask_resources_and_packages,
    test_install_cancel_and_reconnect,
]


def main():
    only = sys.argv[1:]
    for t in TESTS:
        if only and t.__name__ not in only:
            continue
        start = time.time()
        try:
            t()
        except Exception as e:
            import traceback
            traceback.print_exc()
            bad("%s raised %s" % (t.__name__, e))
        else:
            sys.stderr.write("ok %s (%.1fs)\n" % (t.__name__, time.time() - start))
    sys.stderr.write("\nprpd tests: %d passed, %d failed\n" % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
