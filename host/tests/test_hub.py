"""Tests for host/agentdeck_hub.py and the hub routes in agentdeck_relay.py (v1.1 M8)."""
import http.client
import json
import os
import sys
import threading
import time

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import agentdeck_hub as hubmod  # noqa: E402
import agentdeck_relay as relay  # noqa: E402


class Clock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


def ev(sid="s1", event="UserPromptSubmit", **kw):
    b = {"session_id": sid, "event": event, "project": "web", "host": "laptop"}
    b.update(kw)
    return b


def appr(sid="s1", **kw):
    b = {"session_id": sid, "tool": "Bash", "project": "web", "host": "laptop",
         "summary": "rm -rf build", "detail": "cmd", "timeout_s": 60}
    b.update(kw)
    return b


class Device:
    """Runs Hub.stream on a thread and collects what it writes."""

    def __init__(self, hub):
        self.lines = []
        self.stopped = False
        self.t = threading.Thread(target=hub.stream, args=(self.lines.append, lambda: self.stopped), daemon=True)
        self.t.start()

    def wait_for(self, pred, timeout=3):
        end = time.time() + timeout
        while time.time() < end:
            if any(pred(l) for l in list(self.lines)):
                return True
            time.sleep(0.01)
        return False

    def stop(self):
        self.stopped = True
        self.t.join(3)


def wait_devices(h, n):
    end = time.time() + 3
    while h.devices != n and time.time() < end:
        time.sleep(0.01)
    assert h.devices == n


# ---- events -------------------------------------------------------------------

def test_event_validation():
    h = hubmod.Hub()
    assert h.post_event(ev())[0] == 200
    assert h.post_event({"event": "Stop"})[0] == 400
    assert h.post_event(ev(event="ApprovalCreated"))[0] == 400   # device-internal
    assert h.post_event(ev(event="Bogus"))[0] == 400
    assert h.post_event([1, 2])[0] == 400


def test_event_fields_clipped_and_unknown_dropped():
    h = hubmod.Hub()
    h.post_event(ev(project="p" * 100, message="m" * 500, extra="x", error="boom"))
    body = h.events[-1][2]
    assert len(body["project"]) == 47 and len(body["message"]) == 200
    assert "extra" not in body and body["error"] == "boom"


def test_out_of_order_events_dropped():
    h = hubmod.Hub()
    h.post_event(ev("a", "Stop", ts=2000))
    assert h.post_event(ev("a", "PostToolUse", ts=1000)) == (200, {"ok": True, "stale": True})
    h.post_event(ev("b", "PostToolUse", ts=1000))   # other sessions are independent
    h.post_event(ev("a", "UserPromptSubmit"))        # no ts (LAN-style body): always kept
    assert [b["event"] for _, _, b in h.events] == ["Stop", "PostToolUse", "UserPromptSubmit"]
    assert "ts" not in h.events[0][2]


def test_stream_replays_then_forwards_live():
    h = hubmod.Hub()
    h.post_event(ev("a", "SessionStart"))
    h.post_event(ev("a", "PreToolUse", tool="Edit"))
    d = Device(h)
    try:
        assert d.wait_for(lambda l: l.get("event", {}).get("tool") == "Edit")
        assert d.lines[0] == {"type": "reset"}
        assert [l["event"]["event"] for l in d.lines[1:3]] == ["SessionStart", "PreToolUse"]
        assert all(l["age_ms"] >= 0 for l in d.lines[1:3])
        h.post_event(ev("a", "Stop", message="done"))
        assert d.wait_for(lambda l: l.get("event", {}).get("event") == "Stop")
    finally:
        d.stop()


def test_ring_drops_events_after_24h():
    c = Clock()
    h = hubmod.Hub(clock=c)
    h.post_event(ev("old"))
    c.t += 24 * 3600 + 1
    h.post_event(ev("new"))
    assert [b["session_id"] for _, _, b in h.events] == ["new"]


# ---- approvals ------------------------------------------------------------------

def test_approval_refused_without_device():
    h = hubmod.Hub()
    code, body = h.create_approval(appr())
    assert code == 503 and "no device" in body["error"]


