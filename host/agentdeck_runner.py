#!/usr/bin/env python3
"""AgentDeck runner (v1.3): lets the T-Deck start Claude Code tasks on this
computer, wherever it and the device are.

It keeps one outbound HTTPS connection to the hub (the relay on your server,
e.g. https://server.tailnet.ts.net) with a runner token, tells the hub which
projects it allows, and runs the tasks the hub sends with agentdeck_tasks
(claude -p in the project folder, nothing pre-approved, never skipping
permissions; every change asks the device first through the hub).

  agentdeck_runner.py install --hub URL [--name NAME]   config + systemd user unit
  agentdeck_runner.py add-project NAME PATH | list-projects | remove-project NAME
  agentdeck_runner.py add-area PATH | remove-area PATH  every folder inside PATH is a project
  agentdeck_runner.py serve                             run (systemd runs this)
  agentdeck_runner.py status                            config summary (no token)

Get the token on the server: agentdeck_relay.py add-runner NAME (NAME defaults
to this computer's hostname, so cards and the device's picker match).
Config: ~/.config/agentdeck-runner/config.json (mode 600), or
$AGENTDECK_RUNNER_DIR. Standard library only; the token is never printed.
"""
import getpass
import json
import os
import re
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import agentdeck_tasks  # noqa: E402

VERSION = "0.1.0"
STREAM_IDLE_S = 45          # the hub pings every 15 s
MAX_BACKOFF_S = 30
PROJECTS_RECHECK_S = 60
UNIT = "agentdeck-runner.service"
# v1.5 (N-19): tasks rely on `--setting-sources ""` meaning "no settings
# files", verified on this CLI version. Older ones get a warning at startup.
MIN_CLAUDE_VERSION = (2, 1, 332)
INSTALL_DIR = os.path.join(os.path.expanduser("~"), ".local", "share", "agentdeck-runner")


def log(msg):
    print("%s %s" % (time.strftime("%Y-%m-%dT%H:%M:%S"), msg), flush=True)


def parse_version(text):
    """(major, minor, patch) from `claude --version` output such as
    "2.1.332 (Claude Code)", or None. Lenient: the first a.b[.c] wins."""
    m = re.search(r"(\d+)\.(\d+)(?:\.(\d+))?", text or "")
    return (int(m.group(1)), int(m.group(2)), int(m.group(3) or 0)) if m else None


def check_claude_version(claude, warn, minimum=MIN_CLAUDE_VERSION, run=subprocess.run):
    """Warn (never fail) if the claude CLI is older than `minimum` or its
    version can't be read. Returns the parsed version or None."""
    want = ".".join(str(x) for x in minimum)
    try:
        out = run([claude, "--version"], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=15)
        text = (out.stdout or "") + " " + (out.stderr or "")
    except Exception as e:   # missing binary, timeout, anything: just warn
        warn("warning: couldn't run %s --version (%s); tasks need Claude Code %s or newer"
             % (claude, e.__class__.__name__, want))
        return None
    v = parse_version(text)
    if v is None:
        warn("warning: couldn't read the Claude Code version from %r; %s or newer is required"
             % (text.strip()[:60], want))
    elif v < tuple(minimum):
        warn("warning: Claude Code %s is older than %s; task isolation (--setting-sources \"\") "
             "is only verified on %s or newer. Update claude." % (".".join(map(str, v)), want, want))
    return v


def config_dir():
    return os.environ.get("AGENTDECK_RUNNER_DIR") or os.path.join(os.path.expanduser("~"), ".config", "agentdeck-runner")


def config_path():
    return os.path.join(config_dir(), "config.json")


def load_config():
    try:
        with open(config_path(), "r", encoding="utf-8") as f:
            cfg = json.load(f)
        return cfg if isinstance(cfg, dict) else {}
    except (OSError, ValueError):
        return {}


def save_config(cfg):
    os.makedirs(config_dir(), mode=0o700, exist_ok=True)
    tmp = config_path() + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(cfg, f, indent=2)
        f.write("\n")
    os.replace(tmp, config_path())


class Hub:
    def __init__(self, url, token):
        self.url = url.rstrip("/")
        self.token = token
        self.ctx = ssl.create_default_context()

    def request(self, method, path, body=None, timeout=20):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.url + path, data=data, method=method)
        req.add_header("Authorization", "Bearer " + self.token)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=timeout, context=self.ctx if self.url.startswith("https") else None) as r:
                raw = r.read()
                return r.status, (json.loads(raw) if raw else None)
        except urllib.error.HTTPError as e:
            return e.code, None

    def stream(self):
        req = urllib.request.Request(self.url + "/api/v1/runner/stream")
        req.add_header("Authorization", "Bearer " + self.token)
        return urllib.request.urlopen(req, timeout=STREAM_IDLE_S,
                                      context=self.ctx if self.url.startswith("https") else None)


