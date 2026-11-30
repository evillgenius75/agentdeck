#!/usr/bin/env python3
"""Drive fake Claude Code sessions on an AgentDeck (M2 acceptance tool).

Scenarios:
  states    8 sessions, each walked through every FR-3 state, ending in a mix
            so the urgency sort is visible on screen (default)
  evict     fill all 8 slots (one done), then add a 9th: the done one is evicted
  full      fill all 8 slots with working sessions, then a 9th must get 507
  latency   time 100 POST /events round trips (p50/p95)
  clear     DELETE every session on the device

Usage: AGENTDECK_TOKEN=... python3 tools/simulate.py [scenario] [--url URL] [--delay S]
Standard library only.
"""
import argparse
import json
import os
import statistics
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

PROJECTS = ["agentdeck", "website", "infra", "ml-pipeline", "docs", "mobile-app", "billing", "search"]
TOOLS = ["Read", "Edit", "Bash", "Grep", "Write", "WebFetch", "Glob", "Task"]


class Deck:
    def __init__(self, url, token):
        self.url = url.rstrip("/")
        self.token = token

    def request(self, method, path, body=None):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.url + path, data=data, method=method)
        req.add_header("Authorization", sign_request(self.token, method, _signed_path(self.url + path),
                                                     data or b"")[0])
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=5) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    def event(self, sid, event, project=None, tool=None, message=None, error=None):
        body = {"session_id": sid, "event": event, "host": "simulate"}
        if project:
            body["project"] = project
        if tool:
            body["tool"] = tool
        if message:
            body["message"] = message
        if error is not None:
            body["error"] = error
        code, resp = self.request("POST", "/api/v1/events", body)
        return code

    def sessions(self):
        code, resp = self.request("GET", "/api/v1/sessions")
        if code != 200:
            sys.exit(f"GET /sessions failed: {code}")
        doc = json.loads(resp)
        return doc["sessions"] if isinstance(doc, dict) else doc

    def clear(self):
        for s in self.sessions():
            self.request("DELETE", "/api/v1/sessions/" + urllib.request.quote(s["session_id"], safe=""))


def expect(code, want, what):
    status = "ok " if code == want else "BAD"
    print(f"  [{status}] {what}: {code}")
    return code == want


def sid(i):
    return f"sim-{i:02d}-{PROJECTS[i % len(PROJECTS)]}"


def scenario_states(d, delay):
    d.clear()
    print("Starting 8 sessions (idle)...")
    for i in range(8):
        d.event(sid(i), "SessionStart", project=PROJECTS[i])
    time.sleep(delay)
    print("All working, using tools...")
    for i in range(8):
        d.event(sid(i), "UserPromptSubmit", project=PROJECTS[i])
    for step in range(3):
        for i in range(8):
            d.event(sid(i), "PreToolUse", tool=TOOLS[(i + step) % len(TOOLS)])
            d.event(sid(i), "PostToolUse", tool=TOOLS[(i + step) % len(TOOLS)])
        time.sleep(delay)
    print("Session 1 waiting, 2 errored, 3 and 4 done, 5 ended (fades out in 10 s)...")
    d.event(sid(1), "Notification", message="Claude needs your permission to use Bash")
    time.sleep(delay)
    d.event(sid(2), "PostToolUse", tool="Bash", error="command failed: exit 1")
    time.sleep(delay)
    d.event(sid(3), "Stop")
    d.event(sid(4), "Stop")
    time.sleep(delay)
    d.event(sid(5), "Stop")
    d.event(sid(5), "SessionEnd")
    time.sleep(delay)
    print("Session 6 back to idle via a new SessionStart; session 0 keeps working.")
    d.event(sid(6), "SessionStart")
    d.event(sid(0), "PreToolUse", tool="Edit")
    print("Expected order: waiting(1), error(2), working(0,7), done(3,4[,5 fading]), idle(6)")
    for s in d.sessions():
        print(f"    {s.get('state', '?'):9} {s.get('project', '')}")


def scenario_evict(d, delay):
    d.clear()
    print("Filling 8 slots; slot 3 is done (and oldest done)...")
    for i in range(8):
        d.event(sid(i), "UserPromptSubmit", project=PROJECTS[i])
        if i == 3:
            d.event(sid(i), "Stop")
    time.sleep(delay)
    ok = expect(d.event("sim-09-new", "UserPromptSubmit", project="ninth"), 200, "9th session accepted")
    ids = {s["session_id"] for s in d.sessions()}
    ok &= expect(0 if sid(3) not in ids else 1, 0, f"{sid(3)} evicted (0 = gone)")
    ok &= expect(len(ids), 8, "session count")
    print("PASS" if ok else "FAIL")
    return ok


def scenario_full(d, delay):
    d.clear()
    for i in range(8):
        d.event(sid(i), "UserPromptSubmit", project=PROJECTS[i])
    time.sleep(delay)
    ok = expect(d.event("sim-09-new", "UserPromptSubmit", project="ninth"), 507, "9th refused when none are done")
    print("PASS" if ok else "FAIL")
    return ok


def scenario_latency(d, delay):
    d.clear()
    times = []
    for n in range(100):
        t0 = time.perf_counter()
        code = d.event("sim-latency", "PreToolUse", project="latency", tool=TOOLS[n % len(TOOLS)])
        times.append((time.perf_counter() - t0) * 1000)
        if code != 200:
            sys.exit(f"event {n} failed: {code}")
    times.sort()
    p95 = times[94]
    print(f"POST /events round trip over 100: p50 {statistics.median(times):.0f} ms, p95 {p95:.0f} ms, max {times[-1]:.0f} ms")
    print("(the UI redraws within ~5 ms of the store changing; watch the tool name on the card)")
    return p95 < 300


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("scenario", nargs="?", default="states", choices=["states", "evict", "full", "latency", "clear"])
    ap.add_argument("--url", default=os.environ.get("AGENTDECK_URL", "http://agentdeck.local:8080"))
    ap.add_argument("--delay", type=float, default=1.5, help="seconds between steps (to watch the screen)")
    args = ap.parse_args()
    token = os.environ.get("AGENTDECK_TOKEN")
    if not token:
        sys.exit("set AGENTDECK_TOKEN (shown on the device: press S)")
    d = Deck(args.url, token)
    if args.scenario == "clear":
        d.clear()
        print("cleared")
        return
    ok = {"states": scenario_states, "evict": scenario_evict, "full": scenario_full, "latency": scenario_latency}[
        args.scenario
    ](d, args.delay)
    if ok is False:
        sys.exit(1)


if __name__ == "__main__":
    main()
