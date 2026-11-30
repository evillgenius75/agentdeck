#!/usr/bin/env python3
"""7-day soak test for an AgentDeck (PRD NFR-5).

Subcommands:
  run                 loop forever: health every 5 min (appended to health.csv),
                      events for 3 fake sessions every 1 min, and every 10 min an
                      approval that is created and then cancelled (never decided)
  report [--csv P]    min/max/trend of free heap, reboots, PASS/FAIL (exit 0/1)
  install --host H    copy this script to H and enable (not start) a user unit
  start|stop|status --host H
                      systemctl --user helpers over ssh

The device URL and token come from ~/.agentdeck/config.json (first target), the
same file and env overrides (AGENTDECK_CONFIG, AGENTDECK_URL, AGENTDECK_TOKEN)
the hook uses. The token is never printed. Standard library only.
"""
import argparse
import csv
import datetime as dt
import json
import os
import shlex
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

# v1.4.4: requests to the device are HMAC-signed (the token never crosses the
# LAN); the helper lives in the hook so there is one implementation.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "host"))
from agentdeck_hook import sign_request  # noqa: E402


def _signed_path(url):
    """Path plus query: both are signed (v1.5.0)."""
    u = urllib.parse.urlsplit(url)
    return u.path + ("?" + u.query if u.query else "")

UNIT_NAME = "agentdeck-soak.service"
REMOTE_DIR = "~/.local/share/agentdeck-soak"
FIELDS = ["time", "uptime_s", "free_heap", "min_free_heap", "largest_free_block",
          "free_psram", "rssi", "reset_reason", "version", "hub"]
HEALTH_EVERY_S = 300
EVENTS_EVERY_S = 60
APPROVAL_EVERY_S = 600
APPROVAL_HOLD_S = 5.0          # how long the soak approval stays on screen before DELETE
HEAP_DROP_LIMIT = 0.10         # NFR-5: final free heap within 10% of the 1-hour value
HUB_DOWN_LIMIT = 0.05          # v1.1: the device's hub stream may be down in at most 5% of samples
HUB_HEALTH_MAX_AGE_S = 600     # a hub health report older than this counts as offline
# Resets that mean the firmware failed. Others (power off, battery, an update,
# USB) are normal for a device you carry around and are only listed.
CRASH_RESETS = {"panic", "task_wdt", "int_wdt", "other_wdt", "unknown"}
SOAK_DAYS = 7

SESSIONS = [("soak-1", "soak-alpha"), ("soak-2", "soak-beta"), ("soak-3", "soak-gamma")]
TOOLS = ["Read", "Edit", "Bash", "Grep"]
# One step per minute per session; sessions start at different offsets so the
# screen shows a mix of states. SessionEnd/SessionStart churn the store slots.
CYCLE = [
    ("SessionStart", {}),
    ("UserPromptSubmit", {}),
    ("PreToolUse", {"tool": "TOOL"}),
    ("PostToolUse", {"tool": "TOOL"}),
    ("Notification", {"message": "Soak test: pretend permission prompt"}),
    ("UserPromptSubmit", {}),
    ("PostToolUse", {"tool": "Bash", "error": "soak test: simulated failure"}),
    ("UserPromptSubmit", {}),
    ("Stop", {}),
    ("SessionEnd", {}),
]


def log(msg):
    print("%s %s" % (dt.datetime.now().astimezone().isoformat(timespec="seconds"), msg), flush=True)


def data_dir():
    return os.environ.get("AGENTDECK_SOAK_DIR") or os.path.join(
        os.path.expanduser("~"), ".local", "share", "agentdeck-soak")


def default_csv():
    return os.path.join(data_dir(), "health.csv")


# ---------------------------------------------------------------- config ----

def config_path():
    return os.environ.get("AGENTDECK_CONFIG") or os.path.join(os.path.expanduser("~"), ".agentdeck", "config.json")