def test_approval_flow_allow():
    h = hubmod.Hub()
    d = Device(h)
    try:
        wait_devices(h, 1)
        code, body = h.create_approval(appr())
        assert code == 201 and len(body["id"]) == 32
        aid = body["id"]
        assert d.wait_for(lambda l: l.get("type") == "approval" and l["id"] == aid)
        shown = [l for l in d.lines if l.get("type") == "approval"][0]
        assert shown["summary"] == "rm -rf build" and shown["remaining_s"] >= 59
        result = {}
        t = threading.Thread(target=lambda: result.update(r=h.get_approval(aid, wait=5)))
        t.start()
        time.sleep(0.1)
        assert h.decide(aid, {"decision": "allow", "via": "key"})[0] == 200
        t.join(3)
        assert result["r"] == (200, {"id": aid, "decision": "allow", "remaining_s": 0})
        assert d.wait_for(lambda l: l.get("type") == "approval_closed" and l["decision"] == "allow")
    finally:
        d.stop()


def test_deny_reason_cleaned():
    h = hubmod.Hub()
    h.devices = 1
    aid = h.create_approval(appr())[1]["id"]
    h.decide(aid, {"decision": "deny", "message": "use\nstaging\x07  db " + "x" * 300})
    code, body = h.get_approval(aid)
    assert body["decision"] == "deny"
    assert body["message"].startswith("use staging db x") and len(body["message"]) == 200


def test_decision_single_use_and_validated():
    h = hubmod.Hub()
    h.devices = 1
    aid = h.create_approval(appr())[1]["id"]
    assert h.decide(aid, {"decision": "maybe"})[0] == 400
    assert h.decide(aid, {})[0] == 400
    assert h.decide(aid, {"decision": "deny"})[0] == 200
    code, body = h.decide(aid, {"decision": "allow"})
    assert code == 409 and body["decision"] == "deny"   # first decision stands
    assert h.decide("0" * 32, {"decision": "allow"})[0] == 404


def test_expiry_never_allows():
    c = Clock()
    h = hubmod.Hub(clock=c)
    h.devices = 1
    aid = h.create_approval(appr(timeout_s=10))[1]["id"]
    c.t += 10
    assert h.get_approval(aid)[1]["decision"] == "expired"
    assert h.decide(aid, {"decision": "allow"})[0] == 409


def test_cancel_and_timeout_clamp_and_limit():
    c = Clock()
    h = hubmod.Hub(clock=c)
    h.devices = 1
    aid = h.create_approval(appr(timeout_s=1))[1]["id"]
    assert h.approvals[aid].timeout_s == 5
    assert h.create_approval(appr(timeout_s="60"))[0] == 400
    assert h.cancel_approval(aid)[1]["decision"] == "cancelled"
    assert h.decide(aid, {"decision": "allow"})[0] == 409
    for i in range(8):
        assert h.create_approval(appr("s%d" % i))[0] == 201
    assert h.create_approval(appr("s9"))[0] == 503
    c.t += hubmod.KEEP_RESOLVED_S + 1
    assert h.get_approval(aid)[0] == 404   # resolved approvals are forgotten after 2 min


def test_reconnect_resends_pending_approvals():
    h = hubmod.Hub()
    d1 = Device(h)
    wait_devices(h, 1)
    aid = h.create_approval(appr())[1]["id"]
    d1.stop()
    d2 = Device(h)
    try:
        assert d2.wait_for(lambda l: l.get("type") == "approval" and l["id"] == aid)
    finally:
        d2.stop()


# ---- presence (v1.5.1) -------------------------------------------------------------

def test_short_drop_holds_approvals_for_the_device():
    c = Clock()
    h = hubmod.Hub(clock=c)
    d1 = Device(h)
    wait_devices(h, 1)
    h.device_alive()
    assert h.create_approval(appr("s1"))[0] == 201           # present
    d1.stop()
    wait_devices(h, 0)
    c.t += 30
    code, body = h.create_approval(appr("s2"))               # dropped 30 s ago: held
    assert code == 201
    c.t += 10
    d2 = Device(h)
    try:
        assert d2.wait_for(lambda l: l.get("type") == "approval" and l["id"] == body["id"]
                           and l["remaining_s"] == 50)
    finally:
        d2.stop()


def test_device_away_past_the_grace_is_refused_at_once():
    c = Clock()
    h = hubmod.Hub(clock=c)
    h.device_alive()
    c.t += hubmod.RECONNECT_GRACE_S + 1
    code, body = h.create_approval(appr())
    assert code == 503 and "no device" in body["error"]


