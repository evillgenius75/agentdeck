#!/usr/bin/env python3
"""AgentDeck hook for Claude Code (PRD HI-1 to HI-3).

Claude Code runs this for each hook event with the event JSON on stdin:

  * Status events (SessionStart, UserPromptSubmit, PreToolUse, PostToolUse,
    PostToolUseFailure, Notification, Stop, StopFailure, SessionEnd) are sent
    fire-and-forget: 300 ms connect / 1 s total, always exit 0, no output.
  * PermissionRequest is bridged to the device: it shows the request and waits
    for a physical Y/N keypress. Allow/deny is printed as the hook decision.
    Anything else (timeout, device unreachable, cancelled, any error) prints
    nothing, so Claude Code shows its normal terminal prompt. This program
    never approves by default.

CLI use:  agentdeck_hook.py status --source backup --state working --text "Nightly backup"
          agentdeck_hook.py check

Config: ~/.agentdeck/config.json (or --config PATH; $AGENTDECK_CONFIG for the CLI), e.g.
  {"targets": [{"url": "http://agentdeck.local:8080", "token": "..."},
               {"url": "https://server.tailnet.ts.net", "token": "...", "kind": "hub"},
               {"url": "http://pizero.local:8080", "kind": "legacy"}],
   "approval_timeout_s": 60, "skip_tools": ["AskUserQuestion", "ExitPlanMode"]}
$AGENTDECK_URL and $AGENTDECK_TOKEN override the targets with a single device,
for the CLI only. v1.4.4 (audit SEC-9): when run as a hook, the AGENTDECK_URL /
TOKEN / CONFIG environment overrides are ignored, so a project's settings can't
point approvals at a server that answers "allow".

LAN signing (v1.4.4, audit S-3/SEC-1): requests to a device ("agentdeck"
targets) carry an HMAC of the request made with the token instead of the token
itself, and the hook accepts a decision only with the device's HMAC over
(approval id, decision, this poll's nonce, the create request's nonce). v1.5.0
(re-audit N-1): the 201 create reply is signed too, so nobody in between can
hand the hook the id of a different approval. An unsigned or wrongly signed
answer is no decision. Hub targets use Bearer over TLS.

Hub (v1.1): when a "hub" target is configured (the relay on your server; see
agentdeck_relay.py add-hook), events and approvals go only to the hub, which
passes them to the device wherever it is; "agentdeck" (LAN) targets are then
skipped so nothing shows twice. Hub status events are sent from a detached
child process, so a slow internet link never delays Claude Code.

Python 3.9+, standard library only.
"""
import argparse
import hashlib
import hmac
import http.client
import json
import os
import re
import signal
import socket
import ssl
import sys
import threading
import time
import urllib.parse

VERSION = "0.8.0"

STATUS_CONNECT_S = 0.3   # HI-2
STATUS_TOTAL_S = 1.0
APPROVAL_CONNECT_S = 1.0
POLL_WAIT_S = 25         # server-side long-poll length
DETAIL_MAX_BYTES = 1024  # HI-3.2 / NFR-8
SUMMARY_MAX_BYTES = 160  # the device's kSummaryLen - 1
MESSAGE_MAX_CHARS = 200
DEFAULT_APPROVAL_TIMEOUT_S = 60
MIN_APPROVAL_TIMEOUT_S = 5
APPROVAL_GRACE_S = 5     # keep polling a little past the device-side expiry
HUB_CONNECT_S = 4.0      # internet + TLS: slower than the LAN
HUB_STATUS_TOTAL_S = 8.0
DEFAULT_SKIP_TOOLS = ["AskUserQuestion", "ExitPlanMode"]  # their allow needs updatedInput

STATUS_EVENTS = {
    "SessionStart": "SessionStart",
    "UserPromptSubmit": "UserPromptSubmit",
    "PreToolUse": "PreToolUse",
    "PostToolUse": "PostToolUse",
    "PostToolUseFailure": "PostToolUse",  # sent with "error"
    "Notification": "Notification",
    "Stop": "Stop",
    "StopFailure": "Stop",                # sent with "error"
    "SessionEnd": "SessionEnd",
}

