"""Tests for host/agentdeck_tasks.py and the /v1/projects, /v1/tasks routes (v1.1 M9)."""
import http.client
import json
import os
import sys
import threading
import time

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import agentdeck_relay as relay  # noqa: E402
import agentdeck_tasks as tasks  # noqa: E402

FAKE = os.path.join(HERE, "fake_claude_task.py")


@pytest.fixture
def server(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path / "relay"))
    monkeypatch.setenv("FAKE_TASK_LOG", str(tmp_path / "calls.jsonl"))
    monkeypatch.setenv("AGENTDECK_DISABLE", "1")   # must not leak into tasks
    monkeypatch.delenv("FAKE_TASK_MODE", raising=False)
    (tmp_path / "web").mkdir()
    cfg = relay.load_config(create=True)
    cfg.update({"claude": FAKE, "projects": {"web": str(tmp_path / "web"), "gone": str(tmp_path / "nope")}})
    cfg["hooks"] = {"laptop": "H" * 32}
    r = relay.Relay(cfg)
    srv = relay.ThreadingHTTPServer(("127.0.0.1", 0), relay.make_handler(r))
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    r.set_hub_url("http://127.0.0.1:%d" % srv.server_address[1])
    s = type("S", (), {})()
    s.port, s.device, s.relay, s.dir = srv.server_address[1], cfg["token"], r, tmp_path
    yield s
    for t in list(r.tasks.tasks.values()):
        if t.state == "running":
            r.tasks._kill(t.proc)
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


def wait_state(s, tid, want, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        t = s.relay.tasks.tasks.get(tid)
        if t and t.state == want:
            return t
        time.sleep(0.05)
    raise AssertionError("task %s never reached %s (now %s)" % (tid, want, t and t.state))


def calls(s):
    p = s.dir / "calls.jsonl"
    return [json.loads(l) for l in p.read_text().splitlines()] if p.exists() else []


def test_projects_listed_for_device_only(server):
    assert call(server, "GET", "/v1/projects", server.device) == (200, {"projects": ["gone", "web"]})
    assert call(server, "GET", "/v1/projects", "H" * 32)[0] == 401
    assert call(server, "GET", "/v1/projects")[0] == 401


def test_task_runs_in_project_with_hub_hook(server):
    code, body = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "add a test for X"})
    assert code == 201
    t = wait_state(server, body["id"], "done")
    assert t.summary == "Added a test for X. All tests pass."
    c = calls(server)[0]
    assert c["cwd"] == str(server.dir / "web")
    assert c["disable"] is None                              # the hook must run for tasks
    assert c["project"] == "web"                             # card named after the project
    argv = c["argv"]
    assert argv[argv.index("--permission-mode") + 1] == "manual"
    assert argv[argv.index("--setting-sources") + 1] == ""   # S-2: no repo allow rules or hooks
    assert "--strict-mcp-config" in argv
    assert argv[argv.index("--session-id") + 1] == body["id"]
    assert argv[-2:] == ["--", "add a test for X"]
    assert not any("dangerously" in a or "bypassPermissions" in a for a in argv)
    hooks = json.loads(argv[argv.index("--settings") + 1])["hooks"]
    assert "SessionEnd" not in hooks and "Stop" not in hooks   # the relay closes the card
    assert "PermissionRequest" in hooks and "agentdeck_hook.py" in hooks["PermissionRequest"][0]["hooks"][0]["command"]
    hook_cfg = json.load(open(c["agentdeck_config"]))
    target = hook_cfg["targets"][0]
    assert target["kind"] == "hub" and target["url"] == "http://127.0.0.1:%d" % server.port
    assert oct(os.stat(c["agentdeck_config"]).st_mode & 0o777) == "0o600"
    # The internal token works as a hook token on the hub, and only as that.
    assert call(server, "POST", "/api/v1/events", target["token"],
                {"session_id": body["id"], "event": "SessionStart"})[0] == 200
    assert call(server, "GET", "/api/v1/stream", target["token"])[0] == 401
    listed = call(server, "GET", "/v1/tasks", server.device)[1]["tasks"]
    assert listed[0]["id"] == body["id"] and listed[0]["state"] == "done"