def test_a_silent_stream_is_not_presence():
    """Funnel keeps a switched-off device's socket open: without beats, the
    stream stops counting once the grace ends."""
    c = Clock()
    h = hubmod.Hub(clock=c)
    d = Device(h)
    try:
        wait_devices(h, 1)
        h.device_alive()
        c.t += hubmod.PRESENT_S + 1
        assert h._presence(c()) == "recent"
        assert h.create_approval(appr("s1"))[0] == 201       # still within the grace
        c.t += hubmod.RECONNECT_GRACE_S
        assert h.create_approval(appr("s2"))[0] == 503
    finally:
        d.stop()


def test_older_firmware_without_beats_works_as_before():
    c = Clock()
    h = hubmod.Hub(clock=c)
    d = Device(h)
    wait_devices(h, 1)
    c.t += 3600                                               # an open stream is enough
    assert h.create_approval(appr("s1"))[0] == 201
    d.stop()
    wait_devices(h, 0)
    c.t += 10
    assert h.create_approval(appr("s2"))[0] == 201           # the drop starts the grace
    c.t += hubmod.RECONNECT_GRACE_S
    assert h.create_approval(appr("s3"))[0] == 503


# ---- relay routes and token roles -------------------------------------------------

@pytest.fixture
def server(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path))
    cfg = relay.load_config(create=True)
    cfg["hooks"] = {"laptop": "H" * 32, "desk": "D" * 32}
    r = relay.Relay(cfg)
    srv = relay.ThreadingHTTPServer(("127.0.0.1", 0), relay.make_handler(r))
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    s = type("S", (), {})()
    s.port, s.device, s.hook, s.relay = srv.server_address[1], cfg["token"], "H" * 32, r
    s.desk = "D" * 32
    yield s
    srv.shutdown()
    srv.server_close()


def call(s, method, path, token=None, body=None, timeout=10):
    conn = http.client.HTTPConnection("127.0.0.1", s.port, timeout=timeout)
    h = {"Content-Type": "application/json"}
    if token:
        h["Authorization"] = "Bearer " + token
    conn.request(method, path, body=json.dumps(body).encode() if body is not None else None, headers=h)
    resp = conn.getresponse()
    raw = resp.read()
    conn.close()
    try:
        return resp.status, json.loads(raw) if raw else None
    except ValueError:
        return resp.status, raw


def test_health_needs_no_token(server):
    code, body = call(server, "GET", "/api/v1/health")
    assert code == 200 and body["hub"] is True and "devices" not in body   # SEC-8
    code, body = call(server, "GET", "/api/v1/health", server.hook)
    assert body["devices"] == 0


def test_hook_token_posts_events_but_cannot_stream_or_decide(server):
    assert call(server, "POST", "/api/v1/events", server.hook, ev())[0] == 200
    assert call(server, "GET", "/api/v1/sessions", server.hook)[0] == 200
    assert call(server, "GET", "/api/v1/stream", server.hook)[0] == 401
    server.relay.hub.devices = 1
    aid = call(server, "POST", "/api/v1/approvals", server.hook, appr())[1]["id"]
    assert call(server, "POST", "/api/v1/approvals/%s/decision" % aid, server.hook, {"decision": "allow"})[0] == 401
    assert call(server, "GET", "/api/v1/approvals/%s" % aid, server.hook)[1]["decision"] == "pending"
    assert call(server, "POST", "/v1/chat", server.hook, {"message": "hi"})[0] == 401   # chat is device-only


def test_hook_token_name_is_the_host_and_approvals_are_budgeted(server):
    """SEC-4: a hook can't claim another machine's name or flood the device.
    S-4: hidden_bytes reaches the device."""
    server.relay.hub.devices = 1
    call(server, "POST", "/api/v1/approvals", server.hook, appr(host="someone-else", hidden_bytes=2048))
    a = next(iter(server.relay.hub.approvals.values()))
    assert a.req["host"] == "laptop" and a.req["hidden_bytes"] == 2048
    server.relay.budget.limit = 2
    codes = [call(server, "POST", "/api/v1/approvals", server.hook, appr(sid="s%d" % i))[0] for i in range(3)]
    assert codes[-1] == 429


