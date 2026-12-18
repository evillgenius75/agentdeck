#!/usr/bin/env python3
"""AgentDeck chat relay (M5b, PRD FR-10).

Runs on the always-on server, published with Tailscale Funnel. The T-Deck
POSTs a question; the relay runs `claude -p` in the server's home folder
with read-only tools and streams the reply back as newline-delimited JSON.

  POST /v1/chat   {"conversation": <uuid|null>, "message": "..."}
      -> {"type":"start","conversation":"<uuid>"}
         {"type":"text","text":"..."}            (incremental)
         {"type":"tool","name":"Read","detail":"~/notes.txt"}
         {"type":"ping"}                          (keep-alive every 15 s)
         {"type":"done"} | {"type":"error","message":"..."}
  POST /v1/transcribe   body: raw 16 kHz mono s16le PCM, <= 30 s
                        Content-Type: audio/L16;rate=16000
      -> {"text": "..."}   (forwarded to agentdeck_stt.py on 127.0.0.1:8789)
         503 if the speech service is down, 413 over 30 s, 409 while busy
  GET  /v1/health -> {"ok": true, "version": "..."}   (no auth)

Hub (v1.1, see agentdeck_hub.py): the device's own API for hooks, plus a
stream for the device, so it works on any network.
  POST /api/v1/events, POST /api/v1/approvals, GET|DELETE /api/v1/approvals/{id}
  GET  /api/v1/sessions                      hook or device token
  GET  /api/v1/stream                        device token only (NDJSON)
  POST /api/v1/approvals/{id}/decision       device token only
  POST /api/v1/device-health                 device token only (its /health, every 5 min)
  POST /api/v1/device-alive                  device token only: heartbeat every 10 s (v1.5.1)
  GET  /api/v1/device-health                 hook or device token -> {"age_s", "health"}
  POST /api/v1/usage {"host","rate_limits"}  hook/runner/device: plan limits (v1.4), streamed to the device
  GET  /api/v1/health                        no auth
The relay token is the device token. Hook tokens (one per machine) can post
events and create/poll/cancel approvals, but never read the stream or decide.
v1.5: a hook or runner token polls and cancels only the approvals it created
and lists only its own machine's sessions; it may hold at most 4 long-polls or
streams at once; revoking a token closes its open streams within seconds.

Tasks (v1.1, see agentdeck_tasks.py), device token only:
  GET  /v1/projects -> {"projects": ["website", ...]}   (the allowlist)
  POST /v1/tasks {"project","prompt"} -> 201 {"id"}     (runs claude -p there)
  GET  /v1/tasks;  DELETE /v1/tasks/{id}                (list; stop one)
  GET  /v1/tasks/{id}/reply?offset=N                    a page of a finished task's full reply (v1.4.2)

Runners (v1.3, see agentdeck_runners.py): other computers run
agentdeck_runner.py with a runner token and take tasks from the hub.
  GET  /v1/runners -> {"runners":[{"name","projects","online"}]}   device token
  POST /v1/tasks {"runner"?, ...}            no runner: this machine
  POST /api/v1/runner/hello, GET /api/v1/runner/stream,
  POST /api/v1/runner/tasks/{id}             runner token (name comes from it)
A runner token can also do what a hook token does (its tasks' hook uses it).

Usage:
  agentdeck_relay.py init     create config + relay token if missing
  agentdeck_relay.py serve    run the server (systemd runs this)
  agentdeck_relay.py token    print the relay token (= the device token)
  agentdeck_relay.py add-hook NAME     create a hook token for a machine, print it
  agentdeck_relay.py list-hooks        hook names (tokens are not shown)
  agentdeck_relay.py revoke-hook NAME
  agentdeck_relay.py add-project NAME PATH   allow tasks in this folder
  agentdeck_relay.py list-projects | remove-project NAME
  agentdeck_relay.py add-area PATH | remove-area PATH   every folder inside PATH is a project
  agentdeck_relay.py set-models a,b,c         models the device may pick (v1.4)
  agentdeck_relay.py add-runner NAME          token for another computer's runner
  agentdeck_relay.py list-runners | revoke-runner NAME

Files (mode 600, in ~/.config/agentdeck-relay/):
  config.json  {"token", "port", "claude"}  (chat runs in <dir>/chat, v1.4.4)
  env          KEY=VALUE lines (CLAUDE_CODE_OAUTH_TOKEN) passed to claude
  state.json   conversations this relay created (only these can be resumed)

Python 3.9+, standard library only.
"""
import array
import hmac
import json
import os
import queue
import re
import secrets
import shutil
import socket
import signal
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agentdeck_hub  # noqa: E402  (v1.1 hub: hooks and device meet here)
import agentdeck_tasks  # noqa: E402  (v1.1: tasks started from the device)
import agentdeck_runners  # noqa: E402  (v1.3: tasks on any of your computers)
from agentdeck_runner import check_claude_version  # noqa: E402  (v1.5, N-19)

VERSION = "0.6.1"
MAX_MESSAGE_CHARS = 2000
MAX_BODY_BYTES = 8 * 1024
SOCKET_TIMEOUT_S = 30         # P-3: per socket read
REQUEST_DEADLINE_S = 30       # v1.5 (N-11): request line + headers + body, in total
MAX_HANDLERS = 64             # P-3: concurrent connections
DEVICE_RESERVED_SLOTS = 4     # v1.5 (N-11): of MAX_HANDLERS, kept for the device token
MAX_HOLDS_PER_TOKEN = 4       # v1.5 (N-11): concurrent long-polls + streams per hook/runner token
TOKEN_RECHECK_S = 5           # v1.5 (N-6): open streams re-check their token this often
MAX_REPORT_BYTES = 80 * 1024   # v1.4.2: a runner's final report carries the task's full reply
REPLY_TIMEOUT_S = 180
PING_EVERY_S = 15
MAX_CONVERSATIONS = 200
# v1.4.4 (audit SEC-3): chat may only search the web. No file tools (nothing
# to read the relay's tokens with) and no WebFetch (no URL to send them to).
CHAT_TOOLS = "WebSearch"
DEFAULT_MODELS = ["sonnet", "haiku", "opus", "fable"]   # v1.4: what the device may pick (config "models")
SYSTEM_PROMPT = ("Your answers are shown on a 320x240 handheld screen: be concise, use plain text, "
                 "no markdown tables or headings.")
