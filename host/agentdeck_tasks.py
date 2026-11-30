"""AgentDeck tasks (v1.1 M9): start Claude Code work from the device.

The device POSTs {"project", "prompt"}; the relay runs `claude -p` in that
project's folder (only folders on the allowlist, see `add-project`) with the
normal tools. Nothing is pre-approved and nothing is skipped: every action that
needs permission goes through the AgentDeck hook to the local hub and on to the
device, where only Y or a 1 s hold allows it. No answer means denied (claude -p
has no terminal to fall back to). --dangerously-skip-permissions is never used.

v1.4.4 (audit S-2): the task loads no settings files at all
(--setting-sources "" and --strict-mcp-config), only the relay's own hook
settings. A repo's .claude/settings*.json allow rules, hooks and MCP servers
can't pre-approve anything or run code, and the server's personal hooks don't
also fire and ask twice. The repo's CLAUDE.md still loads (guidance only). The hook reports the task as an ordinary
session (host = this server, project = folder name); its id is the task id.

Standard library only.
"""
import json
import os
import re
import shlex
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
MAX_REPLY_BYTES = 64 * 1024       # v1.4.2: the whole reply (UTF-8), read on the device page by page
REPLY_PAGE_BYTES = 4096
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


def usage_from_rate_event(event):
    """v1.4.2: claude -p's stream-json `rate_limit_event` -> the hub's
    rate_limits shape ({"five_hour": {"used_percentage", "resets_at"}, ...}),
    or None. utilization is 0..1."""
    if not isinstance(event, dict) or event.get("type") != "rate_limit_event":
        return None
    info = event.get("rate_limit_info")
    wins = info.get("unifiedWindows") if isinstance(info, dict) else None
    if not isinstance(wins, dict):
        return None
    out = {}
    for name, w in wins.items():
        if not isinstance(name, str) or not isinstance(w, dict):
            continue
        u = w.get("utilization")
        if isinstance(u, bool) or not isinstance(u, (int, float)):
            continue
        win = {"used_percentage": max(0.0, min(100.0, u * 100.0))}
        r = w.get("resetsAt")
        if isinstance(r, (int, float)) and not isinstance(r, bool):
            win["resets_at"] = int(r)
        out[name] = win
    return out or None


def parse_output(out):
    """claude -p stdout -> (result event or {}, latest rate_limits or None).
    Accepts stream-json (one event per line) or a single json object."""
    res, limits = {}, None
    text = (out or b"").decode("utf-8", errors="replace") if isinstance(out, bytes) else (out or "")
    for line in text.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            ev = json.loads(line)
        except ValueError:
            continue
        if not isinstance(ev, dict):
            continue
        if ev.get("type") == "result":
            res = ev
        u = usage_from_rate_event(ev)
        if u:
            limits = u
    return res, limits


def clip_utf8(text, limit):
    """`text` cut to at most `limit` UTF-8 bytes, never mid-character."""
    data = str(text or "").encode("utf-8")
    if len(data) <= limit:
        return str(text or "")
    return data[:limit].decode("utf-8", errors="ignore")


def reply_page(meta, reply, offset):
    """One page of a stored reply: at most REPLY_PAGE_BYTES of UTF-8, never
    cutting a character. `offset` counts bytes. -> (status, body)."""
    data = (reply or "").encode("utf-8")
    if not isinstance(offset, int) or offset < 0 or offset > len(data):
        return 400, {"error": "bad offset"}
    end = min(len(data), offset + REPLY_PAGE_BYTES)
    while end < len(data) and (data[end] & 0xC0) == 0x80:   # back off a continuation byte
        end -= 1
    body = dict(meta)
    if offset:
        body.pop("prompt", None)   # only the first piece carries it
    body.update({"total": len(data), "offset": offset, "next": end,
                 "text": data[offset:end].decode("utf-8", errors="replace")})
    return 200, body