# Legacy (Pi Zero) targets only understand {"state","text","source"}.
LEGACY_STATE = {
    "SessionStart": "idle",
    "UserPromptSubmit": "working",
    "PreToolUse": "working",
    "PostToolUse": "working",
    "Notification": "waiting",
    "Stop": "done",
}


# ---------------------------------------------------------------- config ----

CONFIG_OVERRIDE = None   # --config PATH
PROJECT_OVERRIDE = None  # --project LABEL (v1.5.0: device tasks name their card; env no longer used)
HOST_OVERRIDE = None     # --host NAME
_ALLOW_ENV = True        # False while running as a hook (SEC-9)


def config_path():
    if CONFIG_OVERRIDE:
        return CONFIG_OVERRIDE
    env = os.environ.get("AGENTDECK_CONFIG") if _ALLOW_ENV else None
    return env or os.path.join(os.path.expanduser("~"), ".agentdeck", "config.json")


def load_config():
    cfg = {}
    try:
        with open(config_path(), "r", encoding="utf-8") as f:
            cfg = json.load(f)
    except (OSError, ValueError):
        cfg = {}
    if not isinstance(cfg, dict):
        cfg = {}
    targets = cfg.get("targets")
    if not isinstance(targets, list):
        targets = []
    env_url = os.environ.get("AGENTDECK_URL") if _ALLOW_ENV else None
    env_token = os.environ.get("AGENTDECK_TOKEN") if _ALLOW_ENV else None
    if env_url:
        targets = [{"url": env_url, "token": env_token or ""}]
    elif env_token and targets:
        targets = [dict(targets[0], token=env_token)] + targets[1:]
    cfg["targets"] = [t for t in targets if isinstance(t, dict) and t.get("url")]
    return cfg


def log_error(msg):
    """Best-effort error log next to the config; never raises."""
    try:
        path = os.path.join(os.path.dirname(config_path()), "hook.log")
        if os.path.exists(path) and os.path.getsize(path) > 256 * 1024:
            os.replace(path, path + ".1")
        fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o600)   # SEC-9: private
        with os.fdopen(fd, "a", encoding="utf-8") as f:
            f.write("%s %s\n" % (time.strftime("%Y-%m-%dT%H:%M:%S"), msg))
    except Exception:
        pass


# --------------------------------------------------------------- signing ----

def _hmac_hex(token, text):
    return hmac.new(token.encode("utf-8"), text.encode("utf-8"), hashlib.sha256).hexdigest()


def canonical_path(path):
    """v1.5.0 (re-audit N-9/N-15): what the device verifies: the URL-decoded
    path, plus "?" and the decoded query parameters joined by "&" in order."""
    raw, _, query = path.partition("?")
    out = urllib.parse.unquote(raw)
    params = urllib.parse.parse_qsl(query, keep_blank_values=True)
    if params:
        out += "?" + "&".join("%s=%s" % kv for kv in params)
    return out


def sign_request(token, method, path, body=b"", ts=None, nonce=None):
    """The LAN Authorization header (v1.4.4). `path` may carry a query string;
    it is signed in canonical form (v1.5.0).
    sig = HMAC-SHA256(token, METHOD\npath\nts\nnonce\nsha256hex(body)).
    Returns (header value, nonce)."""
    ts = int(time.time()) if ts is None else int(ts)
    nonce = nonce or os.urandom(8).hex()
    msg = "%s\n%s\n%d\n%s\n%s" % (method.upper(), canonical_path(path), ts, nonce,
                                    hashlib.sha256(body or b"").hexdigest())
    return "AgentDeck ts=%d,nonce=%s,sig=%s" % (ts, nonce, _hmac_hex(token, msg)), nonce