def test_bad_tokens_rejected(server):
    assert call(server, "POST", "/api/v1/events", "wrong" * 8, ev())[0] == 401
    assert call(server, "POST", "/api/v1/events", None, ev())[0] == 401
    assert call(server, "GET", "/api/v1/stream", None)[0] == 401


def test_device_decides_over_http(server):
    server.relay.hub.devices = 1
    aid = call(server, "POST", "/api/v1/approvals", server.hook, appr())[1]["id"]
    code, body = call(server, "POST", "/api/v1/approvals/%s/decision" % aid, server.device,
                      {"decision": "deny", "message": "not now", "via": "key"})
    assert code == 200
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.hook)[1] == \
        {"id": aid, "decision": "deny", "remaining_s": 0, "message": "not now"}
    assert call(server, "DELETE", "/api/v1/approvals/%s" % aid, server.hook)[1]["decision"] == "deny"


def test_bad_ids_and_bodies(server):
    assert call(server, "GET", "/api/v1/approvals/../../etc", server.hook)[0] == 404
    assert call(server, "GET", "/api/v1/approvals/abc", server.hook)[0] == 404
    conn = http.client.HTTPConnection("127.0.0.1", server.port, timeout=5)
    conn.request("POST", "/api/v1/events", body=b"x" * 9000,
                 headers={"Authorization": "Bearer " + server.hook, "Content-Type": "application/json"})
    assert conn.getresponse().status == 413
    conn.close()


def test_stream_over_http(server):
    call(server, "POST", "/api/v1/events", server.hook, ev("a", "SessionStart"))
    conn = http.client.HTTPConnection("127.0.0.1", server.port, timeout=5)
    conn.request("GET", "/api/v1/stream", headers={"Authorization": "Bearer " + server.device})
    resp = conn.getresponse()
    assert resp.status == 200 and resp.getheader("Content-Type") == "application/x-ndjson"
    first = json.loads(resp.fp.readline())
    second = json.loads(resp.fp.readline())
    assert first == {"type": "reset"} and second["event"]["event"] == "SessionStart"
    end = time.time() + 3
    while server.relay.hub.devices != 1 and time.time() < end:
        time.sleep(0.01)
    aid = call(server, "POST", "/api/v1/approvals", server.hook, appr())[1]["id"]
    line = json.loads(resp.fp.readline())
    assert line["type"] == "approval" and line["id"] == aid
    conn.close()


def test_add_and_revoke_hook_cli(tmp_path, monkeypatch, capsys):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path))
    relay.load_config(create=True)
    assert relay.main(["add-hook", "laptop"]) == 0
    tok = capsys.readouterr().out.strip()
    assert len(tok) == 32 and relay.load_config()["hooks"]["laptop"] == tok
    assert relay.main(["add-hook", "../evil"]) == 2
    capsys.readouterr()
    assert relay.main(["list-hooks"]) == 0
    assert capsys.readouterr().out.strip() == "laptop"
    assert relay.main(["revoke-hook", "laptop"]) == 0
    assert relay.load_config()["hooks"] == {}
    assert oct(os.stat(tmp_path / "config.json").st_mode & 0o777) == "0o600"


def test_device_alive_needs_the_device_token(server):
    assert call(server, "POST", "/api/v1/device-alive", server.hook, {})[0] == 401
    assert call(server, "POST", "/api/v1/device-alive", None, {})[0] == 401
    assert call(server, "POST", "/api/v1/device-alive", server.device, {})[0] == 200
    assert server.relay.hub.beats and server.relay.hub.heard is not None


def test_device_health_report(server):
    assert call(server, "GET", "/api/v1/device-health", server.hook)[0] == 404
    h = {"version": "1.1.0", "uptime_s": 99, "free_heap": 140000, "nested": {"x": 1}, "rssi": -60}
    assert call(server, "POST", "/api/v1/device-health", server.hook, h)[0] == 401   # only the device
    assert call(server, "POST", "/api/v1/device-health", server.device, h)[0] == 200
    code, body = call(server, "GET", "/api/v1/device-health", server.hook)
    assert code == 200 and body["age_s"] == 0
    assert body["health"] == {"version": "1.1.0", "uptime_s": 99, "free_heap": 140000, "rssi": -60}
    assert call(server, "GET", "/api/v1/device-health")[0] == 401


