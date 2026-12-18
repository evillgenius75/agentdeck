"""AgentDeck hub (v1.1 M8): lets hooks and the device meet at the relay, so
cards and approvals work when the device is on any network.

Hooks talk to the hub exactly as they talk to the device on the LAN
(POST /api/v1/events, POST/GET/DELETE /api/v1/approvals). The device keeps one
outbound stream open (GET /api/v1/stream) and receives:

  {"type":"reset"}                                   on (re)connect, then a replay:
  {"type":"event","age_ms":N,"event":{...hook body...}}   (same body the hook posted)
  {"type":"approval","id","session_id","project","host","tool","summary","detail","remaining_s"}
  {"type":"approval_closed","id","decision"}         cancelled / expired / decided elsewhere
  {"type":"ping"}                                    every 15 s when idle

The device applies events with its own session logic (FR-3), so there is one
state machine, on the device. Decisions come back on
POST /api/v1/approvals/{id}/decision, which only the device token may call.

The hub never decides anything itself. An approval created while no device is
connected is refused (503), so the hook falls back to the terminal at once.
State is in memory only. Standard library only.
"""
import collections
import json
import os
import re
import secrets
import threading
import time

EVENT_TYPES = {"SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse",
               "Notification", "Stop", "SessionEnd"}
MAX_EVENTS = 200                 # replay ring
EVENT_MAX_AGE_S = 24 * 3600      # FR-3.2: sessions drop after 24 h
MAX_PENDING = 8                  # same as the device
KEEP_RESOLVED_S = 120            # late long-polls still see the result
DEFAULT_TIMEOUT_S = 60
MIN_TIMEOUT_S, MAX_TIMEOUT_S = 5, 600
MAX_WAIT_S = 25
PING_EVERY_S = 15
# v1.5.1: presence. The device beats every 10 s; Funnel keeps a dead stream's
# socket open, so an open stream alone doesn't prove the device is there.
PRESENT_S = 35                   # heard this recently (with a stream open): present
RECONNECT_GRACE_S = 90           # heard this recently: hold approvals for its return
REASON_MAX = 200
ANY = object()   # v1.5 (N-12): "every owner / host" (the device token's view)

# Field limits, matching the device's buffers (core/session.h, core/approvals.h).
LIMITS = {"session_id": 63, "project": 47, "host": 31, "tool": 31, "message": 200,
          "summary": 160, "detail": 1024}


def _clip(v, n):
    if not isinstance(v, str):
        return None
    v = v[:n]
    return v


def _clean_line(text, n):
    if not isinstance(text, str):
        return ""
    return " ".join("".join(c if c.isprintable() else " " for c in text).split())[:n]