class Runner:
    def __init__(self, cfg, hub=None, claude=None, stop=lambda: False):
        self.cfg = cfg
        self.hub = hub or Hub(cfg["hub"], cfg["token"])
        self.stop = stop
        claude_path = claude or cfg.get("claude") or shutil.which("claude") or \
            os.path.expanduser("~/.local/bin/claude")
        self.tasks = agentdeck_tasks.Tasks(
            cfg, lambda: claude_path, lambda: dict(os.environ),
            os.path.join(config_dir(), "task-hook.json"),
            hook_path=os.path.join(HERE, "agentdeck_hook.py"), on_finish=self.finished, on_usage=self.usage_seen,
            host=cfg.get("name") or socket.gethostname())
        # The tasks' hook reports to the hub with this runner's token (it can
        # post events and ask for approvals, never decide them).
        self.tasks.write_hook_config(self.hub.url, self.hub.token)

    def usage_seen(self, limits):
        """v1.4.2: plan limits from a task's claude -p run refresh the device's ring."""
        try:
            self.hub.request("POST", "/api/v1/usage", {"rate_limits": limits, "partial": True})
        except OSError:
            pass

    def finished(self, task):
        status = None
        for attempt in range(5):
            try:
                status, _ = self.hub.request("POST", "/api/v1/runner/tasks/" + task.id,
                                             {"state": task.state, "summary": task.summary,
                                              "reply": task.reply})
                if status in (200, 404):
                    break
            except OSError:
                pass
            time.sleep(min(30, 2 ** attempt))
        log("task %s %s (report: HTTP %s)" % (task.id[:8], task.state, status))

    def hello(self):
        running = [t.id for t in self.tasks.tasks.values() if t.state == "running"]
        self.sent_projects = sorted(self.tasks.projects())
        self.last_check = time.monotonic()
        status, _ = self.hub.request("POST", "/api/v1/runner/hello", {
            "projects": self.sent_projects, "running": running, "version": VERSION})
        return status

    def recheck_projects(self):
        """A folder added to a project area shows up without a restart."""
        if time.monotonic() - getattr(self, "last_check", 0) < PROJECTS_RECHECK_S:
            return
        self.last_check = time.monotonic()
        if sorted(self.tasks.projects()) != getattr(self, "sent_projects", None):
            log("projects changed; telling the hub")
            self.hello()

    def handle(self, msg):
        kind = msg.get("type")
        if kind == "start":
            tid = msg.get("task_id")
            code, resp = self.tasks.start({"project": msg.get("project"), "prompt": msg.get("prompt"),
                                           "model": msg.get("model")}, tid=tid)
            if code == 201:
                log("task %s started in %s" % (tid[:8], msg.get("project")))
                self.hub.request("POST", "/api/v1/runner/tasks/" + tid, {"state": "running"})
            else:
                log("task %s refused: %s" % (str(tid)[:8], (resp or {}).get("error")))
                self.hub.request("POST", "/api/v1/runner/tasks/%s" % tid,
                                 {"state": "failed", "summary": (resp or {}).get("error", "refused")})
        elif kind == "stop":
            self.tasks.stop(msg.get("task_id"))

    def run_once(self):
        """One hello + stream connection. Returns True if it got connected."""
        status = self.hello()
        if status != 200:
            log("hello: HTTP %s" % status)
            return False
        resp = self.hub.stream()
        log("connected to %s as %s, projects: %s" % (self.hub.url, self.cfg.get("name", "?"),
                                                       ", ".join(sorted(self.tasks.projects())) or "none"))
        try:
            for raw in resp:
                if self.stop():
                    break
                try:
                    msg = json.loads(raw)
                except ValueError:
                    continue
                if isinstance(msg, dict):
                    self.handle(msg)
                self.recheck_projects()   # runs at least every ping (15 s)
        finally:
            resp.close()
        return True

    def serve(self):
        backoff = 1
        while not self.stop():
            try:
                ok = self.run_once()
                backoff = 1 if ok else min(MAX_BACKOFF_S, backoff * 2)
            except (OSError, ValueError) as e:
                log("hub connection: %s" % e.__class__.__name__)
                backoff = min(MAX_BACKOFF_S, backoff * 2)
            if not self.stop():
                time.sleep(backoff)


# ---------------------------------------------------------------- CLI ----

def unit_text():
    return """[Unit]
Description=AgentDeck runner (tasks from the T-Deck)
After=network-online.target

[Service]
ExecStart=%s -u %s serve
Restart=always
RestartSec=10

[Install]
WantedBy=default.target
""" % (sys.executable, os.path.join(INSTALL_DIR, "agentdeck_runner.py"))