def load_target():
    """First target from the hook's config (same env overrides). Returns
    {"url", "token"} or None."""
    cfg = {}
    try:
        with open(config_path(), "r", encoding="utf-8") as f:
            cfg = json.load(f)
    except (OSError, ValueError):
        cfg = {}
    targets = cfg.get("targets") if isinstance(cfg, dict) else None
    if not isinstance(targets, list):
        targets = []
    env_url = os.environ.get("AGENTDECK_URL")
    env_token = os.environ.get("AGENTDECK_TOKEN")
    if env_url:
        targets = [{"url": env_url, "token": env_token or ""}]
    elif env_token and targets:
        targets = [dict(targets[0], token=env_token)] + targets[1:]
    # The device itself: not a hub (v1.1) or legacy Pi Zero target.
    targets = [t for t in targets if isinstance(t, dict) and t.get("url")
               and t.get("kind", "agentdeck") == "agentdeck"]
    if not targets:
        return None
    return {"url": str(targets[0]["url"]).rstrip("/"), "token": str(targets[0].get("token") or "")}


# ------------------------------------------------------------------ http ----
# Minimal client, same shape as tools/simulate.py's Deck.request.

def load_hub():
    """v1.1: the relay hub target from the same config ({"url","token"}), or None.
    When set, events and approvals go through the hub, so the soak also
    exercises the device's hub stream; health still comes from the device."""
    try:
        with open(config_path(), "r", encoding="utf-8") as f:
            cfg = json.load(f)
    except (OSError, ValueError):
        return None
    for t in cfg.get("targets", []) if isinstance(cfg, dict) else []:
        if isinstance(t, dict) and t.get("kind") == "hub" and t.get("url") and t.get("token"):
            return {"url": str(t["url"]).rstrip("/"), "token": str(t["token"])}
    return None


class Deck:
    def __init__(self, url, token, timeout=5, signed=True):
        self.url = url.rstrip("/")
        self.token = token
        self.timeout = timeout
        self.signed = signed      # the device: HMAC-signed; the hub: Bearer over TLS

    def request(self, method, path, body=None):
        """Returns (status, parsed_json_or_None). Raises OSError on network errors."""
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.url + path, data=data, method=method)
        if self.token and self.signed:
            req.add_header("Authorization", sign_request(self.token, method, _signed_path(self.url + path),
                                                         data or b"")[0])
        elif self.token:
            req.add_header("Authorization", "Bearer " + self.token)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                status, raw = r.status, r.read()
        except urllib.error.HTTPError as e:
            status, raw = e.code, e.read()
        try:
            return status, json.loads(raw) if raw else None
        except ValueError:
            return status, None


# ------------------------------------------------------------------- run ----