STT_URL = "http://127.0.0.1:8789/transcribe"   # config key "stt_url" overrides
STT_TIMEOUT_S = 60
AUDIO_RATE = 16000
MAX_AUDIO_SECONDS = 30
MAX_AUDIO_BYTES = AUDIO_RATE * 2 * MAX_AUDIO_SECONDS   # 960,000 bytes (s16le mono)
# M5e: the device sends IMA ADPCM (4:1) in WAV-style mono blocks of 256 bytes
# (int16 first sample, uint8 step index, uint8 0, 252 bytes of nibbles, low
# nibble first = 505 samples). Decoded here to s16le for the STT service.
ADPCM_BLOCK = 256
ADPCM_SAMPLES_PER_BLOCK = 505
MAX_ADPCM_BYTES = -(-AUDIO_RATE * MAX_AUDIO_SECONDS // ADPCM_SAMPLES_PER_BLOCK) * ADPCM_BLOCK

_ADPCM_STEP = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88,
    97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660,
    4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767]
_ADPCM_INDEX = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]


def ima_adpcm_decode(data):
    """Decode device ADPCM blocks to s16le bytes. Raises ValueError on bad framing."""
    if not data or len(data) % ADPCM_BLOCK:
        raise ValueError("ADPCM length must be a multiple of %d" % ADPCM_BLOCK)
    out = array.array("h")
    step_t, index_t = _ADPCM_STEP, _ADPCM_INDEX
    for b in range(0, len(data), ADPCM_BLOCK):
        pred = int.from_bytes(data[b:b + 2], "little", signed=True)
        idx = data[b + 2]
        if idx > 88:
            raise ValueError("bad ADPCM step index")
        out.append(pred)
        for byte in data[b + 4:b + ADPCM_BLOCK]:
            for nib in (byte & 0x0F, byte >> 4):
                step = step_t[idx]
                delta = step >> 3
                if nib & 4:
                    delta += step
                if nib & 2:
                    delta += step >> 1
                if nib & 1:
                    delta += step >> 2
                pred = pred - delta if nib & 8 else pred + delta
                pred = 32767 if pred > 32767 else -32768 if pred < -32768 else pred
                idx += index_t[nib]
                idx = 0 if idx < 0 else 88 if idx > 88 else idx
                out.append(pred)
    if sys.byteorder != "little":
        out.byteswap()
    return out.tobytes()
STT_DOWN_MESSAGE = "Speech service unavailable"
UUID_RE = re.compile(r"^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$")

FAIL_LIMIT = 5          # failed auths per client per window
FAIL_WINDOW_S = 60
GLOBAL_FAIL_LIMIT = 30  # across all clients: lock out unknown tokens for a window (valid ones still pass)
APPROVALS_PER_MIN = 30  # v1.4.4 (SEC-4): per hook/runner token


def config_dir():
    return os.environ.get("AGENTDECK_RELAY_DIR") or os.path.join(os.path.expanduser("~"), ".config", "agentdeck-relay")


def chat_dir():
    """v1.4.4: chat's working folder, empty and private."""
    d = os.path.join(config_dir(), "chat")
    os.makedirs(d, mode=0o700, exist_ok=True)
    return d


def _write_private(path, text):
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(text)
    os.chmod(tmp, 0o600)
    os.replace(tmp, path)


def load_config(create=False):
    d = config_dir()
    path = os.path.join(d, "config.json")
    cfg = {}
    try:
        with open(path, "r", encoding="utf-8") as f:
            cfg = json.load(f)
    except (OSError, ValueError):
        if not create:
            raise SystemExit("no relay config at %s; run: agentdeck_relay.py init" % path)
    changed = False
    if not isinstance(cfg.get("token"), str) or len(cfg["token"]) < 24:
        alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
        cfg["token"] = "".join(secrets.choice(alphabet) for _ in range(32))
        changed = True
    for key, default in (("port", 8788), ("claude", "~/.local/bin/claude")):
        if key not in cfg:
            cfg[key] = default
            changed = True
    if changed and create:
        os.makedirs(d, mode=0o700, exist_ok=True)
        _write_private(path, json.dumps(cfg, indent=2) + "\n")
    return cfg