def test_usage_survives_a_restart(tmp_path):
    """v1.4.4: a relay restart (deploy) mustn't blank the device's usage ring."""
    path = str(tmp_path / "usage.json")
    h = hubmod.Hub(usage_path=path)
    assert h.put_usage({"rate_limits": {"five_hour": {"used_percentage": 42, "resets_at": 1800000000}}}, "srv")[0] == 200
    h2 = hubmod.Hub(usage_path=path)
    m = h2.usage_message(h2.clock())
    assert m["host"] == "srv" and m["windows"][0]["pct"] == 42 and m["age_s"] < 5
    assert hubmod.Hub(usage_path=str(tmp_path / "none.json")).usage is None


# ---- v1.5 (2026-11-29 re-audit) ---------------------------------------------------

def test_approvals_are_scoped_to_their_creator():
    """N-12: only the creating token (or the device) can poll or cancel."""
    h = hubmod.Hub()
    h.devices = 1
    aid = h.create_approval(appr(), owner=("hook", "laptop"))[1]["id"]
    assert h.get_approval(aid, 0, ("hook", "desk"))[0] == 404
    assert h.get_approval(aid, 0, ("runner", "laptop"))[0] == 404
    assert h.cancel_approval(aid, ("hook", "desk"))[0] == 404
    assert h.approvals[aid].decision == "pending"
    assert h.get_approval(aid, 0, ("hook", "laptop"))[1]["decision"] == "pending"
    assert h.get_approval(aid)[0] == 200             # the device (ANY)
    assert h.cancel_approval(aid, ("hook", "laptop"))[1]["decision"] == "cancelled"


def test_sessions_filtered_by_host():
    h = hubmod.Hub()
    h.post_event(ev("a", host="laptop"))
    h.post_event(ev("b", host="desk"))
    h.post_event(ev("c"))   # host "laptop" from ev()
    assert sorted(s["session_id"] for s in h.sessions()[1]["sessions"]) == ["a", "b", "c"]
    assert sorted(s["session_id"] for s in h.sessions("laptop")[1]["sessions"]) == ["a", "c"]
    assert [s["session_id"] for s in h.sessions("desk")[1]["sessions"]] == ["b"]
    assert h.sessions("nobody")[1]["sessions"] == []


def test_usage_file_is_private(tmp_path):
    """N-18: usage.json is 0600, even replacing an old 0664 one."""
    path = tmp_path / "usage.json"
    path.write_text("{}")
    os.chmod(path, 0o664)
    h = hubmod.Hub(usage_path=str(path))
    assert h.put_usage({"rate_limits": {"five_hour": {"used_percentage": 1}}}, "srv")[0] == 200
    assert oct(os.stat(path).st_mode & 0o777) == "0o600"
    assert json.loads(path.read_text())["host"] == "srv"


def test_hook_tokens_see_only_their_own_approvals_and_sessions(server):
    """N-12 over HTTP: another machine's token gets 404 and an empty list."""
    server.relay.hub.devices = 1
    aid = call(server, "POST", "/api/v1/approvals", server.hook, appr())[1]["id"]
    assert server.relay.hub.approvals[aid].owner == ("hook", "laptop")
    assert call(server, "GET", "/api/v1/approvals/%s" % aid, server.desk)[0] == 404
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.desk)[0] == 404
    assert call(server, "DELETE", "/api/v1/approvals/%s" % aid, server.desk)[0] == 404
    assert call(server, "GET", "/api/v1/approvals/%s" % aid, server.hook)[1]["decision"] == "pending"
    assert call(server, "GET", "/api/v1/approvals/%s" % aid, server.device)[1]["decision"] == "pending"
    assert call(server, "DELETE", "/api/v1/approvals/%s" % aid, server.device)[1]["decision"] == "cancelled"
    call(server, "POST", "/api/v1/events", server.hook, ev("mine"))
    call(server, "POST", "/api/v1/events", server.desk, ev("theirs", host="laptop"))   # stamped "desk"
    ids = lambda tok: sorted(x["session_id"] for x in call(server, "GET", "/api/v1/sessions", tok)[1]["sessions"])
    assert ids(server.hook) == ["mine"]
    assert ids(server.desk) == ["theirs"]
    assert ids(server.device) == ["mine", "theirs"]


