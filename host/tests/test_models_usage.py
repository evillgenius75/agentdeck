"""v1.4: model choice (relay, tasks, runners) and plan usage limits (hub,
status line helper, installer)."""
import http.client
import io
import json
import os
import sys
import threading
import time
import types

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import agentdeck_hub as hubmod  # noqa: E402
import agentdeck_relay as relay  # noqa: E402
import agentdeck_statusline as sl  # noqa: E402
import agentdeck_tasks as tasks  # noqa: E402
import install  # noqa: E402

FAKE = os.path.join(HERE, "fake_claude_task.py")
LIMITS = {"five_hour": {"used_percentage": 70, "resets_at": 1795847400},
          "seven_day": {"used_percentage": 37.4, "resets_at": 1796101200}}


@pytest.fixture
def server(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path / "relay"))
    monkeypatch.setenv("FAKE_TASK_LOG", str(tmp_path / "calls.jsonl"))
    monkeypatch.delenv("FAKE_TASK_MODE", raising=False)
    (tmp_path / "web").mkdir()
    cfg = relay.load_config(create=True)
    cfg.update({"claude": FAKE, "projects": {"web": str(tmp_path / "web")}, "hooks": {"h": "H" * 32}})
    r = relay.Relay(cfg)
    srv = relay.ThreadingHTTPServer(("127.0.0.1", 0), relay.make_handler(r))
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    r.set_hub_url("http://127.0.0.1:%d" % srv.server_address[1])
    s = types.SimpleNamespace(port=srv.server_address[1], device=cfg["token"], relay=r, dir=tmp_path)
    yield s
    srv.shutdown()
    srv.server_close()


def call(s, method, path, token=None, body=None):
    conn = http.client.HTTPConnection("127.0.0.1", s.port, timeout=10)
    h = {"Content-Type": "application/json"}
    if token:
        h["Authorization"] = "Bearer " + token
    conn.request(method, path, body=json.dumps(body).encode() if body is not None else None, headers=h)
    resp = conn.getresponse()
    raw = resp.read()
    conn.close()
    return resp.status, (json.loads(raw) if raw else None)


def calls(s):
    p = s.dir / "calls.jsonl"
    return [json.loads(l) for l in p.read_text().splitlines()] if p.exists() else []


# ---- models ------------------------------------------------------------------------

def test_models_listed_and_settable(server, capsys):
    assert call(server, "GET", "/v1/models", server.device) == (200, {"models": ["sonnet", "haiku", "opus", "fable"]})
    assert call(server, "GET", "/v1/models", "H" * 32)[0] == 401
    assert relay.main(["set-models", "haiku,sonnet"]) == 0
    assert relay.load_config()["models"] == ["haiku", "sonnet"]
    assert relay.main(["set-models", "bad model"]) == 2


def test_chat_command_adds_model_only_when_asked():
    r = relay.Relay(dict(token="t" * 32, claude="claude"))
    plain = r.command("hi", "c" * 8, True)
    assert "--model" not in plain
    withm = r.command("hi", "c" * 8, True, "haiku")
    assert withm[withm.index("--model") + 1] == "haiku" and withm[-2:] == ["--", "hi"]
    assert r.check_model("haiku") == (True, "haiku") and r.check_model("") == (True, None)
    assert r.check_model("gpt-9")[0] is False and r.check_model("--dangerously")[0] is False


def test_chat_refuses_unlisted_model(server):
    assert call(server, "POST", "/v1/chat", server.device, {"message": "hi", "model": "gpt-9"})[0] == 400


def test_task_runs_with_chosen_model(server):
    code, body = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x", "model": "haiku"})
    assert code == 201 and body["model"] == "haiku"
    end = time.time() + 10
    while not calls(server) and time.time() < end:
        time.sleep(0.05)
    argv = calls(server)[0]["argv"]
    assert argv[argv.index("--model") + 1] == "haiku"
    assert calls(server)[0]["project"] == "web / haiku"        # card title shows the model


def test_task_without_model_uses_default(server):
    call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x"})
    end = time.time() + 10
    while not calls(server) and time.time() < end:
        time.sleep(0.05)
    assert "--model" not in calls(server)[0]["argv"]


@pytest.mark.parametrize("model", ["gpt-9", "Haiku", "-x", "a b", 5])
def test_task_refuses_bad_model(server, model):
    assert call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x", "model": model})[0] == 400


def test_tasks_command_validates_model_itself():
    t = tasks.Tasks({}, lambda: "claude", dict, os.devnull)
    assert t.start({"project": "x", "prompt": "y", "model": "--evil"})[0] == 400
    args = t.command("00000000-0000-0000-0000-000000000000", "p", "haiku")
    assert args[args.index("--model") + 1] == "haiku"


# ---- usage -------------------------------------------------------------------------