def decision_sig(token, approval_id, decision, nonce, create_nonce=""):
    """What the device puts in X-AgentDeck-Sig for an allow/deny answer:
    bound to this poll (`nonce`) and to the create request (`create_nonce`)."""
    return _hmac_hex(token, "decision\n%s\n%s\n%s\n%s" % (approval_id, decision, nonce, create_nonce or ""))


def verify_decision(token, approval_id, decision, nonce, sig, create_nonce=None):
    if not (token and nonce and create_nonce and isinstance(sig, str)):
        return False
    return hmac.compare_digest(decision_sig(token, approval_id, decision, nonce, create_nonce),
                               sig.strip().lower())


def created_sig(token, approval_id, create_nonce):
    """v1.5.0 (N-1): the device's X-AgentDeck-Sig on the 201 create reply."""
    return _hmac_hex(token, "created\n%s\n%s" % (approval_id, create_nonce))


def verify_created(token, approval_id, create_nonce, sig):
    if not (token and create_nonce and isinstance(sig, str)):
        return False
    return hmac.compare_digest(created_sig(token, approval_id, create_nonce), sig.strip().lower())


def signs(target):
    """Device (LAN) targets are signed; hubs use Bearer over TLS; legacy has no auth."""
    return target.get("kind", "agentdeck") == "agentdeck"


# ------------------------------------------------------------------ http ----

def request(target, method, path, body=None, connect_s=STATUS_CONNECT_S, total_s=STATUS_TOTAL_S, info=None):
    """One HTTP request. Returns (status, parsed_json_or_None). Raises on
    network errors or when total_s is exceeded. `info` (a dict) receives the
    request's "nonce" and the response's "sig" header for signed targets."""
    u = urllib.parse.urlsplit(target["url"])
    host = u.hostname or ""
    deadline = time.monotonic() + total_s
    if u.scheme == "https":
        conn = http.client.HTTPSConnection(host, u.port or 443, timeout=connect_s,
                                           context=ssl.create_default_context())
    else:
        conn = http.client.HTTPConnection(host, u.port or 80, timeout=connect_s)
    try:
        conn.connect()
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise socket.timeout("deadline")
        conn.sock.settimeout(remaining)
        headers = {"Connection": "close"}
        data = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        token = target.get("token")
        prefix = u.path.rstrip("/")
        nonce = None
        if token and signs(target):
            headers["Authorization"], nonce = sign_request(token, method, prefix + path, data or b"")
        elif token:
            headers["Authorization"] = "Bearer " + token
        conn.request(method, prefix + path, body=data, headers=headers)
        resp = conn.getresponse()
        if info is not None:
            info["nonce"] = nonce
            info["sig"] = resp.getheader("X-AgentDeck-Sig")
        raw = resp.read(64 * 1024)
        try:
            parsed = json.loads(raw) if raw else None
        except ValueError:
            parsed = None
        return resp.status, parsed
    finally:
        conn.close()


def run_parallel(fns, total_s):
    """Run callables on daemon threads; return after all finish or total_s."""
    threads = [threading.Thread(target=fn, daemon=True) for fn in fns]
    for t in threads:
        t.start()
    deadline = time.monotonic() + total_s
    for t in threads:
        t.join(max(0.0, deadline - time.monotonic()))


# --------------------------------------------------------------- helpers ----

def project_of(event):
    # v1.1 tasks: the relay names the card after the project, not the folder.
    override = PROJECT_OVERRIDE or (os.environ.get("AGENTDECK_PROJECT") if _ALLOW_ENV else None)
    if override:
        return override[:47]
    cwd = event.get("cwd") or ""
    return os.path.basename(cwd.rstrip("/\\")) or cwd or "unknown"


def host_name():
    # v1.3 runners: a task's card shows the runner's name (normally the hostname).
    override = HOST_OVERRIDE or (os.environ.get("AGENTDECK_HOST") if _ALLOW_ENV else None)
    if override:
        return override[:31]
    return socket.gethostname().split(".")[0]