def hook_settings(python, hook_path, config_path=None, project=None, host=None):
    # v1.4.4: the hook ignores AGENTDECK_CONFIG when run as a hook, so the
    # task's own hook config is passed on its command line. v1.5.0 (re-audit
    # N-14): so are the card's project and host labels, which the hook no
    # longer takes from the environment.
    cmd = '"%s" "%s"' % (python, hook_path)
    if config_path:
        cmd += ' --config "%s"' % config_path
    if project:
        cmd += " --project " + shlex.quote(project)
    if host:
        cmd += " --host " + shlex.quote(host)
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
    __slots__ = ("id", "project", "prompt", "started", "state", "summary", "proc", "stop_requested", "model",
                 "reply")

    def __init__(self, tid, project, prompt, now, model=None):
        self.id = tid
        self.model = model
        self.project = project
        self.prompt = prompt
        self.started = now
        self.state = "running"   # running | done | failed | stopped | timed_out
        self.summary = ""
        self.reply = ""
        self.proc = None
        self.stop_requested = False

    def public(self, now):
        return {"id": self.id, "project": self.project, "model": self.model, "state": self.state,
                "age_s": int(now - self.started), "summary": self.summary}


class Tasks:
    def __init__(self, cfg, claude_path, base_env, hook_config_path, hook_path=None,
                 python=sys.executable, clock=time.monotonic, on_finish=None, host=None, on_usage=None):
        self.cfg = cfg
        self.on_usage = on_usage            # callable(rate_limits): v1.4.2 usage ring refresh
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
                # v1.4.4 (SEC-11): a symlink could point anywhere (~, /), so
                # only real folders directly inside the area count.
                if name.startswith(".") or os.path.islink(path) or not os.path.isdir(path):
                    continue
                if os.path.dirname(os.path.realpath(path)) != root:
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

    def command(self, session_id, prompt, model=None, project=None):
        args = [self.claude_path(), "-p", "--output-format", "stream-json", "--verbose"]
        if model:
            if not MODEL_RE.match(model):          # explicit checks: asserts vanish under python -O
                raise ValueError("bad model")
            args += ["--model", model]
        args += [
                "--permission-mode", "manual",
                "--setting-sources", "",           # no user/project/local settings (audit S-2)
                "--strict-mcp-config",             # and no MCP servers
                "--settings", json.dumps(hook_settings(self.python, self.hook_path, self.hook_config_path,
                                                       project, self.host)),
                "--session-id", session_id,
                "--", prompt]
        if any(f in a for a in args[:-1] for f in FORBIDDEN_FLAGS):
            raise ValueError("forbidden flag")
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
            env["AGENTDECK_CONFIG"] = self.hook_config_path   # for the CLI; the hook uses --config
            for k in ("AGENTDECK_PROJECT", "AGENTDECK_HOST"):
                env.pop(k, None)
            try:
                task.proc = subprocess.Popen(self.command(tid, prompt, model, card_title(name, model)),
                                             cwd=cwd, env=env,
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

    def reply(self, tid, offset=0):
        """v1.4.2: a page of a finished task's full reply."""
        if not isinstance(tid, str) or not UUID_RE.match(tid):
            return 404, {"error": "no such task"}
        with self.lock:
            t = self.tasks.get(tid)
            if t is None:
                return 404, {"error": "no such task"}
            meta = {"id": t.id, "project": t.project, "prompt": t.prompt, "model": t.model, "state": t.state}
            reply = t.reply
        return reply_page(meta, reply, offset)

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
        state, summary, reply, limits = "failed", "", "", None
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
            res, limits = parse_output(out)
            text = res.get("result")
            if res.get("subtype") == "success" and not res.get("is_error"):
                state = "done"
            reply = clip_utf8(text, MAX_REPLY_BYTES)
            summary = " ".join(reply.split())[:200]
            if not summary and state != "done":
                tail = (err or b"").decode(errors="replace").strip().splitlines()[-1:] or [""]
                summary = tail[0][:200]
        with self.lock:
            if task.stop_requested:
                state = "stopped"
            task.state, task.summary, task.reply = state, summary, reply
            self._prune()
        if limits and self.on_usage:
            try:
                self.on_usage(limits)
            except Exception:
                pass
        if self.on_finish:
            try:
                self.on_finish(task)
            except Exception:
                pass