def test_hub_usage_cleaned_and_streamed():
    h = hubmod.Hub()
    assert h.put_usage({"rate_limits": {}})[0] == 400
    assert h.put_usage({"rate_limits": {"five_hour": {"used_percentage": "70"}}})[0] == 400
    assert h.put_usage({"host": "laptop", "rate_limits": dict(LIMITS, bad={"x": 1}, **{"BAD KEY": {"used_percentage": 5}})})[0] == 200
    msg = h.usage_message(h.clock())
    assert msg["host"] == "laptop"
    assert msg["windows"] == [{"name": "five_hour", "pct": 70, "resets_at": 1795847400},
                              {"name": "seven_day", "pct": 37, "resets_at": 1796101200}]
    lines = []
    stopped = []
    t = threading.Thread(target=h.stream, args=(lines.append, lambda: bool(stopped)), daemon=True)
    t.start()
    end = time.time() + 3
    while not any(l.get("type") == "usage" for l in lines) and time.time() < end:
        time.sleep(0.02)
    assert any(l.get("type") == "usage" and l["windows"][0]["pct"] == 70 for l in lines)
    h.put_usage({"rate_limits": {"five_hour": {"used_percentage": 91, "resets_at": 1}}})
    end = time.time() + 3
    while not any(l.get("type") == "usage" and l["windows"][0]["pct"] == 91 for l in lines) and time.time() < end:
        time.sleep(0.02)
    stopped.append(1)
    assert any(l.get("type") == "usage" and l["windows"][0]["pct"] == 91 for l in lines)


def test_usage_route_roles(server):
    assert call(server, "POST", "/api/v1/usage", "H" * 32, {"host": "x", "rate_limits": LIMITS})[0] == 200
    assert call(server, "POST", "/api/v1/usage", None, {"rate_limits": LIMITS})[0] == 401
    assert server.relay.hub.usage[1] == "h"      # v1.4.4: a named hook token is that machine


def test_statusline_prints_and_sends_once_a_minute(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_CONFIG", str(tmp_path / "config.json"))
    (tmp_path / "config.json").write_text(json.dumps({"targets": [{"url": "http://hub", "token": "T", "kind": "hub"}]}))
    sent = []
    import agentdeck_hook as hook
    monkeypatch.setattr(hook, "send_detached", lambda fn: False)
    monkeypatch.setattr(hook, "request", lambda t, m, p, b=None, **k: sent.append((p, b)) or (200, {}))
    data = {"model": {"display_name": "Haiku 5.5"}, "rate_limits": LIMITS}
    out = io.StringIO()
    sl.main(io.StringIO(json.dumps(data)), out)
    assert out.getvalue().strip() == "Haiku 5.5 | 5h 70% | wk 37%"
    assert sent[0][0] == "/api/v1/usage" and sent[0][1]["rate_limits"] == LIMITS
    sl.main(io.StringIO(json.dumps(data)), io.StringIO())
    assert len(sent) == 1                                      # throttled
    os.utime(sl.stamp_path(), (time.time() - 61, time.time() - 61))
    sl.main(io.StringIO(json.dumps(data)), io.StringIO())
    assert len(sent) == 2


def test_statusline_without_limits_just_prints(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_CONFIG", str(tmp_path / "config.json"))
    out = io.StringIO()
    sl.main(io.StringIO('{"model": {"id": "claude-x"}}'), out)
    assert out.getvalue().strip() == "claude-x"
    sl.main(io.StringIO("not json"), out)                       # never crashes


def test_installer_statusline_only_when_none():
    cmd = '"py" "/h/.agentdeck/agentdeck_statusline.py"'
    assert install.merge_statusline({}, cmd)["statusLine"] == {"type": "command", "command": cmd}
    mine = {"statusLine": {"type": "command", "command": "~/my-line.sh"}}
    assert install.merge_statusline(mine, cmd) == mine          # yours is left alone
    ours = install.merge_statusline({}, cmd)
    assert install.remove_statusline(ours) == {}
    assert install.remove_statusline(mine) == mine


# ---- v1.4.2: usage from claude -p, full task replies -------------------------------

RATE_EVENT = {"type": "rate_limit_event", "rate_limit_info": {"status": "allowed", "unifiedWindows": {
    "five_hour": {"utilization": 0.01, "resetsAt": 1795984800, "status": "allowed"},
    "seven_day": {"utilization": 0.42, "resetsAt": 1796101200}}}}


def test_usage_from_rate_event():
    assert tasks.usage_from_rate_event(RATE_EVENT) == {
        "five_hour": {"used_percentage": 1.0, "resets_at": 1795984800},
        "seven_day": {"used_percentage": 42.0, "resets_at": 1796101200}}
    for bad in (None, {}, {"type": "result"}, {"type": "rate_limit_event"},
                {"type": "rate_limit_event", "rate_limit_info": {"unifiedWindows": {"x": {"utilization": True}}}}):
        assert tasks.usage_from_rate_event(bad) is None


def test_parse_output_stream_and_single_json():
    out = "\n".join([json.dumps({"type": "system"}), json.dumps(RATE_EVENT), "garbage",
                     json.dumps({"type": "result", "subtype": "success", "result": "hi"})]).encode()
    res, limits = tasks.parse_output(out)
    assert res["result"] == "hi" and limits["seven_day"]["used_percentage"] == 42.0
    assert tasks.parse_output(b'{"type":"result","result":"x"}')[0]["result"] == "x"
    assert tasks.parse_output(b"") == ({}, None)


def test_hub_merge_keeps_other_windows():
    h = hubmod.Hub()
    h.put_usage({"rate_limits": dict(LIMITS, seven_day_opus={"used_percentage": 5})}, "lap")
    h.put_usage({"rate_limits": {"five_hour": {"used_percentage": 80}}}, "srv", merge=True)
    w = {x["name"]: x["pct"] for x in h.usage_message(h.clock())["windows"]}
    assert w == {"five_hour": 80, "seven_day": 37, "seven_day_opus": 5}
    assert h.usage_message(h.clock())["host"] == "srv"
    h.put_usage({"rate_limits": {"five_hour": {"used_percentage": 1}}}, "lap")   # status line: replaces
    assert [x["name"] for x in h.usage_message(h.clock())["windows"]] == ["five_hour"]


def wait_done(server, tid, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        t = server.relay.tasks.tasks.get(tid)
        if t and t.state != "running":
            return t
        time.sleep(0.05)
    raise AssertionError("task never finished")


def test_task_refreshes_usage_and_keeps_reply(server):
    code, body = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "go"})
    assert code == 201
    t = wait_done(server, body["id"])
    assert "stream-json" in calls(server)[0]["argv"]
    assert t.state == "done" and t.reply == "Added a test for X.\nAll   tests pass."
    w = {x["name"]: x["pct"] for x in server.relay.hub.usage_message(time.monotonic())["windows"]}
    assert w == {"five_hour": 25, "seven_day": 42}
    code, page = call(server, "GET", "/v1/tasks/%s/reply" % body["id"], server.device)
    assert code == 200 and page["text"] == t.reply and page["prompt"] == "go" and page["project"] == "web"
    assert page["offset"] == 0 and page["next"] == page["total"]


def test_long_reply_pages_on_utf8_boundaries(server, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "long")
    code, body = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "long"})
    t = wait_done(server, body["id"])
    assert len(t.summary) == 200 and len(t.reply.encode()) > 3 * tasks.REPLY_PAGE_BYTES
    got, offset, pages = "", 0, 0
    while True:
        code, page = call(server, "GET", "/v1/tasks/%s/reply?offset=%d" % (body["id"], offset), server.device)
        assert code == 200 and len(page["text"].encode()) <= tasks.REPLY_PAGE_BYTES
        got += page["text"]
        pages += 1
        if page["next"] >= page["total"]:
            break
        offset = page["next"]
    assert got == t.reply and pages >= 4