def first_line(text, limit):
    if not isinstance(text, str):
        return None
    for line in text.strip().splitlines():
        line = line.strip()
        if line:
            return line[:limit]
    return None


_SECRET_PATTERNS = [
    # Authorization headers / bearer tokens.
    (re.compile(r"(?i)\b(bearer|basic|token)(\s+)[A-Za-z0-9._~+/=\-]{8,}"), r"\1\2***"),
    # URL credentials: scheme://user:password@host
    (re.compile(r"(://[^/\s:@]+:)[^@\s/]+@"), r"\1***@"),
    # KEY=value / key: value where the name looks secret.
    (re.compile(
        r"(?i)\b([A-Za-z0-9_\-]*(?:key|token|secret|passw(?:or)?d|pwd|auth|credential|session|cookie)[A-Za-z0-9_\-]*)"
        r"(\"?\s*[=:]\s*)(\"[^\"]*\"|'[^']*'|[^\s&,;\"']+)"), r"\1\2***"),
    # Well-known token formats.
    (re.compile(r"\b(sk-(?:ant-)?[A-Za-z0-9_\-]{10,}|gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}"
                r"|xox[abposr]-[A-Za-z0-9\-]{10,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z_\-]{30,})"), "***"),
    # Long opaque strings with letters and digits (likely keys).
    (re.compile(r"\b(?=[A-Za-z0-9_\-+/]*[0-9])(?=[A-Za-z0-9_\-+/]*[A-Za-z])[A-Za-z0-9_\-+/]{40,}={0,2}"), "***"),
]


# v1.5.0 (re-audit N-3): approval cards mask only unmistakable secrets, and
# only runs of token characters, so shell syntax ($(...), |, ;, spaces) can
# never be hidden behind "***". Every masked byte counts as hidden_bytes, so
# the device won't allow it and the terminal asks instead.
_TOK = r"[A-Za-z0-9._~+/=\-]"
_APPROVAL_PATTERNS = [   # the named group "s" is what gets masked
    re.compile(r"\b(?P<s>sk-(?:ant-)?[A-Za-z0-9_\-]{10,}|gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}"
               r"|xox[abposr]-[A-Za-z0-9\-]{10,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z_\-]{30,})"),
    re.compile(r"(?i)\b(?:bearer|basic) (?P<s>" + _TOK + "{16,})"),
    re.compile(r"://[A-Za-z0-9._~\-]+:(?P<s>[A-Za-z0-9._~+=\-]{4,})@"),
]


def mask_approval(text):
    """-> (masked text, bytes hidden). The narrow masker for approval cards."""
    if not isinstance(text, str):
        return text, 0
    hidden = 0
    for pat in _APPROVAL_PATTERNS:
        def repl(m):
            nonlocal hidden
            hidden += len(m.group("s").encode("utf-8"))
            whole, start = m.group(0), m.start("s") - m.start(0)
            return whole[:start] + "***" + whole[start + len(m.group("s")):]
        text = pat.sub(repl, text)
    return text, hidden


def mask_secrets(text):
    if not isinstance(text, str):
        return text
    for pat, repl in _SECRET_PATTERNS:
        text = pat.sub(repl, text)
    return text


def truncate_utf8(text, max_bytes):
    data = text.encode("utf-8")
    if len(data) <= max_bytes:
        return text
    cut = data[: max_bytes - 3].decode("utf-8", errors="ignore")
    return cut + "..."


def summarize(tool, tool_input):
    """HI-3.1: one line describing what the tool will do."""
    ti = tool_input if isinstance(tool_input, dict) else {}
    s = None
    if tool in ("Bash", "PowerShell", "Monitor"):
        s = ti.get("command")
    elif tool in ("Edit", "Write", "MultiEdit", "Read", "NotebookEdit"):
        s = ti.get("file_path") or ti.get("notebook_path")
    elif tool == "WebFetch":
        s = ti.get("url")
    elif tool == "WebSearch":
        s = ti.get("query")
    if not isinstance(s, str) or not s:
        first = next((v for v in ti.values() if isinstance(v, (str, int, float)) and str(v)), None)
        s = "%s: %s" % (tool, first) if first is not None else tool
    s = " ".join(str(s).split())  # one line
    s, _ = mask_approval(s)       # N-3: the detail's hidden_bytes covers what's masked
    # N-4: the device keeps 160 bytes, so clip by UTF-8 bytes, not characters.
    return truncate_utf8(s, SUMMARY_MAX_BYTES)