def cmd_install(args):
    cfg = load_config()
    hub = args.get("hub") or cfg.get("hub")
    if not hub or not hub.startswith("https://"):
        print("usage: agentdeck_runner.py install --hub https://your-server.tailnet.ts.net [--name NAME]")
        return 2
    cfg["hub"] = hub.rstrip("/")
    cfg["name"] = args.get("name") or cfg.get("name") or socket.gethostname()
    token = os.environ.get("AGENTDECK_RUNNER_TOKEN") or getpass.getpass(
        "Runner token (on the server: agentdeck_relay.py add-runner %s): " % cfg["name"]).strip()
    if token:
        cfg["token"] = token
    if not cfg.get("token"):
        print("A runner token is required.")
        return 2
    cfg.setdefault("projects", {})
    status, _ = Hub(cfg["hub"], cfg["token"]).request("POST", "/api/v1/runner/hello",
                                                     {"projects": sorted(cfg["projects"]), "running": []})
    print("hub check: %s" % ("OK" if status == 200 else "HTTP %s (token or URL wrong?)" % status))
    save_config(cfg)
    os.makedirs(INSTALL_DIR, exist_ok=True)
    for f in ("agentdeck_runner.py", "agentdeck_tasks.py", "agentdeck_hook.py"):
        shutil.copy2(os.path.join(HERE, f), os.path.join(INSTALL_DIR, f))
    unit_dir = os.path.join(os.path.expanduser("~"), ".config", "systemd", "user")
    os.makedirs(unit_dir, exist_ok=True)
    with open(os.path.join(unit_dir, UNIT), "w") as f:
        f.write(unit_text())
    subprocess.run(["systemctl", "--user", "daemon-reload"], check=False)
    subprocess.run(["systemctl", "--user", "enable", "--now", UNIT], check=False)
    subprocess.run(["systemctl", "--user", "restart", UNIT], check=False)
    print("Installed %s as runner %r (%d project(s)). Add folders with: agentdeck_runner.py add-project NAME PATH"
          % (UNIT, cfg["name"], len(cfg["projects"])))
    return 0


def restart_if_installed():
    if os.path.exists(os.path.join(os.path.expanduser("~"), ".config", "systemd", "user", UNIT)):
        subprocess.run(["systemctl", "--user", "restart", UNIT], check=False)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    cmd = argv[0] if argv else "serve"
    if cmd == "serve":
        cfg = load_config()
        if not cfg.get("hub") or not cfg.get("token"):
            sys.exit("not set up: run agentdeck_runner.py install --hub URL")
        log("agentdeck-runner %s starting as %s" % (VERSION, cfg.get("name")))
        r = Runner(cfg)
        check_claude_version(r.tasks.claude_path(), log)
        r.serve()
        return 0
    if cmd == "install":
        args, i = {}, 1
        while i < len(argv) - 1:
            if argv[i] in ("--hub", "--name"):
                args[argv[i][2:]] = argv[i + 1]
                i += 2
            else:
                i += 1
        return cmd_install(args)
    if cmd == "add-project":
        if len(argv) != 3 or not agentdeck_tasks.NAME_RE.match(argv[1]):
            print("usage: agentdeck_runner.py add-project NAME PATH   (NAME: letters, digits, . _ -)")
            return 2
        path = os.path.realpath(os.path.expanduser(argv[2]))
        if not os.path.isdir(path):
            print("not a folder: %s" % path)
            return 1
        cfg = load_config()
        cfg.setdefault("projects", {})[argv[1]] = path
        save_config(cfg)
        restart_if_installed()
        print("tasks from the T-Deck may now run in %s as %r" % (path, argv[1]))
        return 0
    if cmd in ("add-area", "remove-area"):
        if len(argv) != 2:
            print("usage: agentdeck_runner.py %s PATH" % cmd)
            return 2
        path = os.path.realpath(os.path.expanduser(argv[1]))
        cfg = load_config()
        roots = [r for r in cfg.get("project_roots", []) if isinstance(r, str)]
        if cmd == "add-area":
            if not os.path.isdir(path):
                print("not a folder: %s" % path)
                return 1
            if path not in roots:
                roots.append(path)
        else:
            if path not in roots:
                print("not a project area: %s" % path)
                return 1
            roots.remove(path)
        cfg["project_roots"] = roots
        save_config(cfg)
        restart_if_installed()
        if cmd == "add-area":
            print("every folder in %s is now a project for tasks from the T-Deck" % path)
        return 0
    if cmd in ("list-projects", "remove-project"):
        cfg = load_config()
        projects = cfg.get("projects") if isinstance(cfg.get("projects"), dict) else {}
        if cmd == "list-projects":
            everything = agentdeck_tasks.Tasks(cfg, lambda: "", dict, os.devnull).projects()
            for name in sorted(everything):
                print("%s\t%s%s" % (name, everything[name], "" if name in projects else "   (area)"))
            for r in cfg.get("project_roots", []):
                print("area: %s" % r)
            return 0
        if len(argv) != 2 or projects.pop(argv[1], None) is None:
            print("no project named %r" % (argv[1] if len(argv) > 1 else ""))
            return 1
        cfg["projects"] = projects
        save_config(cfg)
        restart_if_installed()
        return 0
    if cmd == "status":
        cfg = load_config()
        print("hub: %s\nname: %s\ntoken: %s\nprojects: %s" % (
            cfg.get("hub"), cfg.get("name"), "set" if cfg.get("token") else "MISSING",
            ", ".join(sorted(cfg.get("projects", {}))) or "none"))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