def load_env_file():
    """KEY=VALUE lines (optional 'export ', optional quotes); comments ignored."""
    env = {}
    try:
        with open(os.path.join(config_dir(), "env"), "r", encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                if line.startswith("export "):
                    line = line[7:].strip()
                key, sep, value = line.partition("=")
                if not sep or not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", key):
                    continue
                value = value.strip()
                if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
                    value = value[1:-1]
                env[key] = value
    except OSError:
        pass
    return env


class State:
    """Conversations created by this relay (only these may be resumed)."""

    def __init__(self):
        self.path = os.path.join(config_dir(), "state.json")
        self.lock = threading.Lock()
        try:
            with open(self.path, "r", encoding="utf-8") as f:
                self.conversations = [c for c in json.load(f).get("conversations", []) if UUID_RE.match(str(c))]
        except (OSError, ValueError, AttributeError):
            self.conversations = []

    def known(self, conv):
        with self.lock:
            return conv in self.conversations

    def add(self, conv):
        with self.lock:
            if conv in self.conversations:
                return
            self.conversations = (self.conversations + [conv])[-MAX_CONVERSATIONS:]
            try:
                os.makedirs(os.path.dirname(self.path), mode=0o700, exist_ok=True)
                _write_private(self.path, json.dumps({"conversations": self.conversations}))
            except OSError:
                pass


class RateLimiter:
    def __init__(self):
        self.lock = threading.Lock()
        self.fails = {}       # client -> [timestamps]
        self.global_fails = []

    def _prune(self, now):
        cutoff = now - FAIL_WINDOW_S
        self.global_fails = [t for t in self.global_fails if t > cutoff]
        for k in list(self.fails):
            self.fails[k] = [t for t in self.fails[k] if t > cutoff]
            if not self.fails[k]:
                del self.fails[k]

    def blocked(self, client, now=None):
        now = time.monotonic() if now is None else now
        with self.lock:
            self._prune(now)
            return len(self.global_fails) >= GLOBAL_FAIL_LIMIT or len(self.fails.get(client, [])) >= FAIL_LIMIT

    def failure(self, client, now=None):
        now = time.monotonic() if now is None else now
        with self.lock:
            self.fails.setdefault(client, []).append(now)
            self.global_fails.append(now)


class TokenBudget:
    """v1.4.4 (SEC-4): at most `limit` approvals a minute per token, so one
    hook can't flood the device."""
    def __init__(self, limit=APPROVALS_PER_MIN, window_s=60):
        self.limit, self.window_s = limit, window_s
        self.lock = threading.Lock()
        self.seen = {}

    def take(self, key, now=None):
        now = time.monotonic() if now is None else now
        with self.lock:
            q = [t for t in self.seen.get(key, []) if t > now - self.window_s]
            if len(q) >= self.limit:
                self.seen[key] = q
                return False
            q.append(now)
            self.seen[key] = q
            return True


def tool_detail(name, inp):
    """Short description of a tool call for the device's transcript."""
    if not isinstance(inp, dict):
        return ""
    for key in ("file_path", "pattern", "query", "url", "command", "path"):
        v = inp.get(key)
        if isinstance(v, str) and v:
            home = os.path.expanduser("~")
            if v.startswith(home):
                v = "~" + v[len(home):]
            return v[:120]
    return ""


def translate(event):
    """Map one claude stream-json event to zero or more relay lines."""
    if not isinstance(event, dict):
        return []
    t = event.get("type")
    if event.get("parent_tool_use_id"):  # inside a subagent: keep the device transcript top-level
        return []
    if t == "stream_event":
        ev = event.get("event") or {}
        if ev.get("type") == "content_block_delta":
            delta = ev.get("delta") or {}
            if delta.get("type") == "text_delta" and delta.get("text"):
                return [{"type": "text", "text": delta["text"]}]
        return []
    if t == "assistant":
        out = []
        for block in (event.get("message") or {}).get("content") or []:
            if isinstance(block, dict) and block.get("type") == "tool_use":
                name = str(block.get("name") or "tool")
                out.append({"type": "tool", "name": name, "detail": tool_detail(name, block.get("input"))})
        return out
    if t == "result":
        if event.get("subtype") == "success" and not event.get("is_error"):
            return [{"type": "done"}]
        msg = event.get("result") or event.get("subtype") or "claude reported an error"
        return [{"type": "error", "message": str(msg)[:300]}]
    return []


def _new_token():
    alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
    return "".join(secrets.choice(alphabet) for _ in range(32))


def save_config(cfg):
    d = config_dir()
    os.makedirs(d, mode=0o700, exist_ok=True)
    _write_private(os.path.join(d, "config.json"), json.dumps(cfg, indent=2) + "\n")


class Relay:
    def __init__(self, cfg):
        self.cfg = cfg
        self.state = State()
        self.limiter = RateLimiter()
        self.budget = TokenBudget()
        self.cfg_mtime = self._cfg_mtime()
        self.cfg_checked = time.monotonic()
        self.busy = threading.Lock()
        self.holds_lock = threading.Lock()
        self.holds = {}     # (role, name) -> open long-polls + streams (N-11)
        self.hub = agentdeck_hub.Hub(usage_path=os.path.join(config_dir(), "usage.json"))
        # Tasks' own hook reports to this hub with a token that lives only in
        # memory (and the task hook config file, mode 600).
        self.internal_hook_token = _new_token()
        self.tasks = agentdeck_tasks.Tasks(
            cfg, self.claude_path, lambda: dict(os.environ, **load_env_file()),
            os.path.join(config_dir(), "task-hook.json"),
            on_finish=lambda t: self.hub.post_event(agentdeck_tasks.finish_event(t, socket.gethostname())),
            on_usage=self.usage_seen)

        self.runners = agentdeck_runners.Runners(socket.gethostname(), self.tasks, self.hub.post_event,
                                                 allowed_models=self.models)

        def tick():
            while True:
                time.sleep(5)
                self.runners.tick()
        threading.Thread(target=tick, daemon=True).start()

    def set_hub_url(self, url):
        self.tasks.write_hook_config(url, self.internal_hook_token)

    @staticmethod
    def _cfg_mtime():
        try:
            return os.stat(os.path.join(config_dir(), "config.json")).st_mtime
        except OSError:
            return None

    def reload_tokens(self):
        """v1.4.4 (SEC-4): pick up added or revoked tokens (and, v1.5, models
        and projects) without a restart. Checks the config file's mtime at
        most once a second."""
        now = time.monotonic()
        if now - self.cfg_checked < 1.0:
            return
        self.cfg_checked = now
        m = self._cfg_mtime()
        if m is None or m == self.cfg_mtime:
            return
        self.cfg_mtime = m
        try:
            fresh = load_config()
        except Exception:
            return
        for k in ("token", "hooks", "runners", "models", "projects", "project_roots"):
            if k in fresh:
                self.cfg[k] = fresh[k]
            else:
                self.cfg.pop(k, None)

    def identify(self, header):
        """(role, name) for an Authorization header: role is 'device', 'hook',
        'runner' or None; name is the hook or runner token's name (None for
        the device and the tasks' internal token). Every token is compared
        (constant time) so timing doesn't reveal which kind matched."""
        self.reload_tokens()
        given = (header or "").encode()
        found, name = None, None
        if hmac.compare_digest(given, ("Bearer " + self.cfg["token"]).encode()):
            found = "device"
        hooks = self.cfg.get("hooks")
        named = list(hooks.items()) if isinstance(hooks, dict) else []
        for hname, tok in named + [(None, self.internal_hook_token)]:
            if isinstance(tok, str) and len(tok) >= 24 and \
                    hmac.compare_digest(given, ("Bearer " + tok).encode()) and not found:
                found, name = "hook", hname
        runners = self.cfg.get("runners")
        for rname, tok in (runners.items() if isinstance(runners, dict) else []):
            if isinstance(tok, str) and len(tok) >= 24 and \
                    hmac.compare_digest(given, ("Bearer " + tok).encode()) and not found:
                found, name = "runner", rname
        return found, name

    def role(self, header):
        return self.identify(header)[0]

    def stop_when_revoked(self, header, role, name):
        """v1.5 (N-6): a stop() for a stream opened with `header`: true once
        that header no longer identifies as (role, name), e.g. after the token
        was revoked or rotated in config.json. Re-checks every TOKEN_RECHECK_S."""
        state = {"at": time.monotonic(), "stop": False}

        def stop():
            if not state["stop"] and time.monotonic() - state["at"] >= TOKEN_RECHECK_S:
                state["at"] = time.monotonic()
                state["stop"] = self.identify(header) != (role, name)
            return state["stop"]
        return stop

    def hold(self, key):
        """v1.5 (N-11): take one of a token's MAX_HOLDS_PER_TOKEN long-poll or
        stream places. False when it has none left. Release with unhold()."""
        with self.holds_lock:
            n = self.holds.get(key, 0)
            if n >= MAX_HOLDS_PER_TOKEN:
                return False
            self.holds[key] = n + 1
            return True

    def unhold(self, key):
        with self.holds_lock:
            n = self.holds.get(key, 0) - 1
            if n > 0:
                self.holds[key] = n
            else:
                self.holds.pop(key, None)

    def claude_path(self):
        p = os.path.expanduser(self.cfg.get("claude") or "")
        if p and os.path.exists(p):
            return p
        return shutil.which("claude") or p

    def usage_seen(self, limits):
        """v1.4.2: plan limits seen in a claude -p run (chat or task) refresh
        the device's usage ring."""
        self.hub.put_usage({"rate_limits": limits}, socket.gethostname(), merge=True)

    def models(self):
        m = self.cfg.get("models")
        return [x for x in m if isinstance(x, str) and agentdeck_tasks.MODEL_RE.match(x)] \
            if isinstance(m, list) else list(DEFAULT_MODELS)

    def check_model(self, model):
        """(ok, model or None) for a request's "model": empty means the CLI default."""
        if model in (None, ""):
            return True, None
        return (isinstance(model, str) and model in self.models()), model

    def command(self, message, conversation, new, model=None):
        # --tools limits what exists; --allowedTools pre-approves it under
        # dontAsk. No settings files or MCP servers are loaded (audit SEC-3).
        args = [self.claude_path(), "-p", "--output-format", "stream-json", "--verbose",
                "--include-partial-messages", "--tools", CHAT_TOOLS,
                "--allowedTools", CHAT_TOOLS, "--permission-mode", "dontAsk",
                "--setting-sources", "", "--strict-mcp-config",
                "--append-system-prompt", SYSTEM_PROMPT]
        args += ["--session-id", conversation] if new else ["--resume", conversation]
        if model:
            args += ["--model", model]
        # "--" so a message starting with "-" can never be parsed as an option.
        args += ["--", message]
        return args


    def forward_audio(self, pcm, content_type):
        """POST the PCM to the local STT service. Returns (status, json)."""
        url = self.cfg.get("stt_url") or STT_URL
        req = urllib.request.Request(url, data=pcm, method="POST", headers={
            "Content-Type": content_type or "audio/L16;rate=%d" % AUDIO_RATE})
        try:
            with urllib.request.urlopen(req, timeout=STT_TIMEOUT_S) as resp:
                body = json.loads(resp.read(64 * 1024))
        except urllib.error.HTTPError as e:
            if 400 <= e.code < 500:  # the STT service rejected the audio: pass it on
                try:
                    msg = json.loads(e.read(4096)).get("error")
                except (ValueError, AttributeError, OSError):
                    msg = None
                return e.code, {"error": msg or "speech service rejected the audio"}
            return 502, {"error": "speech service error"}
        except (urllib.error.URLError, ConnectionError) as e:
            reason = getattr(e, "reason", e)
            if isinstance(reason, TimeoutError) or "timed out" in str(reason):
                return 504, {"error": "Speech service timed out"}
            return 503, {"error": STT_DOWN_MESSAGE}
        except TimeoutError:
            return 504, {"error": "Speech service timed out"}
        except (ValueError, OSError):
            return 502, {"error": "speech service error"}
        text = body.get("text") if isinstance(body, dict) else None
        if not isinstance(text, str):
            return 502, {"error": "speech service error"}
        return 200, {"text": text}


def make_handler(relay):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.0"  # no chunked encoding: the device reads until close
        server_version = "agentdeck-relay/" + VERSION
        # P-3: socket reads (request line, headers, body) give up after this,
        # so a client that sends a header and stalls can't pin a thread.
        # Streams and long-polls only write while they wait, so they're unaffected.
        timeout = SOCKET_TIMEOUT_S

        def setup(self):
            super().setup()
            # v1.5 (N-11): the per-read timeout above never fires for a client
            # that trickles a byte every few seconds, so the whole request
            # (line, headers, body) must also arrive within REQUEST_DEADLINE_S.
            # Past it, reads see end-of-file and the request is dropped.
            self.deadline_hit = False
            self.reading = threading.Timer(REQUEST_DEADLINE_S, self._deadline)
            self.reading.daemon = True
            self.reading.start()

        def _deadline(self):
            self.deadline_hit = True
            try:
                self.connection.shutdown(socket.SHUT_RD)
            except OSError:
                pass

        def reading_done(self):
            """The request has been read: the deadline no longer applies."""
            self.reading.cancel()

        def finish(self):
            self.reading.cancel()
            super().finish()

        def parse_request(self):
            if not super().parse_request():
                return False
            if self.deadline_hit:
                self.close_connection = True
                return False          # too slow: drop it without an answer
            reserved = getattr(self.server, "is_reserved", None)
            if reserved and reserved(self.request) and \
                    relay.identify(self.headers.get("Authorization"))[0] != "device":
                # v1.5 (N-11): this connection took one of the device's slots.
                self.reading_done()
                self.send_json(503)
                self.close_connection = True
                return False
            return True

        def send_response(self, code, message=None):
            self.reading_done()
            super().send_response(code, message)

        def held(self, run):
            """v1.5 (N-11): run a long-poll or stream in one of the token's
            places; 429 if it has none left. The device token isn't capped (it
            has its own reserved slots, and a stale stream mustn't lock it out)."""
            self.reading_done()
            if self.role == "device":
                return run()
            key = (self.role, self.token_name)
            if not relay.hold(key):
                return self.send_json(429, {"error": "too many open requests for this token"})
            try:
                return run()
            finally:
                relay.unhold(key)

        def stop_when_revoked(self):
            return relay.stop_when_revoked(self.headers.get("Authorization"), self.role, self.token_name)

        def owner(self):
            """v1.5 (N-12): whose approvals this token may see (ANY for the device)."""
            return agentdeck_hub.ANY if self.role == "device" else (self.role, self.token_name)

        def log_message(self, fmt, *args):  # never log message content, only request lines
            sys.stderr.write("%s %s\n" % (self.client_key(), fmt % args))

        def client_key(self):
            # v1.4.4 (SEC-5): the right-most entry is the one the proxy (Funnel)
            # added; anything left of it came from the client and can be forged.
            fwd = self.headers.get("X-Forwarded-For") if hasattr(self, "headers") and self.headers else None
            return (fwd.split(",")[-1].strip() if fwd else None) or self.client_address[0]

        def send_json(self, code, obj=None):
            data = b"" if obj is None else (json.dumps(obj) + "\n").encode()
            self.send_response(code)
            if obj is not None:
                self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)

        def authorized(self, roles=("device",)):
            """True if the token has one of `roles`; otherwise answers 401/429."""
            client = self.client_key()
            role, name = relay.identify(self.headers.get("Authorization"))
            self.role = role
            self.runner_name = name if role == "runner" else None
            self.token_name = name
            if role is not None and role in roles:
                return True        # SEC-5: a valid token is never locked out
            if relay.limiter.blocked(client):
                self.send_json(429)
                return False
            relay.limiter.failure(client)
            self.send_json(401)
            return False

        def read_json(self, limit=MAX_BODY_BYTES):
            """Body as JSON, or None after answering 400/413."""
            try:
                length = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                length = -1
            if length <= 0:
                self.send_json(400, {"error": "empty body"})
                return None
            if length > limit:
                self.send_json(413, {"error": "body too large"})
                return None
            raw = self.rfile.read(length)
            self.reading_done()
            if self.deadline_hit:
                self.close_connection = True
                return None
            try:
                return json.loads(raw)
            except (ValueError, RecursionError):
                self.send_json(400, {"error": "malformed JSON"})
                return None

        def approval_id(self, suffix=""):
            rest = self.path.split("?")[0][len("/api/v1/approvals/"):]
            if suffix:
                if not rest.endswith(suffix):
                    return None
                rest = rest[:-len(suffix)]
            return rest if re.match(r"^[0-9a-f]{32}$", rest) else None

        def do_GET(self):
            path, _, query = self.path.partition("?")
            if path == "/v1/health":
                return self.send_json(200, {"ok": True, "version": VERSION})
            if path in ("/v1/projects", "/v1/tasks", "/v1/runners", "/v1/models"):
                if not self.authorized(("device",)):
                    return
                if path == "/v1/models":
                    return self.send_json(200, {"models": relay.models()})
                if path == "/v1/projects":   # 1.2.x firmware: this machine only
                    return self.send_json(200, {"projects": sorted(relay.tasks.projects())})
                if path == "/v1/runners":
                    return self.send_json(*relay.runners.list_runners())
                return self.send_json(*relay.runners.list())
            m = re.match(r"^/v1/tasks/([0-9a-f-]{36})/reply$", path)
            if m:   # v1.4.2: page through a finished task's full reply
                if not self.authorized(("device",)):
                    return
                o = re.search(r"(?:^|&)offset=(\d{1,7})(?:&|$)", query)
                return self.send_json(*relay.runners.reply(m.group(1), int(o.group(1)) if o else 0))
            if path == "/api/v1/runner/stream":
                if self.authorized(("runner",)):
                    stop = self.stop_when_revoked()   # N-6: a revoked runner is cut off
                    self.held(lambda: self.ndjson(lambda w: relay.runners.stream(self.runner_name, w, stop=stop)))
                return
            if path == "/api/v1/health":
                h = {"ok": True, "version": VERSION, "hub": True}
                if relay.identify(self.headers.get("Authorization"))[0]:   # SEC-8: token holders only
                    h["devices"] = relay.hub.devices
                return self.send_json(200, h)
            if path == "/api/v1/sessions":
                if self.authorized(("hook", "runner", "device")):
                    # N-12: a machine's token sees only that machine's sessions.
                    host = agentdeck_hub.ANY if self.role == "device" else \
                        (self.token_name or socket.gethostname())[:agentdeck_hub.LIMITS["host"]]
                    self.send_json(*relay.hub.sessions(host))
                return
            if path == "/api/v1/device-health":
                if self.authorized(("hook", "runner", "device")):
                    self.send_json(*relay.hub.get_health())
                return
            if path == "/api/v1/stream":
                if self.authorized(("device",)):
                    self.hub_stream()
                return
            if path.startswith("/api/v1/approvals/"):
                if not self.authorized(("hook", "runner", "device")):
                    return
                aid = self.approval_id()
                if not aid:
                    return self.send_json(404, {"error": "no such approval"})
                m = re.search(r"(?:^|&)wait=(\d+)", query)
                wait = int(m.group(1)) if m else 0
                if wait <= 0:
                    return self.send_json(*relay.hub.get_approval(aid, 0, self.owner()))
                return self.held(lambda: self.send_json(*relay.hub.get_approval(aid, wait, self.owner())))
            self.send_json(404, {"error": "not found"})

        def do_DELETE(self):
            if self.path.startswith("/v1/tasks/"):
                if not self.authorized(("device",)):
                    return
                return self.send_json(*relay.runners.stop(self.path.split("?")[0][len("/v1/tasks/"):]))
            if not self.path.startswith("/api/v1/approvals/"):
                return self.send_json(404, {"error": "not found"})
            if not self.authorized(("hook", "runner", "device")):
                return
            aid = self.approval_id()
            if not aid:
                return self.send_json(404, {"error": "no such approval"})
            self.send_json(*relay.hub.cancel_approval(aid, self.owner()))

        def hub_post(self, path):
            if path == "/api/v1/runner/hello" or path.startswith("/api/v1/runner/tasks/"):
                if not self.authorized(("runner",)):
                    return
                body = self.read_json(MAX_BODY_BYTES if path == "/api/v1/runner/hello" else MAX_REPORT_BYTES)
                if body is None:
                    return
                if path == "/api/v1/runner/hello":
                    return self.send_json(*relay.runners.hello(self.runner_name, body))
                return self.send_json(*relay.runners.report(
                    self.runner_name, path[len("/api/v1/runner/tasks/"):], body))
            if path == "/api/v1/device-health":
                if not self.authorized(("device",)):
                    return
                body = self.read_json()
                if body is not None:
                    self.send_json(*relay.hub.put_health(body))
                return
            if path == "/api/v1/device-alive":   # v1.5.1: presence heartbeat
                if not self.authorized(("device",)):
                    return
                if self.read_json() is not None:
                    self.send_json(*relay.hub.device_alive())
                return
            if path.endswith("/decision"):
                if not self.authorized(("device",)):
                    return
                aid = self.approval_id("/decision")
                if not aid:
                    return self.send_json(404, {"error": "no such approval"})
                body = self.read_json()
                if body is not None:
                    self.send_json(*relay.hub.decide(aid, body))
                return
            if not self.authorized(("hook", "runner", "device")):
                return
            body = self.read_json()
            if body is None:
                return
            # v1.4.4 (SEC-4): a named hook or runner token is that machine; it
            # can't put another machine's name on its cards.
            if isinstance(body, dict) and self.role in ("hook", "runner") and self.token_name:
                body["host"] = self.token_name
            if path == "/api/v1/usage":
                return self.send_json(*relay.hub.put_usage(body, self.runner_name))
            if path == "/api/v1/events":
                return self.send_json(*relay.hub.post_event(body))
            if path == "/api/v1/approvals":
                if self.role != "device" and not relay.budget.take((self.role, self.token_name)):
                    return self.send_json(429, {"error": "too many approvals"})
                return self.send_json(*relay.hub.create_approval(body, owner=(self.role, self.token_name)))
            self.send_json(404, {"error": "not found"})

        def ndjson(self, run):
            self.send_response(200)
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                run(self.write_line)
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass  # the device or runner went away; it reconnects

        def hub_stream(self):
            stop = self.stop_when_revoked()   # N-6: a rotated device token ends the stream
            self.held(lambda: self.ndjson(lambda w: relay.hub.stream(w, stop=stop)))

        def do_POST(self):
            path = self.path.split("?")[0]
            if path.startswith("/api/v1/"):
                return self.hub_post(path)
            if path == "/v1/tasks":
                if not self.authorized(("device",)):
                    return
                body = self.read_json()
                if body is not None:
                    self.send_json(*relay.runners.start(body))
                return
            if path == "/v1/transcribe":
                return self.transcribe()
            if path != "/v1/chat":
                return self.send_json(404, {"error": "not found"})
            if not self.authorized():
                return
            try:
                length = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                length = -1
            if length <= 0:
                return self.send_json(400, {"error": "empty body"})
            if length > MAX_BODY_BYTES:
                return self.send_json(413, {"error": "body too large"})
            raw = self.rfile.read(length)
            self.reading_done()
            if self.deadline_hit:
                self.close_connection = True
                return
            try:
                body = json.loads(raw)
            except (ValueError, RecursionError):
                return self.send_json(400, {"error": "malformed JSON"})
            if not isinstance(body, dict):
                return self.send_json(400, {"error": "malformed JSON"})
            message = body.get("message")
            if not isinstance(message, str) or not message.strip():
                return self.send_json(400, {"error": "message required"})
            if len(message) > MAX_MESSAGE_CHARS:
                return self.send_json(413, {"error": "message too long"})
            ok, model = relay.check_model(body.get("model"))
            if not ok:
                return self.send_json(400, {"error": "that model isn't allowed"})
            conv = body.get("conversation")
            new = conv is None
            if new:
                conv = str(uuid.uuid4())
            elif not isinstance(conv, str) or not UUID_RE.match(conv) or not relay.state.known(conv):
                return self.send_json(404, {"error": "unknown conversation"})
            if not relay.busy.acquire(blocking=False):
                return self.send_json(409, {"error": "busy"})
            try:
                self.stream(message, conv, new, model)
            finally:
                relay.busy.release()

        def transcribe(self):
            if not self.authorized():
                return
            try:
                length = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                length = -1
            ctype = (self.headers.get("Content-Type") or "").split(";")[0].strip().lower()
            if ctype not in ("audio/l16", "audio/x-ima-adpcm"):
                return self.send_json(415, {"error": "expected audio/L16 or audio/x-ima-adpcm, rate=16000"})
            adpcm = ctype == "audio/x-ima-adpcm"
            if length > (MAX_ADPCM_BYTES if adpcm else MAX_AUDIO_BYTES):
                return self.send_json(413, {"error": "audio longer than %d s" % MAX_AUDIO_SECONDS})
            if length < 2:
                return self.send_json(400, {"error": "empty audio"})
            pcm = self.rfile.read(length)   # held in memory only, never written to disk
            self.reading_done()
            if self.deadline_hit:
                self.close_connection = True
                return
            if len(pcm) != length:
                return self.send_json(400, {"error": "short body"})
            if adpcm:
                try:
                    pcm = ima_adpcm_decode(pcm)[:MAX_AUDIO_BYTES]  # drop last-block padding past 30 s
                except ValueError as e:
                    return self.send_json(400, {"error": str(e)})
            if not relay.busy.acquire(blocking=False):
                return self.send_json(409, {"error": "busy"})
            try:
                code, obj = relay.forward_audio(pcm, "audio/L16;rate=%d" % AUDIO_RATE)
            finally:
                relay.busy.release()
            self.send_json(code, obj)

        def write_line(self, obj):
            self.wfile.write((json.dumps(obj) + "\n").encode())
            self.wfile.flush()

        def stream(self, message, conv, new, model=None):
            env = dict(os.environ)
            env.update(load_env_file())
            env["AGENTDECK_DISABLE"] = "1"  # keep device chats out of the device's session list
            cwd = chat_dir()   # an empty folder, not ~ (audit SEC-3); "cwd" in config is ignored
            try:
                proc = subprocess.Popen(relay.command(message, conv, new, model), cwd=cwd, env=env,
                                        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, start_new_session=True)
            except OSError as e:
                return self.send_json(500, {"error": "can't start claude: %s" % e})
            if new:
                relay.state.add(conv)

            lines = queue.Queue()

            def pump(stream, tag):
                for raw in iter(stream.readline, b""):
                    lines.put((tag, raw))
                lines.put((tag, None))

            stderr_tail = []
            threading.Thread(target=pump, args=(proc.stdout, "out"), daemon=True).start()
            threading.Thread(target=pump, args=(proc.stderr, "err"), daemon=True).start()

            def kill():
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                except OSError:
                    pass
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except OSError:
                        pass

            finished = False
            try:
                self.send_response(200)
                self.send_header("Content-Type", "application/x-ndjson")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "close")
                self.end_headers()
                self.write_line({"type": "start", "conversation": conv})
                deadline = time.monotonic() + REPLY_TIMEOUT_S
                last_write = time.monotonic()
                open_streams = 2
                while open_streams:
                    if time.monotonic() > deadline:
                        self.write_line({"type": "error", "message": "The reply took too long and was stopped."})
                        finished = True
                        break
                    try:
                        tag, raw = lines.get(timeout=1)
                    except queue.Empty:
                        if time.monotonic() - last_write > PING_EVERY_S:
                            self.write_line({"type": "ping"})  # also detects a gone client
                            last_write = time.monotonic()
                        continue
                    if raw is None:
                        open_streams -= 1
                        continue
                    if tag == "err":
                        stderr_tail = (stderr_tail + [raw.decode(errors="replace").strip()])[-5:]
                        continue
                    try:
                        event = json.loads(raw)
                    except (ValueError, RecursionError):
                        continue
                    limits = agentdeck_tasks.usage_from_rate_event(event)
                    if limits:
                        relay.usage_seen(limits)
                    for out in translate(event):
                        self.write_line(out)
                        last_write = time.monotonic()
                        if out["type"] in ("done", "error"):
                            finished = True
                if not finished:
                    proc.wait(timeout=5)
                    tail = " ".join(s for s in stderr_tail if s)[:300]
                    self.write_line({"type": "error", "message": tail or "claude exited without an answer"})
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass  # the device went away (or pressed stop)
            finally:
                if proc.poll() is None:
                    kill()

    return Handler