def build_detail(tool, tool_input):
    """HI-3.2: masked tool input, truncated to 1 KB."""
    return build_detail_full(tool, tool_input)[0]


def build_detail_full(tool, tool_input):
    """-> (detail, hidden_bytes): the shown text and how many bytes of the
    input it doesn't show, cut off or masked (v1.4.4 S-4, v1.5.0 N-3: the
    device won't allow something it can't show in full)."""
    ti = tool_input if isinstance(tool_input, dict) else {"input": tool_input}
    parts = []
    if tool in ("Bash", "PowerShell") and isinstance(ti.get("command"), str):
        parts.append(ti["command"])
        if ti.get("description"):
            parts.append("# " + str(ti["description"]))
    elif tool in ("Edit", "MultiEdit") and isinstance(ti.get("file_path"), str):
        parts.append(ti["file_path"])
        if isinstance(ti.get("old_string"), str):
            parts.append("- " + ti["old_string"])
            parts.append("+ " + str(ti.get("new_string", "")))
    elif tool == "Write" and isinstance(ti.get("file_path"), str):
        parts.append(ti["file_path"])
        parts.append(str(ti.get("content", "")))
    else:
        parts.append(json.dumps(ti, indent=1, ensure_ascii=False, default=str))
    full, masked = mask_approval("\n".join(parts))
    shown = truncate_utf8(full, DETAIL_MAX_BYTES)
    hidden = 0 if shown == full else len(full.encode("utf-8")) - len(shown[:-3].encode("utf-8"))
    return shown, hidden + masked


# --------------------------------------------------------- status events ----

def status_body(event):
    name = event.get("hook_event_name", "")
    body = {
        "session_id": str(event.get("session_id") or "unknown"),
        "project": project_of(event),
        "host": host_name(),
        "event": STATUS_EVENTS[name],
    }
    tool = event.get("tool_name")
    if isinstance(tool, str) and tool:
        body["tool"] = tool
    msg = None
    if name == "Notification":
        msg = event.get("message")
    elif name == "Stop":
        msg = first_line(event.get("last_assistant_message"), MESSAGE_MAX_CHARS)
    elif name == "PostToolUseFailure" and event.get("is_interrupt"):
        pass  # the user stopped it: not an error
    elif name in ("PostToolUseFailure", "StopFailure"):
        err = event.get("error") or event.get("error_message") or "failed"
        body["error"] = first_line(str(err), MESSAGE_MAX_CHARS) or "failed"
    elif name == "UserPromptSubmit":
        msg = first_line(event.get("prompt"), MESSAGE_MAX_CHARS)
    if isinstance(msg, str) and msg:
        body["message"] = mask_secrets(msg)[:MESSAGE_MAX_CHARS]
    return body


def hub_targets(cfg):
    return [t for t in cfg["targets"] if t.get("kind") == "hub" and t.get("token")]


def send_detached(fn):
    """Run fn in a detached child so the hook returns at once. The child drops
    stdin/stdout/stderr, so Claude Code never waits for it. Returns True if
    the work was handed off (False: run it here instead)."""
    if not hasattr(os, "fork"):
        return False
    try:
        pid = os.fork()
    except OSError:
        return False
    if pid:
        try:
            os.waitpid(pid, 0)  # the first child exits right after forking again
        except OSError:
            pass
        return True
    try:
        os.setsid()
        if os.fork():
            os._exit(0)
        devnull = os.open(os.devnull, os.O_RDWR)
        for fd in (0, 1, 2):
            os.dup2(devnull, fd)
        fn()
    except Exception:
        pass
    os._exit(0)