def test_reply_route_errors_and_roles(server):
    tid = "00000000-0000-4000-8000-000000000000"
    assert call(server, "GET", "/v1/tasks/%s/reply" % tid, server.device)[0] == 404
    assert call(server, "GET", "/v1/tasks/%s/reply" % tid, "H" * 32)[0] == 401
    code, body = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "go"})
    wait_done(server, body["id"])
    assert call(server, "GET", "/v1/tasks/%s/reply?offset=99999" % body["id"], server.device)[0] == 400


def test_clip_utf8():
    assert tasks.clip_utf8("abé", 3) == "ab"
    assert tasks.clip_utf8("abc", 10) == "abc"
    assert tasks.clip_utf8(None, 4) == ""


# ---- 1.4.3 audit P-3: relay socket timeout and connection cap -----------------------

def test_relay_drops_stalled_clients_and_caps_connections(tmp_path, monkeypatch):
    import socket
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path / "relay"))
    cfg = relay.load_config(create=True)
    r = relay.Relay(cfg)
    handler = relay.make_handler(r)
    monkeypatch.setattr(handler, "timeout", 1)
    srv = relay.BoundedServer(("127.0.0.1", 0), handler, max_handlers=2)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    port = srv.server_address[1]
    try:
        # A body promised but never sent: the server gives up after the timeout.
        a = socket.create_connection(("127.0.0.1", port))
        a.sendall(b"POST /v1/chat HTTP/1.0\r\nContent-Length: 100\r\nAuthorization: Bearer " +
                  cfg["token"].encode() + b"\r\n\r\n")
        b = socket.create_connection(("127.0.0.1", port))
        b.sendall(b"GET /v1/health HTTP/1.0\r\n")   # headers never finished
        time.sleep(0.3)
        # Both slots busy: a third connection gets 503 at once.
        c = socket.create_connection(("127.0.0.1", port), timeout=3)
        c.sendall(b"GET /v1/health HTTP/1.0\r\n\r\n")
        assert c.recv(100).startswith(b"HTTP/1.0 503")
        c.close()
        # After the timeout the stalled ones are dropped and the slots free up.
        a.settimeout(5)
        b.settimeout(5)
        a.recv(1000)
        b.recv(1000)
        time.sleep(0.3)
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        conn.request("GET", "/v1/health")
        assert conn.getresponse().status == 200
        a.close()
        b.close()
    finally:
        srv.shutdown()
        srv.server_close()