class Soak:
    def __init__(self, deck, csv_path, approval_hold_s=APPROVAL_HOLD_S, sleep=time.sleep, hub=None):
        self.deck = deck
        self.events_to = hub or deck   # v1.1: events and approvals via the relay hub when configured
        self.hub = hub                 # v1.1: and health from the hub, so the device can travel
        self.csv_path = csv_path
        self.approval_hold_s = approval_hold_s
        self.sleep = sleep
        self.step = 0

    def health_once(self):
        row = {k: "" for k in FIELDS}
        row["time"] = dt.datetime.now().astimezone().isoformat(timespec="seconds")
        try:
            if self.hub:
                status, wrap = self.hub.request("GET", "/api/v1/device-health")
                doc = wrap.get("health") if isinstance(wrap, dict) else None
                if status == 200 and wrap.get("age_s", 1e9) > HUB_HEALTH_MAX_AGE_S:
                    status, doc = 0, None   # stale: the device is off or has no internet
                    log("health: no report from the device for %ss" % wrap.get("age_s"))
            else:
                status, doc = self.deck.request("GET", "/api/v1/health")
            if status == 200 and isinstance(doc, dict):
                for k in FIELDS[1:]:
                    v = doc.get(k)
                    row[k] = "" if v is None else str(v)
                log("health: up %ss heap %s (min %s, block %s) psram %s rssi %s reset %s v%s hub %s" % tuple(
                    row[k] for k in FIELDS[1:]))
            elif status:
                log("health: HTTP %s" % status)
        except Exception as e:
            log("health: device unreachable (%s)" % e.__class__.__name__)
        append_row(self.csv_path, row)
        return row

    def events_once(self):
        ok = 0
        for i, (sid, project) in enumerate(SESSIONS):
            name, extra = CYCLE[(self.step + 3 * i) % len(CYCLE)]
            body = {"session_id": sid, "event": name, "host": "soak", "project": project}
            for k, v in extra.items():
                body[k] = TOOLS[(self.step + i) % len(TOOLS)] if v == "TOOL" else v
            try:
                status, _ = self.events_to.request("POST", "/api/v1/events", body)
                if status == 200:
                    ok += 1
                else:
                    log("event %s %s: HTTP %s" % (sid, name, status))
            except Exception as e:
                log("event %s %s: device unreachable (%s)" % (sid, name, e.__class__.__name__))
        self.step += 1
        return ok

    def approval_once(self):
        """Create an approval and cancel it. Never decides one."""
        body = {
            "session_id": SESSIONS[0][0],
            "project": SESSIONS[0][1],
            "host": "soak",
            "tool": "Bash",
            "summary": "soak test (cancels itself)",
            "detail": "Automated soak-test approval. It is cancelled within seconds; no decision is needed.",
            "timeout_s": 60,
        }
        try:
            status, doc = self.events_to.request("POST", "/api/v1/approvals", body)
        except Exception as e:
            log("approval create: device unreachable (%s)" % e.__class__.__name__)
            return False
        if status != 201 or not isinstance(doc, dict) or not doc.get("id"):
            log("approval create: HTTP %s" % status)
            return False
        aid = urllib.request.quote(str(doc["id"]), safe="")
        self.sleep(self.approval_hold_s)
        for attempt in range(3):
            try:
                status, _ = self.events_to.request("DELETE", "/api/v1/approvals/" + aid)
                if status in (200, 204, 404):   # 404: already timed out/gone
                    return True
                log("approval cancel: HTTP %s" % status)
            except Exception as e:
                log("approval cancel: device unreachable (%s)" % e.__class__.__name__)
            self.sleep(2)
        return False

    def run(self, health_every=HEALTH_EVERY_S, events_every=EVENTS_EVERY_S,
            approval_every=APPROVAL_EVERY_S, duration=None):
        start = time.monotonic()
        due = {"health": start, "events": start, "approval": start + min(30, approval_every)}
        every = {"health": health_every, "events": events_every, "approval": approval_every}
        jobs = {"health": self.health_once, "events": self.events_once, "approval": self.approval_once}
        while duration is None or time.monotonic() - start < duration:
            now = time.monotonic()
            for name in ("health", "events", "approval"):
                if now >= due[name]:
                    try:
                        jobs[name]()
                    except Exception as e:   # never die on one bad tick
                        log("%s: unexpected %s: %s" % (name, e.__class__.__name__, e))
                    while due[name] <= time.monotonic():
                        due[name] += every[name]
            nxt = min(due.values()) - time.monotonic()
            if duration is not None:
                nxt = min(nxt, start + duration - time.monotonic())
            if nxt > 0:
                self.sleep(nxt)


def append_row(path, row):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    new = not os.path.exists(path) or os.path.getsize(path) == 0
    with open(path, "a", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS)
        if new:
            w.writeheader()
        w.writerow(row)


def cmd_run(args):
    target = load_target() or {"url": "http://unused", "token": ""}
    if target["url"] == "http://unused" and not load_hub():
        sys.exit("no device or hub in %s (run the hook installer first)" % config_path())
    hub = load_hub()
    log("soak starting: device %s, csv %s (token %s), events and approvals via %s" % (
        target["url"], args.csv, "set" if target["token"] else "MISSING", hub["url"] if hub else "the device"))
    Soak(Deck(target["url"], target["token"]), args.csv,
         hub=Deck(hub["url"], hub["token"], timeout=20, signed=False) if hub else None).run()
    # With a hub, health comes from the hub too (the device may travel).


# ---------------------------------------------------------------- report ----

def _int(v):
    try:
        return int(float(v))
    except (TypeError, ValueError):
        return None