def send_status(cfg, event):
    name = event.get("hook_event_name", "")
    if name not in STATUS_EVENTS:
        return
    body = status_body(event)
    hubs = hub_targets(cfg)
    if hubs:
        # Detached sends can overtake each other; the hub drops an event older
        # than the last one it has for that session.
        hub_body = dict(body, ts=int(time.time() * 1000))

        def to_hubs():
            run_parallel([lambda t=t: _quiet(request, t, "POST", "/api/v1/events", hub_body,
                                             connect_s=HUB_CONNECT_S, total_s=HUB_STATUS_TOTAL_S)
                          for t in hubs], HUB_STATUS_TOTAL_S + 1)
        if not send_detached(to_hubs):
            to_hubs()
    fns = []
    for t in cfg["targets"]:
        if t.get("kind") == "hub" or (hubs and t.get("kind", "agentdeck") == "agentdeck"):
            continue  # the hub reaches the device; don't show it twice
        if t.get("kind") == "legacy":
            state = "error" if "error" in body else LEGACY_STATE.get(name)
            if not state:
                continue
            text = body.get("message") or body.get("tool") or name
            lb = {"source": body["project"], "state": state, "text": text}
            fns.append(lambda t=t, lb=lb: _quiet(request, t, "POST", "/status", lb))
        else:
            fns.append(lambda t=t: _quiet(request, t, "POST", "/api/v1/events", body))
    run_parallel(fns, STATUS_TOTAL_S)


def _quiet(fn, *args, **kwargs):
    try:
        return fn(*args, **kwargs)
    except Exception:
        return None


# ------------------------------------------------------- approval bridge ----

class Bridge:
    """Long-polls one approval. decide() returns "allow", "deny" or None."""

    def __init__(self, target, timeout_s):
        self.target = target
        self.timeout_s = timeout_s
        self.connect_s = HUB_CONNECT_S if target.get("kind") == "hub" else APPROVAL_CONNECT_S
        self.approval_id = None
        self.done = False
        self.message = None  # v1.1: optional deny reason typed or spoken on the device

    def cancel(self):
        """Best-effort DELETE (HI-3.6), e.g. when Claude Code kills the hook."""
        if self.approval_id and not self.done:
            self.done = True
            hub = self.target.get("kind") == "hub"
            _quiet(request, self.target, "DELETE", "/api/v1/approvals/" + self.approval_id,
                   connect_s=2.0 if hub else 0.5, total_s=3.0 if hub else 1.0)

    def decide(self, event):
        tool = str(event.get("tool_name") or "unknown")
        tool_input = event.get("tool_input")
        detail, hidden = build_detail_full(tool, tool_input)
        body = {
            "session_id": str(event.get("session_id") or "unknown"),
            "project": project_of(event),
            "host": host_name(),
            "tool": tool,
            "summary": summarize(tool, tool_input),
            "detail": detail,
            "timeout_s": self.timeout_s,
        }
        if hidden:
            body["hidden_bytes"] = hidden
        created = {}
        status, resp = request(self.target, "POST", "/api/v1/approvals", body,
                               connect_s=self.connect_s, total_s=self.connect_s + 3.0, info=created)
        if status != 201 or not isinstance(resp, dict) or not resp.get("id"):
            log_error("approval create failed: HTTP %s" % status)
            return None
        self.approval_id = str(resp["id"])
        create_nonce = created.get("nonce")
        if signs(self.target) and not verify_created(self.target.get("token"), self.approval_id,
                                                     create_nonce, created.get("sig")):
            log_error("unsigned or forged create reply for %s: ignored" % self.approval_id)
            self.cancel()
            return None   # N-1: the id may belong to another request
        deadline = time.monotonic() + self.timeout_s + APPROVAL_GRACE_S
        failures = 0
        while time.monotonic() < deadline:
            wait = int(max(1, min(POLL_WAIT_S, deadline - time.monotonic())))
            started = time.monotonic()
            info = {}
            try:
                status, resp = request(self.target, "GET",
                                       "/api/v1/approvals/%s?wait=%d" % (self.approval_id, wait),
                                       connect_s=self.connect_s, total_s=wait + self.connect_s + 5, info=info)
            except Exception as e:  # transient network trouble: retry until the deadline
                failures += 1
                log_error("approval poll error: %r" % (e,))
                if failures >= 5:
                    break
                time.sleep(1)
                continue
            if status != 200 or not isinstance(resp, dict):
                break
            decision = resp.get("decision")
            if decision in ("allow", "deny") and signs(self.target) and not verify_decision(
                    self.target.get("token"), self.approval_id, decision, info.get("nonce"), info.get("sig"),
                    create_nonce):
                log_error("unsigned or forged %s for %s: ignored" % (decision, self.approval_id))
                break      # no decision (cancel below); the terminal asks (S-3)
            if decision in ("allow", "deny"):
                self.done = True
                if decision == "deny":
                    self.message = clean_reason(resp.get("message"))
                return decision
            if decision != "pending":  # expired / cancelled
                self.done = True
                return None
            if time.monotonic() - started < 0.5:
                time.sleep(0.5)  # device answered early (busy); don't spin
        self.cancel()
        return None