class Approval:
    __slots__ = ("id", "req", "created", "timeout_s", "decision", "decided", "message", "via", "owner")

    def __init__(self, aid, req, now, timeout_s, owner=None):
        self.id = aid
        self.owner = owner   # v1.5 (N-12): the identity of the token that created it
        self.req = req
        self.created = now
        self.timeout_s = timeout_s
        self.decision = "pending"
        self.decided = None
        self.message = None
        self.via = None

    def remaining(self, now):
        return max(0.0, self.created + self.timeout_s - now)

    def public(self, now):
        d = {"id": self.id, "decision": self.decision,
             "remaining_s": int(-(-self.remaining(now) // 1)) if self.decision == "pending" else 0}
        if self.decision == "deny" and self.message:
            d["message"] = self.message
        return d

    def announce(self, now):
        d = {"type": "approval", "id": self.id, "remaining_s": int(self.remaining(now))}
        d.update(self.req)
        return d


class Hub:
    def __init__(self, clock=time.monotonic, usage_path=None):
        self.clock = clock
        self.usage_path = usage_path  # v1.4.4: the last usage survives a relay restart
        self.cond = threading.Condition()
        self.events = collections.deque(maxlen=MAX_EVENTS)  # (seq, t, body)
        self.seq = 0
        self.approvals = {}
        self.devices = 0
        self.heard = None   # v1.5.1: when the device was last heard (stream or beat)
        self.beats = False  # v1.5.1: a heartbeat has arrived (older firmware sends none)
        self.version = 0  # bumps on any approval change
        self.last_ts = {}  # session_id -> newest hook timestamp seen
        self.health = None  # (time, dict): the device's latest health report
        self.usage = None   # (time, host, windows): plan usage limits (v1.4)
        self.usage_seq = 0
        self._load_usage()

    # ---- usage persistence ----
    def _load_usage(self):
        if not self.usage_path:
            return
        try:
            with open(self.usage_path, "r", encoding="utf-8") as f:
                d = json.load(f)
            age = max(0.0, time.time() - float(d["saved"]))
            windows = [w for w in d["windows"] if isinstance(w, dict) and isinstance(w.get("name"), str)
                       and isinstance(w.get("pct"), int)][:8]
            if windows and age < 8 * 86400:
                self.usage = (self.clock() - age, str(d.get("host") or "")[:31], windows)
        except (OSError, ValueError, KeyError, TypeError):
            pass

    def _save_usage(self):
        if not self.usage_path or self.usage is None:
            return
        t, host, windows = self.usage
        try:
            tmp = self.usage_path + ".tmp"   # v1.5 (N-18): private, like the relay's other files
            fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                json.dump({"saved": time.time() - (self.clock() - t), "host": host, "windows": windows}, f)
            os.chmod(tmp, 0o600)
            os.replace(tmp, self.usage_path)
        except OSError:
            pass

    # ---- housekeeping (call with the lock held) ----
    def _tick(self, now):
        changed = False
        for a in list(self.approvals.values()):
            if a.decision == "pending" and a.remaining(now) <= 0:
                a.decision, a.decided = "expired", now
                changed = True
            elif a.decision != "pending" and now - a.decided >= KEEP_RESOLVED_S:
                del self.approvals[a.id]
        while self.events and now - self.events[0][1] > EVENT_MAX_AGE_S:
            self.events.popleft()
        if changed:
            self.version += 1
            self.cond.notify_all()

    # ---- hooks ----
    def post_event(self, body):
        if not isinstance(body, dict):
            return 400, {"error": "malformed JSON"}
        sid, ev = body.get("session_id"), body.get("event")
        if not isinstance(sid, str) or not sid or not isinstance(ev, str):
            return 400, {"error": "session_id and event are required"}
        if ev not in EVENT_TYPES:
            return 400, {"error": "unknown event"}
        clean = {"session_id": sid[:LIMITS["session_id"]], "event": ev}
        for k in ("project", "host", "tool", "message"):
            v = _clip(body.get(k), LIMITS[k])
            if v:
                clean[k] = v
        err = body.get("error")
        if isinstance(err, bool) and err:
            clean["error"] = True
        elif isinstance(err, str) and err:
            clean["error"] = err[:LIMITS["message"]]
        ts = body.get("ts")
        ts = ts if isinstance(ts, int) and not isinstance(ts, bool) else None
        with self.cond:
            now = self.clock()
            self._tick(now)
            if ts is not None:
                if ts < self.last_ts.get(clean["session_id"], 0):
                    return 200, {"ok": True, "stale": True}  # overtaken by a newer event
                self.last_ts[clean["session_id"]] = ts
                if len(self.last_ts) > 4 * MAX_EVENTS:  # forget the oldest sessions
                    for k in list(self.last_ts)[:MAX_EVENTS]:
                        del self.last_ts[k]
            self.seq += 1
            self.events.append((self.seq, now, clean))
            self.cond.notify_all()
        return 200, {"ok": True}

    def sessions(self, host=ANY):
        """Latest event per session (for `agentdeck_hook.py check` and debugging).
        v1.5 (N-12): with `host`, only that machine's sessions."""
        with self.cond:
            now = self.clock()
            self._tick(now)
            latest = {}
            for _, t, b in self.events:
                latest[b["session_id"]] = {"session_id": b["session_id"], "project": b.get("project"),
                                           "host": b.get("host"), "last_event": b["event"],
                                           "age_s": int(now - t)}
            gone = {b["session_id"] for _, _, b in self.events if b["event"] == "SessionEnd"}
        return 200, {"sessions": [s for k, s in latest.items()
                                  if (s["last_event"] != "SessionEnd" or k not in gone)
                                  and (host is ANY or s["host"] == host)]}

    def create_approval(self, body, owner=None):
        if not isinstance(body, dict):
            return 400, {"error": "malformed JSON"}
        sid, tool = body.get("session_id"), body.get("tool")
        if not isinstance(sid, str) or not sid or not isinstance(tool, str) or not tool:
            return 400, {"error": "session_id and tool are required"}
        t = body.get("timeout_s")
        if t is not None and (not isinstance(t, int) or isinstance(t, bool)):
            return 400, {"error": "bad timeout_s"}
        timeout_s = DEFAULT_TIMEOUT_S if not t or t <= 0 else max(MIN_TIMEOUT_S, min(MAX_TIMEOUT_S, t))
        req = {"session_id": sid[:LIMITS["session_id"]], "tool": tool[:LIMITS["tool"]]}
        for k in ("project", "host", "summary", "detail"):
            req[k] = _clip(body.get(k), LIMITS[k]) or ""
        hb = body.get("hidden_bytes")   # v1.4.4 (S-4): the device won't allow what it can't show
        if isinstance(hb, int) and not isinstance(hb, bool) and hb > 0:
            req["hidden_bytes"] = min(hb, 1 << 30)
        with self.cond:
            now = self.clock()
            self._tick(now)
            if self._presence(now) == "away":   # v1.5.1: a short drop holds it instead
                return 503, {"error": "no device connected"}
            if sum(1 for a in self.approvals.values() if a.decision == "pending") >= MAX_PENDING:
                return 503, {"error": "too many pending approvals"}
            aid = secrets.token_hex(16)
            self.approvals[aid] = Approval(aid, req, now, timeout_s, owner)
            self.version += 1
            self.cond.notify_all()
        return 201, {"id": aid}

    @staticmethod
    def _visible(a, who):
        """v1.5 (N-12): `who` ANY (the device) sees every approval; any other
        identity only the ones it created."""
        return a is not None and (who is ANY or a.owner == who)

    def get_approval(self, aid, wait=0, who=ANY):
        wait = max(0, min(MAX_WAIT_S, int(wait or 0)))
        with self.cond:
            end = self.clock() + wait
            while True:
                now = self.clock()
                self._tick(now)
                a = self.approvals.get(aid)
                if not self._visible(a, who):
                    return 404, {"error": "no such approval"}
                if a.decision != "pending" or now >= end:
                    return 200, a.public(now)
                self.cond.wait(timeout=min(1.0, end - now))

    def cancel_approval(self, aid, who=ANY):
        with self.cond:
            now = self.clock()
            self._tick(now)
            a = self.approvals.get(aid)
            if not self._visible(a, who):
                return 404, {"error": "no such approval"}
            if a.decision == "pending":
                a.decision, a.decided = "cancelled", now
                self.version += 1
                self.cond.notify_all()
            return 200, a.public(now)

    # ---- plan usage limits (v1.4, from the AgentDeck status line helper) ----
    def put_usage(self, body, source=None, merge=False):
        """{"host"?, "rate_limits": {"five_hour": {"used_percentage", "resets_at"}, ...}}"""
        if not isinstance(body, dict) or not isinstance(body.get("rate_limits"), dict):
            return 400, {"error": "rate_limits required"}
        windows = []
        for name, w in sorted(body["rate_limits"].items()):
            if not isinstance(name, str) or not re.match(r"^[a-z0-9_]{1,40}$", name) or not isinstance(w, dict):
                continue
            pct = w.get("used_percentage")
            if isinstance(pct, bool) or not isinstance(pct, (int, float)):
                continue
            reset = w.get("resets_at")
            windows.append({"name": name, "pct": max(0, min(100, int(round(pct)))),
                            "resets_at": int(reset) if isinstance(reset, (int, float)) and not isinstance(reset, bool) else 0})
        if not windows:
            return 400, {"error": "no usable windows"}
        merge = merge or body.get("partial") is True
        host = source or body.get("host")
        host = host[:31] if isinstance(host, str) else ""
        with self.cond:
            if merge and self.usage is not None:
                # claude -p reports only the 5-hour and weekly windows: keep
                # the status line's per-model windows alongside them.
                have = {w["name"] for w in windows}
                windows += [w for w in self.usage[2] if w["name"] not in have]
                windows.sort(key=lambda w: w["name"])
            self.usage = (self.clock(), host, windows[:8])
            self.usage_seq += 1
            self._save_usage()
            self.cond.notify_all()
        return 200, {"ok": True}

    def usage_message(self, now):
        if self.usage is None:
            return None
        t, host, windows = self.usage
        return {"type": "usage", "age_s": int(now - t), "host": host, "windows": windows}

    # ---- device presence (v1.5.1) ----
    def device_alive(self):
        with self.cond:
            self.heard = self.clock()
            self.beats = True
        return 200, {"ok": True}

    def _presence(self, now):
        """-> "present", "recent" (dropped within RECONNECT_GRACE_S: hold
        approvals for its return) or "away" (refuse, so the terminal asks at
        once). Call with the lock held."""
        if self.devices and not self.beats:
            return "present"           # older firmware: an open stream is all we have
        if self.heard is None:
            return "away"
        age = now - self.heard
        if self.devices and age <= PRESENT_S:
            return "present"
        return "recent" if age <= RECONNECT_GRACE_S else "away"

    # ---- device health (v1.1: lets the soak test watch a travelling device) ----
    def put_health(self, body):
        if not isinstance(body, dict):
            return 400, {"error": "malformed JSON"}
        clean = {k: v for k, v in body.items()
                 if isinstance(k, str) and len(k) <= 32 and (v is None or isinstance(v, (bool, int, float, str)))}
        clean = {k: (v[:64] if isinstance(v, str) else v) for k, v in list(clean.items())[:40]}
        with self.cond:
            self.health = (self.clock(), clean)
        return 200, {"ok": True}

    def get_health(self):
        with self.cond:
            if self.health is None:
                return 404, {"error": "no health report yet"}
            t, h = self.health
            return 200, {"age_s": int(self.clock() - t), "health": h}

    # ---- device ----
    def decide(self, aid, body):
        """Only from the device token. First decision wins; never after expiry."""
        if not isinstance(body, dict) or body.get("decision") not in ("allow", "deny"):
            return 400, {"error": "decision must be allow or deny"}
        with self.cond:
            now = self.clock()
            self._tick(now)
            a = self.approvals.get(aid)
            if a is None:
                return 404, {"error": "no such approval"}
            if a.decision != "pending":
                return 409, a.public(now)
            a.decision, a.decided = body["decision"], now
            if a.decision == "deny":
                a.message = _clean_line(body.get("message"), REASON_MAX) or None
            via = body.get("via")
            a.via = via if via in ("key", "touch") else None
            self.version += 1
            self.cond.notify_all()
            return 200, a.public(now)

    def stream(self, write, stop=lambda: False):
        """Feed one device connection until write() raises or stop() is true.
        write(obj) sends one NDJSON line. stop() is checked at least once a
        second; the relay makes it true when the device token is rotated
        (v1.5, N-6)."""
        with self.cond:
            self.devices += 1
            self.heard = self.clock()
            self.cond.notify_all()
        try:
            with self.cond:
                now = self.clock()
                self._tick(now)
                replay = [(s, now - t, b) for s, t, b in self.events]
                sent_seq = self.seq
                pending = [a.announce(now) for a in self.approvals.values() if a.decision == "pending"]
                known = {p["id"] for p in pending}
                version = self.version
                usage_seq = self.usage_seq
                usage = self.usage_message(now)
            write({"type": "reset"})
            for _, age, body in replay:
                write({"type": "event", "age_ms": int(age * 1000), "event": body})
            for p in pending:
                write(p)
            if usage:
                write(usage)
            last_write = self.clock()
            while not stop():
                out = []
                with self.cond:
                    if self.seq == sent_seq and self.version == version and self.usage_seq == usage_seq:
                        self.cond.wait(timeout=1.0)
                    now = self.clock()
                    self._tick(now)
                    for s, t, b in self.events:
                        if s > sent_seq:
                            out.append({"type": "event", "age_ms": int((now - t) * 1000), "event": b})
                    sent_seq = self.seq
                    if self.usage_seq != usage_seq:
                        usage_seq = self.usage_seq
                        out.append(self.usage_message(now))
                    if self.version != version:
                        version = self.version
                        for a in self.approvals.values():
                            if a.decision == "pending" and a.id not in known:
                                known.add(a.id)
                                out.append(a.announce(now))
                        for aid in list(known):
                            a = self.approvals.get(aid)
                            if a is None or a.decision != "pending":
                                known.discard(aid)
                                out.append({"type": "approval_closed", "id": aid,
                                            "decision": a.decision if a else "expired"})
                for o in out:
                    write(o)
                if out:
                    last_write = self.clock()
                elif self.clock() - last_write >= PING_EVERY_S:
                    write({"type": "ping"})
                    last_write = self.clock()
        finally:
            with self.cond:
                self.devices -= 1
                if not self.beats:
                    self.heard = self.clock()   # older firmware: the drop starts the grace
                self.cond.notify_all()