def load_rows(path):
    rows = []
    with open(path, newline="", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            try:
                t = dt.datetime.fromisoformat(r.get("time", ""))
            except ValueError:
                continue
            if t.tzinfo is None:
                t = t.astimezone()
            rows.append(dict(r, _t=t, _up=_int(r.get("uptime_s")), _heap=_int(r.get("free_heap"))))
    return rows


def analyse(rows):
    """Returns (passed, lines). Pure, so tests can call it."""
    lines = []
    online = [r for r in rows if r["_up"] is not None and r["_heap"] is not None]
    if not rows:
        return False, ["no rows"]
    span_h = (rows[-1]["_t"] - rows[0]["_t"]).total_seconds() / 3600
    lines.append("rows: %d (%d offline), span %.1f h (%.2f days of %d)" % (
        len(rows), len(rows) - len(online), span_h, span_h / 24, SOAK_DAYS))
    if not online:
        return False, lines + ["FAIL: device never answered"]

    versions = sorted({r.get("version") for r in online if r.get("version")})
    if versions:
        lines.append("firmware: %s" % ", ".join(versions))

    heaps = [r["_heap"] for r in online]
    lo = min(online, key=lambda r: r["_heap"])
    hi = max(online, key=lambda r: r["_heap"])
    lines.append("free_heap: min %d (%s), max %d (%s), last %d" % (
        lo["_heap"], lo["time"], hi["_heap"], hi["time"], heaps[-1]))
    mins = [_int(r.get("min_free_heap")) for r in online if _int(r.get("min_free_heap")) is not None]
    if mins:
        lines.append("min_free_heap (low-water): %d" % min(mins))
    blocks = [_int(r.get("largest_free_block")) for r in online if _int(r.get("largest_free_block")) is not None]
    if blocks:
        lines.append("largest_free_block: min %d, last %d" % (min(blocks), blocks[-1]))
    if len(online) >= 2:
        t0 = online[0]["_t"]
        xs = [(r["_t"] - t0).total_seconds() / 86400 for r in online]
        mx, my = sum(xs) / len(xs), sum(heaps) / len(heaps)
        den = sum((x - mx) ** 2 for x in xs)
        if den > 0:
            slope = sum((x - mx) * (y - my) for x, y in zip(xs, heaps)) / den
            lines.append("trend: %+.0f bytes/day (least squares)" % slope)

    failures = []
    reboots = []
    prev = None
    for r in online:
        if prev is not None and r["_up"] < prev["_up"]:
            reboots.append(r)
        prev = r
    crashes = 0
    for r in reboots:
        reason = r.get("reset_reason") or "unknown"
        crash = reason in CRASH_RESETS
        crashes += crash
        lines.append("%s before %s: uptime %s s, reset_reason %s" % (
            "REBOOT (crash)" if crash else "restart (normal)", r["time"], r["_up"], reason))
    if crashes:
        failures.append("%d reboot(s) from a crash or watchdog" % crashes)
    elif reboots:
        lines.append("%d normal restart(s) (power, battery, update): not failures" % len(reboots))
    if online[0]["_up"] is not None and online[0].get("reset_reason"):
        lines.append("reset reason at start: %s (uptime %s s)" % (online[0]["reset_reason"], online[0]["_up"]))

    # Heap: within each stretch of uptime (restarts reset the heap), the last
    # value must stay within 10% of the value 1 h into that stretch.
    segments, cur = [], []
    for r in online:
        if cur and r["_up"] < cur[-1]["_up"]:
            segments.append(cur)
            cur = []
        cur.append(r)
    if cur:
        segments.append(cur)
    checked = 0
    for seg in segments:
        one_h = seg[0]["_t"] + dt.timedelta(hours=1)
        base = next((r for r in seg if r["_t"] >= one_h), None)
        if base is None or base is seg[-1]:
            continue
        checked += 1
        limit = base["_heap"] * (1 - HEAP_DROP_LIMIT)
        drop = (base["_heap"] - seg[-1]["_heap"]) / base["_heap"] * 100 if base["_heap"] else 0
        hours = (seg[-1]["_t"] - seg[0]["_t"]).total_seconds() / 3600
        lines.append("stretch of %.1f h from %s: 1-hour baseline %d, final %d (%+.1f%%); limit %d" % (
            hours, seg[0]["time"], base["_heap"], seg[-1]["_heap"], -drop, limit))
        if seg[-1]["_heap"] < limit:
            failures.append("free heap fell %.1f%% within a stretch starting %s" % (drop, seg[0]["time"]))
    if not checked:
        failures.append("no stretch of more than 1 h of data, no baseline")
    hub_rows = [r for r in online if r.get("hub")]
    if hub_rows:
        up = sum(1 for r in hub_rows if r["hub"] == "connected")
        lines.append("hub stream: connected in %d of %d samples" % (up, len(hub_rows)))
        if (len(hub_rows) - up) / len(hub_rows) > HUB_DOWN_LIMIT:
            failures.append("hub stream down in %.0f%% of samples" % ((len(hub_rows) - up) * 100 / len(hub_rows)))
    if span_h < SOAK_DAYS * 24:
        lines.append("note: soak not complete yet (%.1f of %d days)" % (span_h / 24, SOAK_DAYS))

    if failures:
        lines.append("FAIL: " + "; ".join(failures))
        return False, lines
    lines.append("PASS")
    return True, lines


def cmd_report(args):
    try:
        rows = load_rows(args.csv)
    except OSError as e:
        print("cannot read %s: %s" % (args.csv, e))
        return 1
    passed, lines = analyse(rows)
    print("\n".join(lines))
    return 0 if passed else 1


# --------------------------------------------------------------- install ----

def unit_text(python):
    return """[Unit]
Description=AgentDeck 7-day soak test (NFR-5)
After=network-online.target
Wants=network-online.target

[Service]
ExecStart=%s -u %%h/.local/share/agentdeck-soak/soak.py run
Restart=on-failure
RestartSec=30

[Install]
WantedBy=default.target
""" % python


def ssh(host, script, check=True, input_text=None):
    r = subprocess.run(["ssh", host, script], input=input_text, text=True, capture_output=True)
    if check and r.returncode != 0:
        sys.exit("ssh %s failed (%d): %s" % (host, r.returncode, r.stderr.strip()))
    return r


def cmd_install(args):
    host = args.host
    ssh(host, "mkdir -p %s ~/.config/systemd/user" % REMOTE_DIR)
    r = subprocess.run(["scp", "-q", os.path.abspath(__file__), "%s:%s/soak.py" % (host, REMOTE_DIR)])
    if r.returncode != 0:
        sys.exit("scp failed")
    python = ssh(host, "command -v python3").stdout.strip() or "/usr/bin/python3"
    ssh(host, "cat > ~/.config/systemd/user/%s" % UNIT_NAME, input_text=unit_text(python))
    ssh(host, "test -f ~/.agentdeck/config.json || echo 'warning: ~/.agentdeck/config.json missing' >&2; "
              "systemctl --user daemon-reload && systemctl --user enable %s" % UNIT_NAME)
    st = ssh(host, "systemctl --user is-enabled %s; systemctl --user is-active %s" % (UNIT_NAME, UNIT_NAME),
             check=False).stdout.split()
    print("installed on %s: %s/soak.py, unit %s (%s, %s)" % (
        host, REMOTE_DIR, UNIT_NAME, st[0] if st else "?", st[1] if len(st) > 1 else "?"))
    print("start it with: python3 tools/soak.py start --host %s" % host)
    return 0


def cmd_systemctl(args):
    verb = args.cmd
    if verb == "status":
        r = ssh(args.host, "systemctl --user status --no-pager %s; echo; tail -n 3 %s/health.csv 2>/dev/null"
                % (UNIT_NAME, REMOTE_DIR), check=False)
        print(r.stdout, end="")
        return 0
    r = ssh(args.host, "systemctl --user %s %s && systemctl --user is-active %s" % (verb, UNIT_NAME, UNIT_NAME),
            check=False)
    print(r.stdout.strip() or r.stderr.strip())
    return 0 if verb == "stop" or r.returncode == 0 else 1


def cmd_remote_report(args):
    r = ssh(args.host, "python3 %s/soak.py report" % REMOTE_DIR, check=False)
    print(r.stdout, end="")
    return r.returncode


# ------------------------------------------------------------------ main ----

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("run", help="run the soak loop forever")
    p.add_argument("--csv", default=default_csv())
    p = sub.add_parser("report", help="analyse health.csv (exit 0 PASS / 1 FAIL)")
    p.add_argument("--csv", default=default_csv())
    p.add_argument("--host", help="run the report on this ssh host instead")
    for name in ("install", "start", "stop", "status"):
        p = sub.add_parser(name)
        p.add_argument("--host", required=True)
    args = ap.parse_args(argv)
    if args.cmd == "run":
        cmd_run(args)
        return 0
    if args.cmd == "report":
        return cmd_remote_report(args) if args.host else cmd_report(args)
    if args.cmd == "install":
        return cmd_install(args)
    return cmd_systemctl(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