def clean_reason(text):
    """A deny reason from the device: one line, printable, at most 200 chars."""
    if not isinstance(text, str):
        return None
    text = " ".join("".join(c if c.isprintable() else " " for c in text).split())
    return text[:MESSAGE_MAX_CHARS] or None


def decision_output(decision, message=None):
    d = {"behavior": decision}
    if decision == "deny":
        d["message"] = "Denied from AgentDeck: " + message if message else "Denied from AgentDeck"
    return {"hookSpecificOutput": {"hookEventName": "PermissionRequest", "decision": d}}


def handle_permission(cfg, event, out=None):
    """Returns the decision JSON to print, or None (no decision)."""
    tool = event.get("tool_name")
    skip = cfg.get("skip_tools", DEFAULT_SKIP_TOOLS)
    if not isinstance(skip, list):
        skip = DEFAULT_SKIP_TOOLS
    if tool in skip:
        return None
    hubs = hub_targets(cfg)
    target = hubs[0] if hubs else next(
        (t for t in cfg["targets"] if t.get("kind", "agentdeck") == "agentdeck" and t.get("token")), None)
    if not target:
        return None
    try:
        timeout_s = int(cfg.get("approval_timeout_s", DEFAULT_APPROVAL_TIMEOUT_S))
    except (TypeError, ValueError):
        timeout_s = DEFAULT_APPROVAL_TIMEOUT_S
    timeout_s = max(MIN_APPROVAL_TIMEOUT_S, min(600, timeout_s))
    bridge = Bridge(target, timeout_s)

    def on_signal(signum, frame):
        bridge.cancel()
        os._exit(0)  # no output: Claude Code falls back to its own prompt

    for sig in ("SIGTERM", "SIGINT", "SIGHUP"):
        if hasattr(signal, sig):
            try:
                signal.signal(getattr(signal, sig), on_signal)
            except (ValueError, OSError):
                pass
    try:
        decision = bridge.decide(event)
    except Exception as e:
        log_error("approval error: %r" % (e,))
        bridge.cancel()
        return None
    if decision in ("allow", "deny"):
        return decision_output(decision, bridge.message)
    return None


# -------------------------------------------------------------------- CLI ----

def cmd_status(cfg, args):
    body = {"source": args.source, "state": args.state, "text": args.text or ""}
    results = {}

    def send(t):
        results[t["url"]] = _quiet(request, t, "POST", "/status", body, connect_s=1.0, total_s=3.0)

    run_parallel([lambda t=t: send(t) for t in cfg["targets"]], 3.5)
    ok = any(r and r[0] == 200 for r in results.values())
    for url in (t["url"] for t in cfg["targets"]):
        r = results.get(url)
        print("%s: %s" % (url, r[0] if r else "unreachable"))
    return 0 if ok else 1