def _rewrite_config(r, **changes):
    """Save config.json with `changes` and make the relay reload it now."""
    cfg = relay.load_config()
    cfg.update(changes)
    relay.save_config(cfg)
    later = time.time() + 5
    os.utime(os.path.join(relay.config_dir(), "config.json"), (later, later))
    r.cfg_checked = 0


def test_rotating_the_device_token_ends_its_stream(server, monkeypatch):
    """N-6: a device stream opened with the old token closes on reload."""
    monkeypatch.setattr(relay, "TOKEN_RECHECK_S", 0)
    conn = http.client.HTTPConnection("127.0.0.1", server.port, timeout=10)
    conn.request("GET", "/api/v1/stream", headers={"Authorization": "Bearer " + server.device})
    resp = conn.getresponse()
    assert json.loads(resp.fp.readline()) == {"type": "reset"}
    wait_devices(server.relay.hub, 1)
    _rewrite_config(server.relay, token="N" * 32, hooks={"laptop": "H" * 32})
    end = time.time() + 5
    while resp.fp.readline() and time.time() < end:   # pings until the relay closes it
        pass
    assert time.time() < end
    wait_devices(server.relay.hub, 0)
    conn.close()


def test_device_stream_survives_an_unrelated_reload(server, monkeypatch):
    monkeypatch.setattr(relay, "TOKEN_RECHECK_S", 0)
    conn = http.client.HTTPConnection("127.0.0.1", server.port, timeout=10)
    conn.request("GET", "/api/v1/stream", headers={"Authorization": "Bearer " + server.device})
    resp = conn.getresponse()
    assert json.loads(resp.fp.readline()) == {"type": "reset"}
    wait_devices(server.relay.hub, 1)
    _rewrite_config(server.relay, hooks={"laptop": "H" * 32})   # token unchanged
    time.sleep(2.5)
    assert server.relay.hub.devices == 1
    call(server, "POST", "/api/v1/events", server.hook, ev("still"))
    assert json.loads(resp.fp.readline())["event"]["session_id"] == "still"
    conn.close()


def test_long_polls_are_capped_per_token(server):
    """N-11: a hook token gets at most MAX_HOLDS_PER_TOKEN long-polls at once."""
    server.relay.hub.devices = 1
    aid = call(server, "POST", "/api/v1/approvals", server.hook, appr())[1]["id"]
    key = ("hook", "laptop")
    for _ in range(relay.MAX_HOLDS_PER_TOKEN):
        assert server.relay.hold(key)
    assert not server.relay.hold(key)
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.hook)[0] == 429
    assert call(server, "GET", "/api/v1/approvals/%s" % aid, server.hook)[0] == 200    # no wait: not held
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.device)[0] == 200  # device: uncapped
    server.relay.unhold(key)
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.hook)[0] == 200
    # The poll gives its place back after its reply is written: wait for it.
    deadline = time.monotonic() + 2
    while server.relay.holds != {key: relay.MAX_HOLDS_PER_TOKEN - 1} and time.monotonic() < deadline:
        time.sleep(0.01)
    assert server.relay.holds == {key: relay.MAX_HOLDS_PER_TOKEN - 1}
    for _ in range(relay.MAX_HOLDS_PER_TOKEN - 1):
        server.relay.unhold(key)
    assert server.relay.holds == {}


def test_concurrent_long_polls_hit_the_cap(server, monkeypatch):
    monkeypatch.setattr(relay, "MAX_HOLDS_PER_TOKEN", 2)
    server.relay.hub.devices = 1
    aid = call(server, "POST", "/api/v1/approvals", server.hook, appr())[1]["id"]
    codes = []
    threads = [threading.Thread(target=lambda: codes.append(
        call(server, "GET", "/api/v1/approvals/%s?wait=3" % aid, server.hook)[0])) for _ in range(2)]
    for t in threads:
        t.start()
    end = time.time() + 3
    while server.relay.holds.get(("hook", "laptop"), 0) < 2 and time.time() < end:
        time.sleep(0.01)
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.hook)[0] == 429
    assert call(server, "GET", "/api/v1/approvals/%s?wait=1" % aid, server.desk)[0] == 404   # its own budget
    for t in threads:
        t.join(6)
    assert codes == [200, 200] and server.relay.holds == {}
