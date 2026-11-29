"""Tests for tools/soak.py (M6 soak test, PRD NFR-5): health CSV rows, events,
approvals only created and cancelled (never decided), offline tolerance, and
the report's PASS/FAIL logic."""
import csv
import datetime as dt
import json
import os
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
SOAK = os.path.join(HERE, "..", "..", "tools", "soak.py")
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
import soak  # noqa: E402

TOKEN = "soaktesttoken1234567890"

HEALTH = {"version": "1.0.0", "uptime_s": 3600, "free_heap": 150000, "min_free_heap": 120000,
          "largest_free_block": 90000, "free_psram": 7000000, "rssi": -55, "reset_reason": "poweron",
          "pending_approvals": 0, "hub": "connected"}



def authorized(a, method, path, body):
    """The device's v1.4.4 HMAC check (or Bearer, as the hub takes)."""
    import agentdeck_hook
    a = a or ""
    if a == "Bearer " + TOKEN:
        return True
    if not a.startswith("AgentDeck "):
        return False
    f = dict(kv.split("=", 1) for kv in a[len("AgentDeck "):].split(","))
    raw = json.dumps(body).encode() if body is not None else b""
    return agentdeck_hook.sign_request(TOKEN, method, path.split("?")[0], raw, ts=f["ts"], nonce=f["nonce"])[0] == a

class FakeDeck:
    def __init__(self):
        self.requests = []   # (method, path, auth, body)
        self.lock = threading.Lock()
        self.next_id = 0
        self.health_age = 3
        deck = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _handle(self, method):
                n = int(self.headers.get("Content-Length") or 0)
                body = json.loads(self.rfile.read(n)) if n else None
                with deck.lock:
                    deck.requests.append((method, self.path, self.headers.get("Authorization"), body))
                if method == "GET" and self.path == "/api/v1/health":
                    return self._send(200, HEALTH)
                if not authorized(self.headers.get("Authorization"), method, self.path, body):
                    return self._send(401, {"error": "unauthorized"})
                if method == "GET" and self.path == "/api/v1/device-health":
                    return self._send(200, {"age_s": deck.health_age, "health": HEALTH})
                if method == "POST" and self.path == "/api/v1/events":
                    return self._send(200, {"ok": True})
                if method == "POST" and self.path == "/api/v1/approvals":
                    with deck.lock:
                        deck.next_id += 1
                        aid = "a%d" % deck.next_id
                    return self._send(201, {"id": aid})
                if method == "DELETE" and self.path.startswith("/api/v1/approvals/"):
                    return self._send(200, {"ok": True})
                return self._send(404, {"error": "no"})

            def _send(self, code, doc):
                raw = json.dumps(doc).encode()
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

            def do_GET(self):
                self._handle("GET")

            def do_POST(self):
                self._handle("POST")

            def do_DELETE(self):
                self._handle("DELETE")

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.url = "http://127.0.0.1:%d" % self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


@pytest.fixture
def deck():
    d = FakeDeck()
    yield d
    d.close()


def make_soak(url, tmp_path):
    return soak.Soak(soak.Deck(url, TOKEN, timeout=2), str(tmp_path / "health.csv"),
                     approval_hold_s=0, sleep=lambda s: None)


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def test_health_rows(deck, tmp_path):
    s = make_soak(deck.url, tmp_path)
    s.health_once()
    s.health_once()
    rows = read_csv(tmp_path / "health.csv")
    assert len(rows) == 2
    assert list(rows[0].keys()) == soak.FIELDS
    r = rows[0]
    assert r["uptime_s"] == "3600" and r["free_heap"] == "150000" and r["min_free_heap"] == "120000"
    assert r["largest_free_block"] == "90000" and r["free_psram"] == "7000000"
    assert r["rssi"] == "-55" and r["reset_reason"] == "poweron" and r["version"] == "1.0.0"
    dt.datetime.fromisoformat(r["time"])


def test_health_offline_writes_blank_row(tmp_path):
    s = make_soak("http://127.0.0.1:9", tmp_path)   # nothing listens on port 9
    s.health_once()
    rows = read_csv(tmp_path / "health.csv")
    assert len(rows) == 1 and rows[0]["time"] and rows[0]["free_heap"] == "" and rows[0]["uptime_s"] == ""


def test_events_three_sessions_cycle_with_soak_host(deck, tmp_path):
    s = make_soak(deck.url, tmp_path)
    for _ in range(len(soak.CYCLE)):
        assert s.events_once() == 3
    posts = [b for m, p, a, b in deck.requests if m == "POST" and p == "/api/v1/events"]
    assert len(posts) == 3 * len(soak.CYCLE)
    assert all(b["host"] == "soak" for b in posts)
    assert {b["session_id"] for b in posts} == {"soak-1", "soak-2", "soak-3"}
    for sid in ("soak-1", "soak-2", "soak-3"):
        events = {b["event"] for b in posts if b["session_id"] == sid}
        assert {"SessionStart", "PreToolUse", "Notification", "Stop", "SessionEnd"} <= events
    assert all(a.startswith("AgentDeck ") and TOKEN not in a for m, p, a, b in deck.requests)   # signed


