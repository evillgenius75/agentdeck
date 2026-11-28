"""AgentDeck tasks (v1.1 M9): start Claude Code work from the device.

The device POSTs {"project", "prompt"}; the relay runs `claude -p` in that
project's folder (only folders on the allowlist, see `add-project`) with the
normal tools. Nothing is pre-approved and nothing is skipped: every action that
needs permission goes through the AgentDeck hook to the local hub and on to the
device, where only Y or a 1 s hold allows it. No answer means denied (claude -p
has no terminal to fall back to). --dangerously-skip-permissions is never used.

The task runs with only project/local settings plus the relay's own hook
settings (--setting-sources project,local), so the server's personal hooks
don't also fire and ask twice. The hook reports the task as an ordinary
session (host = this server, project = folder name); its id is the task id.

Standard library only.
"""
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
import uuid

MAX_RUNNING = 2
TASK_TIMEOUT_S = 30 * 60
MAX_PROMPT_CHARS = 2000
KEEP_FINISHED = 10
APPROVAL_TIMEOUT_S = 120          # a task can wait longer for you than a terminal session
NAME_RE = re.compile(r"^[A-Za-z0-9._-]{1,32}$")
MODEL_RE = re.compile(r"^[a-z0-9][a-z0-9.-]{0,39}$")   # v1.4: an alias (haiku) or a full model id
UUID_RE = re.compile(r"^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$")
# The relay, not Claude, says when a task card is finished: Claude's Stop only
# means its turn ended (it may have left a background command running, and
# claude -p keeps going until that's done), and SessionEnd would remove the
# card seconds after exit. So the hook reports progress, and on_finish posts
# the final Stop when the process really exits (see Tasks.__init__).
STATUS_EVENTS = ["SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse", "PostToolUseFailure",
                 "Notification"]
FORBIDDEN_FLAGS = ("--dangerously-skip-permissions", "--allow-dangerously-skip-permissions",
                   "bypassPermissions")


def card_title(project, model=None):
    """The card's title: the project, plus the model when one was chosen."""
    return ("%s / %s" % (project, model) if model else project)[:47]


def area_name(folder):
    """A project name for a folder in a project area: characters other than
    letters, digits, . _ - become "-", runs collapse, at most 32 long."""
    name = re.sub(r"[^A-Za-z0-9._-]+", "-", folder).strip("-.")[:32].rstrip("-.")
    return name if name and NAME_RE.match(name) else None


def hook_settings(python, hook_path):
    cmd = '"%s" "%s"' % (python, hook_path)
    hooks = {e: [{"hooks": [{"type": "command", "command": cmd, "timeout": 10}]}] for e in STATUS_EVENTS}
    hooks["PermissionRequest"] = [{"hooks": [{"type": "command", "command": cmd,
                                              "timeout": APPROVAL_TIMEOUT_S + 30}]}]
    return {"hooks": hooks}