class BoundedServer(ThreadingHTTPServer):
    """P-3: at most MAX_HANDLERS connections at once; the rest get a quick 503
    and are closed, so a flood can't exhaust the server's threads or memory.
    v1.5 (N-11): the last `reserved` slots are only for the device token. A
    connection that lands in one is answered 503 once its headers show
    another token (the handler checks is_reserved)."""
    daemon_threads = True

    def __init__(self, addr, handler, max_handlers=None, reserved=None):
        total = max_handlers or MAX_HANDLERS
        reserved = DEVICE_RESERVED_SLOTS if reserved is None else reserved
        reserved = max(0, min(reserved, total - 1))
        self.slots = threading.BoundedSemaphore(total - reserved)
        self.device_slots = threading.BoundedSemaphore(reserved) if reserved else None
        self.reserved_lock = threading.Lock()
        self.reserved = set()     # id() of requests holding a device slot
        super().__init__(addr, handler)

    def is_reserved(self, request):
        with self.reserved_lock:
            return id(request) in self.reserved

    def _release(self, request):
        with self.reserved_lock:
            dev = id(request) in self.reserved
            self.reserved.discard(id(request))
        (self.device_slots if dev else self.slots).release()

    def process_request(self, request, client_address):
        if not self.slots.acquire(blocking=False):
            if self.device_slots is None or not self.device_slots.acquire(blocking=False):
                try:
                    request.sendall(b"HTTP/1.0 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                except OSError:
                    pass
                self.shutdown_request(request)
                return
            with self.reserved_lock:
                self.reserved.add(id(request))
        try:
            super().process_request(request, client_address)
        except Exception:
            self._release(request)
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._release(request)


def serve(cfg):
    relay = Relay(cfg)
    server = BoundedServer(("127.0.0.1", int(cfg.get("port", 8788))), make_handler(relay))
    relay.set_hub_url("http://127.0.0.1:%d" % server.server_address[1])
    sys.stderr.write("agentdeck-relay %s listening on 127.0.0.1:%s\n" % (VERSION, server.server_address[1]))
    check_claude_version(relay.claude_path(), lambda m: sys.stderr.write(m + "\n"))   # N-19: warn only
    server.serve_forever()


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    cmd = argv[0] if argv else "serve"
    if cmd == "init":
        cfg = load_config(create=True)
        print("relay config: %s (port %s)" % (os.path.join(config_dir(), "config.json"), cfg["port"]))
        return 0
    if cmd == "token":
        print(load_config()["token"])
        return 0
    if cmd in ("add-runner", "revoke-runner", "list-runners"):
        cfg = load_config()
        runners = cfg.get("runners") if isinstance(cfg.get("runners"), dict) else {}
        if cmd == "list-runners":
            for name in sorted(runners):
                print(name)
            return 0
        if len(argv) != 2 or not re.match(r"^[A-Za-z0-9._-]{1,32}$", argv[1]):
            print("usage: agentdeck_relay.py %s NAME   (the computer's name, e.g. its hostname)" % cmd)
            return 2
        if cmd == "add-runner":
            runners[argv[1]] = _new_token()
            cfg["runners"] = runners
            save_config(cfg)
            print(runners[argv[1]])
            sys.stderr.write("runner token for %r saved; the relay picks it up within a second\n" % argv[1])
        else:
            if runners.pop(argv[1], None) is None:
                print("no runner named %r" % argv[1])
                return 1
            cfg["runners"] = runners
            save_config(cfg)
            sys.stderr.write("revoked %r; its open connections close within %d s\n" % (argv[1], TOKEN_RECHECK_S + 1))
        return 0
    if cmd in ("add-hook", "revoke-hook"):
        if len(argv) != 2 or not re.match(r"^[A-Za-z0-9._-]{1,32}$", argv[1]):
            print("usage: agentdeck_relay.py %s NAME   (letters, digits, . _ -)" % cmd)
            return 2
        cfg = load_config()
        hooks = cfg.get("hooks") if isinstance(cfg.get("hooks"), dict) else {}
        if cmd == "add-hook":
            hooks[argv[1]] = _new_token()
            cfg["hooks"] = hooks
            save_config(cfg)
            print(hooks[argv[1]])
            sys.stderr.write("hook token for %r saved; the relay picks it up within a second\n" % argv[1])
        else:
            if hooks.pop(argv[1], None) is None:
                print("no hook named %r" % argv[1])
                return 1
            cfg["hooks"] = hooks
            save_config(cfg)
            sys.stderr.write("revoked %r; the relay stops accepting it within a second\n" % argv[1])
        return 0
    if cmd == "set-models":
        names = [m.strip() for m in (argv[1] if len(argv) == 2 else "").split(",") if m.strip()]
        if not names or not all(agentdeck_tasks.MODEL_RE.match(m) for m in names):
            print("usage: agentdeck_relay.py set-models sonnet,haiku,opus   (aliases or full model ids)")
            return 2
        cfg = load_config()
        cfg["models"] = names
        save_config(cfg)
        print("models the device may pick: %s" % ", ".join(names))
        return 0
    if cmd == "add-project":
        if len(argv) != 3 or not agentdeck_tasks.NAME_RE.match(argv[1]):
            print("usage: agentdeck_relay.py add-project NAME PATH   (NAME: letters, digits, . _ -)")
            return 2
        path = os.path.realpath(os.path.expanduser(argv[2]))
        if not os.path.isdir(path):
            print("not a folder: %s" % path)
            return 1
        cfg = load_config()
        projects = cfg.get("projects") if isinstance(cfg.get("projects"), dict) else {}
        projects[argv[1]] = path
        cfg["projects"] = projects
        save_config(cfg)
        print("tasks may now run in %s as %r" % (path, argv[1]))
        return 0
    if cmd in ("add-area", "remove-area"):
        if len(argv) != 2:
            print("usage: agentdeck_relay.py %s PATH   (every folder inside PATH is a project)" % cmd)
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
            print("every folder in %s is now a project for tasks" % path)
        else:
            if path not in roots:
                print("not a project area: %s" % path)
                return 1
            roots.remove(path)
        cfg["project_roots"] = roots
        save_config(cfg)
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
        return 0
    if cmd == "list-hooks":
        hooks = load_config().get("hooks")
        for name in sorted(hooks if isinstance(hooks, dict) else {}):
            print(name)
        return 0
    if cmd == "serve":
        serve(load_config())
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
