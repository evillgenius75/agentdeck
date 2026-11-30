"""Tests for v1.3 runners: host/agentdeck_runners.py (hub side), the relay
routes, and host/agentdeck_runner.py (the client on another computer)."""
import http.client
import json
import os
import sys
import threading
import time
import types

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import agentdeck_relay as relay  # noqa: E402
import agentdeck_runner as runner_mod  # noqa: E402
import agentdeck_runners as runners  # noqa: E402

FAKE = os.path.join(HERE, "fake_claude_task.py")
RTOK = "R" * 32
OTHER = "O" * 32
HOOK = "H" * 32


@pytest.fixture
def env(tmp_path, monkeypatch):
    monkeypatch.setenv("AGENTDECK_RELAY_DIR", str(tmp_path / "relay"))
    monkeypatch.setenv("AGENTDECK_RUNNER_DIR", str(tmp_path / "runner"))
    monkeypatch.setenv("FAKE_TASK_LOG", str(tmp_path / "calls.jsonl"))
    monkeypatch.delenv("FAKE_TASK_MODE", raising=False)
    (tmp_path / "srv").mkdir()
    (tmp_path / "lap").mkdir()
    cfg = relay.load_config(create=True)
    cfg.update({"claude": FAKE, "projects": {"srvproj": str(tmp_path / "srv")},
                "hooks": {"h": HOOK}, "runners": {"laptop": RTOK, "other": OTHER}})
    r = relay.Relay(cfg)
    srv = relay.ThreadingHTTPServer(("127.0.0.1", 0), relay.make_handler(r))
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    url = "http://127.0.0.1:%d" % srv.server_address[1]
    r.set_hub_url(url)
    s = types.SimpleNamespace(port=srv.server_address[1], url=url, device=cfg["token"], relay=r,
                              dir=tmp_path, runner=None, stop=False)
    yield s
    s.stop = True
    if s.runner:
        for t in list(s.runner.tasks.tasks.values()):
            if t.state == "running":
                s.runner.tasks._kill(t.proc)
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
    try:
        return resp.status, (json.loads(raw) if raw else None)
    except ValueError:
        return resp.status, None


def start_runner(s, name="laptop", token=RTOK):
    cfg = {"hub": s.url, "token": token, "name": name, "projects": {"lapproj": str(s.dir / "lap")}}
    s.runner = runner_mod.Runner(cfg, claude=FAKE, stop=lambda: s.stop)
    threading.Thread(target=s.runner.serve, daemon=True).start()
    end = time.time() + 5
    while time.time() < end:
        names = [x["name"] for x in call(s, "GET", "/v1/runners", s.device)[1]["runners"]]
        if name in names:
            return s.runner
        time.sleep(0.05)
    raise AssertionError("runner never came online")