def cmd_check(cfg):
    if not cfg["targets"]:
        print("No targets configured (%s or AGENTDECK_URL)." % config_path())
        return 1
    ok = True
    for t in cfg["targets"]:
        try:
            st, health = request(t, "GET", "/api/v1/health", connect_s=HUB_CONNECT_S, total_s=8.0)
            line = "%s: health %s" % (t["url"], st)
            if isinstance(health, dict):
                line += " (v%s)" % health.get("version")
            if t.get("kind", "agentdeck") in ("agentdeck", "hub"):
                st2, _ = request(t, "GET", "/api/v1/sessions", connect_s=HUB_CONNECT_S, total_s=8.0)
                line += ", token %s" % ("ok" if st2 == 200 else "REJECTED (%s)" % st2)
                ok = ok and st2 == 200
            print(line)
        except Exception as e:
            ok = False
            print("%s: unreachable (%s)" % (t["url"], e))
    return 0 if ok else 1


def run_hook(stdin=None, stdout=None):
    global _ALLOW_ENV
    _ALLOW_ENV = False      # SEC-9: the environment can't redirect the hook
    try:
        return _run_hook(stdin, stdout)
    finally:
        _ALLOW_ENV = True


def _run_hook(stdin=None, stdout=None):
    stdin = stdin or sys.stdin
    stdout = stdout or sys.stdout
    # v1.5.0 (re-audit N-14): AGENTDECK_DISABLE / PROJECT / HOST from the
    # environment are ignored here, so a repo's settings can't relabel its
    # cards or take the device out of the loop. (Device chats load no hooks:
    # the relay runs them with --setting-sources "".)
    try:
        event = json.loads(stdin.read() or "{}")
    except ValueError:
        return 0
    if not isinstance(event, dict):
        return 0
    cfg = load_config()
    if not cfg["targets"]:
        return 0
    name = event.get("hook_event_name")
    if name == "PermissionRequest":
        out = handle_permission(cfg, event)
        if out is not None:
            stdout.write(json.dumps(out) + "\n")
            stdout.flush()
    elif name in STATUS_EVENTS:
        send_status(cfg, event)
    else:
        log_error("ignored unknown hook event %r" % (name,))
    return 0


def main(argv=None):
    global CONFIG_OVERRIDE, PROJECT_OVERRIDE, HOST_OVERRIDE
    argv = list(sys.argv[1:] if argv is None else argv)
    for flag in ("--config", "--project", "--host"):   # set on the hook's command line
        if flag in argv:
            i = argv.index(flag)
            if i + 1 < len(argv):
                val = argv[i + 1]
                if flag == "--config":
                    CONFIG_OVERRIDE = val
                elif flag == "--project":
                    PROJECT_OVERRIDE = val
                else:
                    HOST_OVERRIDE = val
                del argv[i:i + 2]
    if not argv or argv[0] == "hook":
        try:
            return run_hook()
        except BaseException as e:  # never break Claude Code: no output, exit 0
            if not isinstance(e, SystemExit):
                log_error("hook crashed: %r" % (e,))
            return 0
    ap = argparse.ArgumentParser(prog="agentdeck_hook.py", description="AgentDeck hook and CLI")
    sub = ap.add_subparsers(dest="cmd")
    st = sub.add_parser("status", help="send a status line (legacy /status format) to every target")
    st.add_argument("--source", required=True)
    st.add_argument("--state", required=True, choices=["idle", "working", "waiting", "done", "error"])
    st.add_argument("--text", default="")
    sub.add_parser("check", help="check that each target is reachable and the token is accepted")
    sub.add_parser("version")
    args = ap.parse_args(argv)
    cfg = load_config()
    if args.cmd == "status":
        return cmd_status(cfg, args)
    if args.cmd == "check":
        return cmd_check(cfg)
    if args.cmd == "version":
        print(VERSION)
        return 0
    ap.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