def test_approval_created_then_cancelled_never_decided(deck, tmp_path):
    s = make_soak(deck.url, tmp_path)
    assert s.approval_once()
    assert s.approval_once()
    reqs = [(m, p) for m, p, a, b in deck.requests]
    assert reqs == [("POST", "/api/v1/approvals"), ("DELETE", "/api/v1/approvals/a1"),
                    ("POST", "/api/v1/approvals"), ("DELETE", "/api/v1/approvals/a2")]
    for m, p, a, b in deck.requests:
        assert not {"decision", "allow", "deny"} & set(b or {})
        assert "/decide" not in p and "decision" not in p


def test_run_loop_all_jobs_and_only_safe_approval_calls(deck, tmp_path):
    s = soak.Soak(soak.Deck(deck.url, TOKEN, timeout=2), str(tmp_path / "health.csv"), approval_hold_s=0)
    s.run(health_every=0.2, events_every=0.1, approval_every=0.3, duration=1.2)
    rows = read_csv(tmp_path / "health.csv")
    assert len(rows) >= 3
    events = [r for r in deck.requests if r[1] == "/api/v1/events"]
    assert len(events) >= 9
    appr = [(m, p) for m, p, a, b in deck.requests if p.startswith("/api/v1/approvals")]
    assert len(appr) >= 4 and all(m in ("POST", "DELETE") for m, p in appr)
    assert sum(1 for m, p in appr if m == "POST") == sum(1 for m, p in appr if m == "DELETE")


def test_run_survives_offline_device(tmp_path):
    s = soak.Soak(soak.Deck("http://127.0.0.1:9", TOKEN, timeout=1), str(tmp_path / "health.csv"),
                  approval_hold_s=0)
    s.run(health_every=0.2, events_every=0.2, approval_every=0.2, duration=0.5)
    assert s.approval_once() is False
    assert len(read_csv(tmp_path / "health.csv")) >= 2


def test_token_never_printed(deck, tmp_path, capsys):
    s = make_soak(deck.url, tmp_path)
    s.health_once()
    s.events_once()
    s.approval_once()
    soak.Soak(soak.Deck("http://127.0.0.1:9", TOKEN, timeout=1), str(tmp_path / "x.csv"),
              sleep=lambda x: None).approval_once()
    out = capsys.readouterr()
    assert TOKEN not in out.out and TOKEN not in out.err


def test_load_target_uses_first_hook_target(tmp_path, monkeypatch):
    cfg = tmp_path / "config.json"
    cfg.write_text(json.dumps({"targets": [{"url": "http://10.0.0.5:8080/", "token": "t1"},
                                           {"url": "http://other", "token": "t2"}]}))
    monkeypatch.setenv("AGENTDECK_CONFIG", str(cfg))
    monkeypatch.delenv("AGENTDECK_URL", raising=False)
    monkeypatch.delenv("AGENTDECK_TOKEN", raising=False)
    assert soak.load_target() == {"url": "http://10.0.0.5:8080", "token": "t1"}
    monkeypatch.setenv("AGENTDECK_CONFIG", str(tmp_path / "missing.json"))
    assert soak.load_target() is None


# ---------------------------------------------------------------- report ----

T0 = dt.datetime(2026, 12, 1, 0, 0, tzinfo=dt.timezone.utc)


def write_csv(path, samples):
    """samples: list of (minutes, uptime_s or None, free_heap or None, reset_reason)."""
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=soak.FIELDS)
        w.writeheader()
        for mins, up, heap, rr in samples:
            w.writerow({"time": (T0 + dt.timedelta(minutes=mins)).isoformat(),
                        "uptime_s": "" if up is None else up, "free_heap": "" if heap is None else heap,
                        "min_free_heap": "" if heap is None else heap - 10000,
                        "largest_free_block": "" if heap is None else 80000,
                        "free_psram": 7000000, "rssi": -60, "reset_reason": rr, "version": "1.0.0"})


def healthy(days=7, heap_at=lambda m: 150000):
    return [(m, 100 + m * 60, heap_at(m), "poweron") for m in range(0, days * 24 * 60 + 1, 5)]


def report(path):
    return subprocess.run([sys.executable, SOAK, "report", "--csv", str(path)], capture_output=True, text=True)


def test_report_healthy_passes(tmp_path):
    p = tmp_path / "h.csv"
    write_csv(p, healthy(heap_at=lambda m: 150000 - (m % 30) * 100))   # noisy but flat
    r = report(p)
    assert r.returncode == 0, r.stdout
    assert "PASS" in r.stdout and "free_heap: min" in r.stdout and "trend:" in r.stdout


def test_report_small_drop_within_10_percent_passes(tmp_path):
    p = tmp_path / "h.csv"
    write_csv(p, healthy(heap_at=lambda m: 150000 if m <= 60 else 140000))   # -6.7%
    assert report(p).returncode == 0