@pytest.mark.parametrize("body,code", [
    ({"project": "web", "prompt": ""}, 400),
    ({"project": "web"}, 400),
    ({"project": "web", "prompt": "x" * 2001}, 413),
    ({"project": "nope", "prompt": "hi"}, 404),
    ({"project": "gone", "prompt": "hi"}, 404),        # allowlisted but the folder is missing
    ({"project": "../web", "prompt": "hi"}, 404),
    ({"project": "/tmp", "prompt": "hi"}, 404),
    (["web", "hi"], 400),
])
def test_bad_task_requests(server, body, code):
    assert call(server, "POST", "/v1/tasks", server.device, body)[0] == code
    assert calls(server) == []


def test_hook_token_cannot_start_tasks(server):
    assert call(server, "POST", "/v1/tasks", "H" * 32, {"project": "web", "prompt": "hi"})[0] == 401


def test_at_most_two_running_and_stop(server, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "sleep")
    ids = [call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "p%d" % i})[1]["id"]
           for i in range(2)]
    assert call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "third"})[0] == 409
    code, body = call(server, "DELETE", "/v1/tasks/%s" % ids[0], server.device)
    assert code == 200
    wait_state(server, ids[0], "stopped")
    assert call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "now ok"})[0] == 201
    assert call(server, "DELETE", "/v1/tasks/not-a-uuid", server.device)[0] == 404
    assert call(server, "DELETE", "/v1/tasks/%s" % ids[1], "H" * 32)[0] == 401


def test_failed_task_reports_error(server, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "fail")
    tid = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x"})[1]["id"]
    t = wait_state(server, tid, "failed")
    assert t.summary == "something broke"


def test_command_never_skips_permissions():
    t = tasks.Tasks({}, lambda: "claude", dict, "/tmp/x.json")
    args = t.command("00000000-0000-0000-0000-000000000000", "--dangerously-skip-permissions")
    assert args[-2:] == ["--", "--dangerously-skip-permissions"]   # only ever the prompt, after --


def test_project_cli(tmp_path, monkeypatch, capsys):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path / "relay"))
    relay.load_config(create=True)
    (tmp_path / "site").mkdir()
    assert relay.main(["add-project", "site", str(tmp_path / "site")]) == 0
    assert relay.main(["add-project", "x/y", str(tmp_path)]) == 2
    assert relay.main(["add-project", "missing", str(tmp_path / "missing")]) == 1
    capsys.readouterr()
    assert relay.main(["list-projects"]) == 0
    assert capsys.readouterr().out.strip() == "site\t%s" % (tmp_path / "site")
    assert relay.main(["remove-project", "site"]) == 0
    assert relay.load_config()["projects"] == {}


def last_hub_event(s, tid):
    evs = [b for _, _, b in s.relay.hub.events if b["session_id"] == tid]
    return evs[-1] if evs else None


def wait_hub_stop(s, tid, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        e = last_hub_event(s, tid)
        if e and e["event"] == "Stop":
            return e
        time.sleep(0.05)
    raise AssertionError("no Stop for %s" % tid)


def test_relay_closes_card_done_with_summary(server):
    tid = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x"})[1]["id"]
    e = wait_hub_stop(server, tid)
    assert e["message"] == "Added a test for X. All tests pass." and e["project"] == "web" and "error" not in e


def test_relay_closes_card_stopped(server, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "sleep")
    tid = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x"})[1]["id"]
    time.sleep(0.3)
    assert last_hub_event(server, tid) is None or last_hub_event(server, tid)["event"] != "Stop"  # still running
    call(server, "DELETE", "/v1/tasks/%s" % tid, server.device)
    assert wait_hub_stop(server, tid)["message"] == "Stopped from the device."


def test_relay_closes_card_failed_as_error(server, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "fail")
    tid = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x"})[1]["id"]
    assert wait_hub_stop(server, tid)["error"] == "Task failed: something broke"


def test_late_hook_event_after_finish_is_dropped(server):
    tid = call(server, "POST", "/v1/tasks", server.device, {"project": "web", "prompt": "x"})[1]["id"]
    wait_hub_stop(server, tid)
    late = {"session_id": tid, "event": "PostToolUse", "tool": "Bash", "ts": int(time.time() * 1000) - 5000}
    assert server.relay.hub.post_event(late)[1].get("stale") is True