def finish_event(task, host):
    """The hub event that closes a task's card: done with the summary, done
    with "Stopped from the device", or an error with the reason."""
    body = {"session_id": task.id, "event": "Stop", "project": card_title(task.project, getattr(task, "model", None)),
            "host": host,
            "ts": int(time.time() * 1000)}   # newer than any late hook event, which the hub then drops
    if task.state == "done":
        body["message"] = task.summary or "Finished."
    elif task.state == "stopped":
        body["message"] = "Stopped from the device."
    elif task.state == "timed_out":
        body["error"] = "Stopped after %d minutes (time limit)." % (TASK_TIMEOUT_S // 60)
    else:
        body["error"] = "Task failed" + (": " + task.summary if task.summary else ".")
    return body


class Task:
    __slots__ = ("id", "project", "prompt", "started", "state", "summary", "proc", "stop_requested", "model")

    def __init__(self, tid, project, prompt, now, model=None):
        self.id = tid
        self.model = model
        self.project = project
        self.prompt = prompt
        self.started = now
        self.state = "running"   # running | done | failed | stopped | timed_out
        self.summary = ""
        self.proc = None
        self.stop_requested = False

    def public(self, now):
        return {"id": self.id, "project": self.project, "model": self.model, "state": self.state,
                "age_s": int(now - self.started), "summary": self.summary}


class Tasks:
    def __init__(self, cfg, claude_path, base_env, hook_config_path, hook_path=None,
                 python=sys.executable, clock=time.monotonic, on_finish=None, host=None):
        self.cfg = cfg
        self.host = host                    # card host for this machine's tasks (runner name)
        self.on_finish = on_finish          # callable(task): post the card's final state
        self.claude_path = claude_path      # callable -> path
        self.base_env = base_env            # callable -> dict
        self.hook_config_path = hook_config_path
        self.hook_path = hook_path or os.path.join(os.path.dirname(os.path.abspath(__file__)), "agentdeck_hook.py")
        self.python = python
        self.clock = clock
        self.lock = threading.Lock()
        self.tasks = {}                     # id -> Task (running + recent)

    # ---- config ----
    def projects(self):
        """Allowed projects: name -> folder. Named ones from "projects", plus
        every folder directly inside a "project_roots" folder (a project
        area, e.g. ~/code), named after the folder (see area_name); a named
        one wins on a clash. Hidden folders are skipped."""
        out = {}
        roots = self.cfg.get("project_roots")
        for root in roots if isinstance(roots, list) else []:
            if not isinstance(root, str):
                continue
            root = os.path.realpath(os.path.expanduser(root))
            try:
                names = sorted(os.listdir(root))
            except OSError:
                continue
            for name in names:
                path = os.path.join(root, name)
                if name.startswith(".") or not os.path.isdir(path):
                    continue
                key = area_name(name)   # "Dragon Hoard Game" -> "Dragon-Hoard-Game"
                if key:
                    out.setdefault(key, path)
        p = self.cfg.get("projects")
        if isinstance(p, dict):
            out.update(p)
        return out

    def project_dir(self, name):
        if not isinstance(name, str) or not NAME_RE.match(name):
            return None
        path = self.projects().get(name)
        if not isinstance(path, str):
            return None
        path = os.path.realpath(os.path.expanduser(path))
        return path if os.path.isdir(path) else None

    def write_hook_config(self, hub_url, token):
        """Where the task's hook reports: the local hub, with an internal token."""
        cfg = {"targets": [{"url": hub_url, "token": token, "kind": "hub"}],
               "approval_timeout_s": APPROVAL_TIMEOUT_S}
        d = os.path.dirname(self.hook_config_path)
        os.makedirs(d, mode=0o700, exist_ok=True)
        tmp = self.hook_config_path + ".tmp"
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(cfg, f)
        os.replace(tmp, self.hook_config_path)

    def command(self, session_id, prompt, model=None):
        args = [self.claude_path(), "-p", "--output-format", "json"]
        if model:
            assert MODEL_RE.match(model)
            args += ["--model", model]
        args += [
                "--permission-mode", "manual",
                "--setting-sources", "project,local",
                "--settings", json.dumps(hook_settings(self.python, self.hook_path)),
                "--session-id", session_id,
                "--", prompt]
        assert not any(f in a for a in args[:-1] for f in FORBIDDEN_FLAGS)
        return args

    # ---- API ----
    def list(self):
        with self.lock:
            now = self.clock()
            return 200, {"tasks": [t.public(now) for t in sorted(self.tasks.values(), key=lambda t: t.started)]}

    def start(self, body, tid=None):
        """Start a task. A remote runner passes the hub's task id as `tid`."""
        if not isinstance(body, dict):
            return 400, {"error": "malformed JSON"}
        name, prompt, model = body.get("project"), body.get("prompt"), body.get("model") or None
        if model is not None and (not isinstance(model, str) or not MODEL_RE.match(model)):
            return 400, {"error": "bad model"}
        if not isinstance(prompt, str) or not prompt.strip():
            return 400, {"error": "prompt required"}
        if len(prompt) > MAX_PROMPT_CHARS:
            return 413, {"error": "prompt too long"}
        cwd = self.project_dir(name)
        if not cwd:
            return 404, {"error": "unknown project"}
        with self.lock:
            if sum(1 for t in self.tasks.values() if t.state == "running") >= MAX_RUNNING:
                return 409, {"error": "%d tasks are already running" % MAX_RUNNING}
            if tid is None:
                tid = str(uuid.uuid4())
            elif not UUID_RE.match(tid) or tid in self.tasks:
                return 400, {"error": "bad task id"}
            task = Task(tid, name, prompt, self.clock(), model)
            env = dict(self.base_env())
            for k in ("AGENTDECK_DISABLE", "AGENTDECK_URL", "AGENTDECK_TOKEN"):
                env.pop(k, None)
            env["AGENTDECK_CONFIG"] = self.hook_config_path
            env["AGENTDECK_PROJECT"] = card_title(name, model)   # "website / haiku"
            if self.host:
                env["AGENTDECK_HOST"] = self.host
            try:
                task.proc = subprocess.Popen(self.command(tid, prompt, model), cwd=cwd, env=env,
                                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                             stderr=subprocess.PIPE, start_new_session=True)
            except OSError as e:
                return 500, {"error": "can't start claude: %s" % e}
            self.tasks[tid] = task
            self._prune()
        threading.Thread(target=self._watch, args=(task,), daemon=True).start()
        return 201, {"id": tid, "project": name, "model": model}

    def stop(self, tid):
        if not isinstance(tid, str) or not UUID_RE.match(tid):
            return 404, {"error": "no such task"}
        with self.lock:
            t = self.tasks.get(tid)
            if t is None:
                return 404, {"error": "no such task"}
            if t.state == "running":
                t.stop_requested = True
                self._kill(t.proc)
            return 200, t.public(self.clock())

    # ---- internals ----
    def _prune(self):
        done = sorted((t for t in self.tasks.values() if t.state != "running"), key=lambda t: t.started)
        for t in done[:max(0, len(done) - KEEP_FINISHED)]:
            del self.tasks[t.id]

    @staticmethod
    def _kill(proc):
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except OSError:
            pass

    def _watch(self, task):
        state, summary = "failed", ""
        try:
            out, err = task.proc.communicate(timeout=TASK_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            self._kill(task.proc)
            try:
                out, err = task.proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(task.proc.pid, signal.SIGKILL)
                except OSError:
                    pass
                out, err = b"", b""
            state = "timed_out"
        else:
            try:
                res = json.loads(out or b"{}")
            except ValueError:
                res = {}
            text = res.get("result") if isinstance(res, dict) else None
            if isinstance(res, dict) and res.get("subtype") == "success" and not res.get("is_error"):
                state = "done"
            summary = " ".join(str(text or "").split())[:200]
            if not summary and state != "done":
                tail = (err or b"").decode(errors="replace").strip().splitlines()[-1:] or [""]
                summary = tail[0][:200]
        with self.lock:
            if task.stop_requested:
                state = "stopped"
            task.state, task.summary = state, summary
            self._prune()
        if self.on_finish:
            try:
                self.on_finish(task)
            except Exception:
                pass