def test_report_heap_drop_over_10_percent_fails(tmp_path):
    p = tmp_path / "h.csv"
    total = 7 * 24 * 60
    write_csv(p, healthy(heap_at=lambda m: 150000 if m <= 60 else int(150000 - 20000 * m / total)))
    r = report(p)
    assert r.returncode == 1
    assert "FAIL" in r.stdout and "free heap fell" in r.stdout


def test_report_reboot_fails_and_shows_reset_reason(tmp_path):
    p = tmp_path / "h.csv"
    s = healthy()
    i = len(s) // 2
    s = s[:i] + [(m, 30 + (m - s[i][0]) * 60, h, "task_wdt") for m, up, h, rr in s[i:]]
    write_csv(p, s)
    r = report(p)
    assert r.returncode == 1
    assert "REBOOT (crash)" in r.stdout and "task_wdt" in r.stdout and "1 reboot" in r.stdout


def test_report_offline_rows_are_not_reboots(tmp_path):
    p = tmp_path / "h.csv"
    s = healthy()
    s = [(m, None, None, "") if 2000 <= m < 2100 else x for x, (m, up, h, rr) in zip(s, s)]
    write_csv(p, s)
    r = report(p)
    assert r.returncode == 0, r.stdout
    assert "offline" in r.stdout


def test_report_under_one_hour_fails(tmp_path):
    p = tmp_path / "h.csv"
    write_csv(p, [(m, 100 + m * 60, 150000, "poweron") for m in range(0, 50, 5)])
    r = report(p)
    assert r.returncode == 1 and "1 h of data" in r.stdout


def test_report_missing_file_fails(tmp_path):
    assert report(tmp_path / "nope.csv").returncode == 1


def test_hub_gets_events_and_approvals_device_gets_health(tmp_path):
    dev, hub = FakeDeck(), FakeDeck()
    try:
        s = soak.Soak(soak.Deck(dev.url, TOKEN, timeout=2), str(tmp_path / "h.csv"), approval_hold_s=0,
                      sleep=lambda x: None, hub=soak.Deck(hub.url, TOKEN, timeout=2))
        s.health_once()
        s.events_once()
        assert s.approval_once()
        assert dev.requests == []                       # the device may be anywhere: all via the hub
        paths = [p for m, p, a, b in hub.requests]
        assert paths[0] == "/api/v1/device-health"
        assert paths.count("/api/v1/events") == 3 and "/api/v1/approvals" in paths
        row = read_csv(tmp_path / "h.csv")[0]
        assert row["hub"] == "connected" and row["free_heap"] == "150000"
    finally:
        dev.close()
        hub.close()


def test_load_hub(tmp_path, monkeypatch):
    cfg = tmp_path / "config.json"
    cfg.write_text(json.dumps({"targets": [{"url": "http://dev:8080", "token": "d"},
                                           {"url": "https://hub.ts.net/", "token": "h", "kind": "hub"}]}))
    monkeypatch.setenv("AGENTDECK_CONFIG", str(cfg))
    assert soak.load_hub() == {"url": "https://hub.ts.net", "token": "h"}
    monkeypatch.delenv("AGENTDECK_URL", raising=False)
    monkeypatch.delenv("AGENTDECK_TOKEN", raising=False)
    assert soak.load_target()["url"] == "http://dev:8080"   # the device, never the hub


def test_report_fails_when_hub_mostly_down(tmp_path):
    p = tmp_path / "h.csv"
    write_csv(p, healthy())
    rows = read_csv(p)
    for i, r in enumerate(rows):
        r["hub"] = "connecting" if i % 10 == 0 else "connected"
    with open(p, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=soak.FIELDS)
        w.writeheader()
        w.writerows(rows)
    r = report(p)
    assert r.returncode == 1 and "hub stream down" in r.stdout


def test_stale_hub_health_is_an_offline_row(tmp_path):
    hub = FakeDeck()
    hub.health_age = 3600
    try:
        s = soak.Soak(soak.Deck("http://127.0.0.1:9", TOKEN, timeout=1), str(tmp_path / "h.csv"),
                      approval_hold_s=0, sleep=lambda x: None, hub=soak.Deck(hub.url, TOKEN, timeout=2))
        assert s.health_once()["free_heap"] == ""
    finally:
        hub.close()


def test_report_power_restart_is_not_a_failure(tmp_path):
    p = tmp_path / "h.csv"
    s = healthy()
    i = len(s) // 2
    s = s[:i] + [(m, 30 + (m - s[i][0]) * 60, h, "power_on") for m, up, h, rr in s[i:]]
    write_csv(p, s)
    r = report(p)
    assert r.returncode == 0, r.stdout
    assert "restart (normal)" in r.stdout and "PASS" in r.stdout


def test_report_heap_leak_within_a_stretch_fails(tmp_path):
    p = tmp_path / "h.csv"
    s = healthy(days=2)
    i = len(s) // 2   # restart halfway; the second stretch leaks
    s = s[:i] + [(m, 30 + (m - s[i][0]) * 60, 150000 - (m - s[i][0]) * 20, "power_on") for m, up, h, rr in s[i:]]
    write_csv(p, s)
    r = report(p)
    assert r.returncode == 1 and "within a stretch" in r.stdout