def wait_task(s, tid, want, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        for t in call(s, "GET", "/v1/tasks", s.device)[1]["tasks"]:
            if t["id"] == tid and t["state"] == want:
                return t
        time.sleep(0.05)
    raise AssertionError("task %s never reached %s" % (tid, want))


def stop_event(s, tid, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        evs = [b for _, _, b in s.relay.hub.events if b["session_id"] == tid and b["event"] == "Stop"]
        if evs:
            return evs[-1]
        time.sleep(0.05)
    raise AssertionError("no Stop event for %s" % tid)


def calls(s):
    p = s.dir / "calls.jsonl"
    return [json.loads(l) for l in p.read_text().splitlines()] if p.exists() else []


# ---- relay + real runner client ---------------------------------------------------

def test_runner_listed_with_projects(env):
    start_runner(env)
    rs = call(env, "GET", "/v1/runners", env.device)[1]["runners"]
    local = rs[0]
    assert local["projects"] == ["srvproj"] and local["online"]
    assert {"name": "laptop", "projects": ["lapproj"], "online": True} in rs


def test_task_runs_on_the_chosen_runner(env):
    start_runner(env)
    code, body = call(env, "POST", "/v1/tasks", env.device,
                      {"runner": "laptop", "project": "lapproj", "prompt": "add a test"})
    assert code == 201 and body["runner"] == "laptop"
    t = wait_task(env, body["id"], "done")
    assert t["runner"] == "laptop" and t["summary"] == "Added a test for X. All tests pass."
    c = calls(env)[0]
    assert c["cwd"] == str(env.dir / "lap")                     # ran in the laptop's folder
    assert c["host"] == "laptop"                                 # its cards carry the runner's name
    hook_cfg = json.load(open(c["agentdeck_config"]))
    assert hook_cfg["targets"][0]["token"] == RTOK               # its hook reports with the runner token
    e = stop_event(env, body["id"])
    assert e["host"] == "laptop" and e["message"].startswith("Added a test")


def test_old_firmware_without_runner_runs_here(env):
    start_runner(env)
    code, body = call(env, "POST", "/v1/tasks", env.device, {"project": "srvproj", "prompt": "x"})
    assert code == 201
    wait_task(env, body["id"], "done")
    assert calls(env)[0]["cwd"] == str(env.dir / "srv")
    assert call(env, "GET", "/v1/projects", env.device)[1] == {"projects": ["srvproj"]}


def test_stop_reaches_the_runner(env, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "sleep")
    start_runner(env)
    tid = call(env, "POST", "/v1/tasks", env.device, {"runner": "laptop", "project": "lapproj", "prompt": "x"})[1]["id"]
    wait_task(env, tid, "running")
    assert call(env, "DELETE", "/v1/tasks/%s" % tid, env.device)[0] == 200
    wait_task(env, tid, "stopped")
    assert stop_event(env, tid)["message"] == "Stopped from the device."


@pytest.mark.parametrize("body,code", [
    ({"runner": "laptop", "project": "nope", "prompt": "x"}, 404),       # not on the laptop's list
    ({"runner": "nobody", "project": "lapproj", "prompt": "x"}, 404),    # not online
    ({"runner": "laptop", "project": "lapproj", "prompt": ""}, 400),
    ({"runner": "laptop", "project": "lapproj", "prompt": "x" * 3000}, 413),
])
def test_bad_runner_requests(env, body, code):
    start_runner(env)
    assert call(env, "POST", "/v1/tasks", env.device, body)[0] == code


def test_token_roles(env):
    # Runner tokens work as hook tokens (their tasks' hook) but can't read the
    # device stream, answer approvals or start tasks.
    assert call(env, "POST", "/api/v1/events", RTOK, {"session_id": "s", "event": "SessionStart"})[0] == 200
    assert call(env, "GET", "/api/v1/stream", RTOK)[0] == 401
    env.relay.hub.devices = 1
    aid = call(env, "POST", "/api/v1/approvals", RTOK, {"session_id": "s", "tool": "Bash"})[1]["id"]
    assert call(env, "POST", "/api/v1/approvals/%s/decision" % aid, RTOK, {"decision": "allow"})[0] == 401
    assert call(env, "POST", "/v1/tasks", RTOK, {"project": "srvproj", "prompt": "x"})[0] == 401
    assert call(env, "GET", "/v1/runners", RTOK)[0] == 401
    # Hook and device tokens aren't runners. (Fresh limiter: 5 failures above.)
    env.relay.limiter = relay.RateLimiter()
    assert call(env, "POST", "/api/v1/runner/hello", HOOK, {"projects": []})[0] == 401
    assert call(env, "GET", "/api/v1/runner/stream", env.device)[0] == 401


def test_runner_reports_only_its_own_tasks(env, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "sleep")
    start_runner(env)
    tid = call(env, "POST", "/v1/tasks", env.device, {"runner": "laptop", "project": "lapproj", "prompt": "x"})[1]["id"]
    wait_task(env, tid, "running")
    assert call(env, "POST", "/api/v1/runner/tasks/%s" % tid, OTHER, {"state": "done"})[0] == 404
    assert call(env, "POST", "/api/v1/runner/tasks/%s" % tid, RTOK, {"state": "bogus"})[0] == 400


def test_runner_cli_projects_and_add_runner(env, capsys):
    (env.dir / "site").mkdir()
    assert runner_mod.main(["add-project", "site", str(env.dir / "site")]) == 0
    assert runner_mod.main(["add-project", "../x", str(env.dir)]) == 2
    capsys.readouterr()
    assert runner_mod.main(["list-projects"]) == 0
    assert capsys.readouterr().out.strip() == "site\t%s" % (env.dir / "site")
    assert oct(os.stat(runner_mod.config_path()).st_mode & 0o777) == "0o600"
    assert relay.main(["add-runner", "ejv-predator"]) == 0
    tok = capsys.readouterr().out.strip()
    assert len(tok) == 32 and relay.load_config()["runners"]["ejv-predator"] == tok
    assert relay.main(["revoke-runner", "ejv-predator"]) == 0


# ---- registry timers (no network) --------------------------------------------------

class Clock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


class FakeLocal:
    def projects(self):
        return {}

    def list(self):
        return 200, {"tasks": []}


def registry():
    events = []
    c = Clock()
    reg = runners.Runners("server", FakeLocal(), events.append, clock=c)
    reg.hello("laptop", {"projects": ["web"], "running": []})
    reg.remote["laptop"]["online"] = True
    return reg, c, events


def test_unacknowledged_start_fails():
    reg, c, events = registry()
    tid = reg.start({"runner": "laptop", "project": "web", "prompt": "x"})[1]["id"]
    c.t += runners.ACK_TIMEOUT_S
    reg.tick()
    assert reg.tasks[tid]["state"] == "failed"
    assert events[-1]["error"] == "Task failed: laptop didn't start the task."


def test_runner_offline_mid_task_then_card_errors():
    reg, c, events = registry()
    tid = reg.start({"runner": "laptop", "project": "web", "prompt": "x"})[1]["id"]
    reg.report("laptop", tid, {"state": "running"})
    reg.remote["laptop"]["online"] = False
    reg.tasks[tid]["lost_at"] = c.t
    c.t += runners.OFFLINE_GRACE_S - 1
    reg.tick()
    assert reg.tasks[tid]["state"] == "running"            # may still come back
    c.t += 1
    reg.tick()
    assert reg.tasks[tid]["state"] == "failed" and events[-1]["error"] == "Task failed: laptop went offline."
    assert all(r["name"] != "laptop" for r in reg.list_runners()[1]["runners"])


def test_runner_restart_reports_lost_tasks():
    reg, c, events = registry()
    tid = reg.start({"runner": "laptop", "project": "web", "prompt": "x"})[1]["id"]
    reg.report("laptop", tid, {"state": "running"})
    reg.hello("laptop", {"projects": ["web"], "running": []})   # came back without it
    assert reg.tasks[tid]["state"] == "failed"
    assert "restarted" in events[-1]["error"]


def test_hello_cleans_projects():
    reg, c, events = registry()
    reg.hello("laptop", {"projects": ["ok", "../bad", 5, "ok"], "running": []})
    assert reg.remote["laptop"]["projects"] == ["ok"]
    assert reg.hello("laptop", {"projects": "web"})[0] == 400


# ---- project areas -----------------------------------------------------------------

def test_project_area_lists_subfolders(tmp_path):
    import agentdeck_tasks
    area = tmp_path / "code"
    for d in ("site", "esp32-muse", ".hidden", "bad name"):
        (area / d).mkdir(parents=True)
    (area / "README.md").write_text("x")
    (tmp_path / "named").mkdir()
    t = agentdeck_tasks.Tasks({"project_roots": [str(area)], "projects": {"site": str(tmp_path / "named")}},
                              lambda: "claude", dict, os.devnull)
    p = t.projects()
    assert sorted(p) == ["bad-name", "esp32-muse", "site"]   # spaces made safe; no hidden, no files
    assert p["bad-name"] == str(area / "bad name")
    assert p["site"] == str(tmp_path / "named")              # a named project wins
    assert t.project_dir("esp32-muse") == str(area / "esp32-muse")
    assert t.project_dir("..") is None and t.project_dir("README.md") is None


def test_project_area_skips_symlinks(tmp_path):
    """SEC-11: a link inside an area (to ~ or /) is not a task target."""
    import agentdeck_tasks
    area = tmp_path / "code"
    (area / "real").mkdir(parents=True)
    (area / "home").symlink_to(tmp_path)
    (area / "root").symlink_to("/")
    t = agentdeck_tasks.Tasks({"project_roots": [str(area)]}, lambda: "claude", dict, os.devnull)
    assert sorted(t.projects()) == ["real"]


def test_new_folder_in_area_reaches_the_hub(env, monkeypatch):
    area = env.dir / "code"
    (area / "one").mkdir(parents=True)
    monkeypatch.setattr(runner_mod, "PROJECTS_RECHECK_S", 0)
    cfg = {"hub": env.url, "token": RTOK, "name": "laptop", "projects": {}, "project_roots": [str(area)]}
    env.runner = runner_mod.Runner(cfg, claude=FAKE, stop=lambda: env.stop)
    threading.Thread(target=env.runner.serve, daemon=True).start()

    def projects():
        rs = call(env, "GET", "/v1/runners", env.device)[1]["runners"]
        return next((r["projects"] for r in rs if r["name"] == "laptop"), None)

    end = time.time() + 5
    while projects() != ["one"] and time.time() < end:
        time.sleep(0.05)
    assert projects() == ["one"]
    (area / "two").mkdir()
    end = time.time() + 25                                    # next ping triggers the recheck
    while projects() != ["one", "two"] and time.time() < end:
        time.sleep(0.2)
    assert projects() == ["one", "two"]


def test_area_cli(env, capsys):
    (env.dir / "code" / "proj").mkdir(parents=True)
    assert runner_mod.main(["add-area", str(env.dir / "code")]) == 0
    capsys.readouterr()
    assert runner_mod.main(["list-projects"]) == 0
    out = capsys.readouterr().out
    assert "proj\t%s   (area)" % (env.dir / "code" / "proj") in out and "area: %s" % (env.dir / "code") in out
    assert runner_mod.main(["remove-area", str(env.dir / "code")]) == 0
    assert runner_mod.main(["add-area", str(env.dir / "missing")]) == 1


def test_area_names():
    import agentdeck_tasks
    assert agentdeck_tasks.area_name("Dragon Hoard Game") == "Dragon-Hoard-Game"
    assert agentdeck_tasks.area_name("ai-os") == "ai-os"
    assert agentdeck_tasks.area_name("  weird!!name  ") == "weird-name"
    assert agentdeck_tasks.area_name("x" * 40) == "x" * 32
    assert agentdeck_tasks.area_name("!!!") is None and agentdeck_tasks.area_name("..") is None


def test_relay_area_cli(env, capsys):
    (env.dir / "projects" / "My Game").mkdir(parents=True)
    assert relay.main(["add-area", str(env.dir / "projects")]) == 0
    capsys.readouterr()
    assert relay.main(["list-projects"]) == 0
    out = capsys.readouterr().out
    assert "My-Game\t%s   (area)" % (env.dir / "projects" / "My Game") in out
    assert relay.main(["remove-area", str(env.dir / "projects")]) == 0


def test_runner_task_reply_and_usage_reach_the_hub(env, monkeypatch):
    monkeypatch.setenv("FAKE_TASK_MODE", "long")
    start_runner(env)
    code, body = call(env, "POST", "/v1/tasks", env.device,
                      {"runner": "laptop", "project": "lapproj", "prompt": "long one"})
    assert code == 201
    wait_task(env, body["id"], "done")
    code, page = call(env, "GET", "/v1/tasks/%s/reply" % body["id"], env.device)
    assert code == 200 and page["runner"] == "laptop" and page["prompt"] == "long one"
    assert page["total"] > 16000 and page["text"].startswith("Line 000")
    u = env.relay.hub.usage_message(time.monotonic())
    assert u["host"] == "laptop" and {w["name"] for w in u["windows"]} == {"five_hour", "seven_day"}


# ---- v1.5 (2026-11-29 re-audit) ---------------------------------------------------

def test_revoked_runner_stream_closes(env, monkeypatch):
    """N-6: revoking a runner's token cuts its open stream; it goes offline."""
    monkeypatch.setattr(relay, "TOKEN_RECHECK_S", 0)
    start_runner(env)
    cfg = relay.load_config()
    cfg.update({"hooks": {"h": HOOK}, "runners": {"other": OTHER}})
    relay.save_config(cfg)
    later = time.time() + 5
    os.utime(os.path.join(relay.config_dir(), "config.json"), (later, later))
    env.relay.cfg_checked = 0
    end = time.time() + 5
    while time.time() < end:
        names = [x["name"] for x in call(env, "GET", "/v1/runners", env.device)[1]["runners"]]
        if "laptop" not in names:
            break
        time.sleep(0.05)
    assert "laptop" not in names
    assert not env.relay.runners.remote["laptop"]["online"]
    assert call(env, "POST", "/api/v1/runner/hello", RTOK, {"projects": []})[0] == 401
    assert call(env, "POST", "/v1/tasks", env.device,
                {"runner": "laptop", "project": "lapproj", "prompt": "x"})[0] == 404


def test_runners_stream_honours_stop():
    rs = runners.Runners("srv", types.SimpleNamespace(projects=lambda: {}), lambda b: None)
    flag = {"stop": False}
    out = []
    t = threading.Thread(target=rs.stream, args=("laptop", out.append), kwargs={"stop": lambda: flag["stop"]},
                         daemon=True)
    t.start()
    end = time.time() + 3
    while not rs.remote.get("laptop", {}).get("online") and time.time() < end:
        time.sleep(0.01)
    assert rs.remote["laptop"]["online"]
    flag["stop"] = True
    t.join(3)
    assert not t.is_alive() and not rs.remote["laptop"]["online"]


def test_runner_stream_counts_toward_the_token_cap(env, monkeypatch):
    """N-11: a runner token's stream takes one of its places."""
    monkeypatch.setattr(relay, "MAX_HOLDS_PER_TOKEN", 1)
    start_runner(env)
    assert env.relay.holds == {("runner", "laptop"): 1}
    env.relay.hub.devices = 1
    aid = call(env, "POST", "/api/v1/approvals", RTOK, {"session_id": "s", "tool": "Bash"})[1]["id"]
    assert call(env, "GET", "/api/v1/approvals/%s?wait=1" % aid, RTOK)[0] == 429


@pytest.mark.parametrize("text,want", [
    ("2.1.332 (Claude Code)\n", (2, 1, 332)),
    ("claude 3.0", (3, 0, 0)),
    ("v2.10.1-beta", (2, 10, 1)),
    ("", None),
    ("unknown", None),
])
def test_parse_claude_version(text, want):
    assert runner_mod.parse_version(text) == want


def test_check_claude_version_warns_but_never_fails():
    def fake(out=None, exc=None):
        def run(*a, **kw):
            if exc:
                raise exc
            return types.SimpleNamespace(stdout=out, stderr="")
        return run
    warned = []
    assert runner_mod.check_claude_version("claude", warned.append, run=fake("2.1.332 (Claude Code)")) == (2, 1, 332)
    assert runner_mod.check_claude_version("claude", warned.append, run=fake("2.2.0")) == (2, 2, 0)
    assert warned == []
    assert runner_mod.check_claude_version("claude", warned.append, run=fake("2.1.331 (Claude Code)")) == (2, 1, 331)
    assert len(warned) == 1 and "older than 2.1.332" in warned[0]
    assert runner_mod.check_claude_version("claude", warned.append, run=fake("???")) is None
    assert runner_mod.check_claude_version("/nope", warned.append, run=fake(exc=FileNotFoundError())) is None
    assert runner_mod.check_claude_version("claude", warned.append,
                                           run=fake(exc=runner_mod.subprocess.TimeoutExpired("c", 15))) is None
    assert len(warned) == 4


def test_check_claude_version_real_binary_missing():
    warned = []
    assert runner_mod.check_claude_version("/definitely/not/claude", warned.append) is None
    assert len(warned) == 1
