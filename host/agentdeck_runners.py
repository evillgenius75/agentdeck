"""AgentDeck runners (v1.3): start tasks on any of your computers.

The relay has one built-in runner (its own machine, agentdeck_tasks.Tasks).
Other machines run agentdeck_runner.py, which keeps an outbound connection to
the hub with a runner token, so it works wherever the laptop and the device
are. The hub routes the device's task requests to the chosen runner:

  runner -> hub   POST /api/v1/runner/hello {"projects":[...], "running":[ids], "version"}
                  GET  /api/v1/runner/stream            NDJSON:
                       {"type":"start","task_id","project","prompt"}
                       {"type":"stop","task_id"}   {"type":"ping"}
                  POST /api/v1/runner/tasks/{id} {"state","summary","reply"?}

When a remote task ends (or its runner disappears), the hub posts the card's
closing event itself (agentdeck_tasks.finish_event), so cards look the same on
every machine. A runner can only see and report its own tasks. Standard
library only.
"""
import re
import threading
import time
import types
import uuid

import agentdeck_tasks

PING_EVERY_S = 15
ACK_TIMEOUT_S = 15        # a runner must say "running" this soon after a start
OFFLINE_GRACE_S = 120     # a runner that drops mid-task may come back and report
MAX_PROJECTS = 16
FINAL_STATES = ("done", "stopped", "failed", "timed_out")
NAME_RE = agentdeck_tasks.NAME_RE
UUID_RE = agentdeck_tasks.UUID_RE


class Runners:
    def __init__(self, local_name, local_tasks, post_event, clock=time.monotonic, allowed_models=lambda: None):
        self.local_name = local_name
        self.local = local_tasks          # agentdeck_tasks.Tasks for this machine
        self.post_event = post_event      # callable(body): into the hub's event stream
        self.clock = clock
        self.allowed_models = allowed_models  # callable -> list of allowed models, or None for any valid one
        self.cond = threading.Condition()
        self.remote = {}                  # name -> {"projects","version","online","queue","conn","lost_at"}
        self.tasks = {}                   # tid -> remote task dict

    # ---- runner side ----
    def hello(self, name, body):
        if not isinstance(body, dict):
            return 400, {"error": "malformed JSON"}
        projects = body.get("projects")
        if not isinstance(projects, list):
            return 400, {"error": "projects must be a list"}
        projects = sorted({p for p in projects if isinstance(p, str) and NAME_RE.match(p)})[:MAX_PROJECTS]
        running = body.get("running") if isinstance(body.get("running"), list) else []
        with self.cond:
            r = self.remote.setdefault(name, {"queue": [], "conn": 0, "online": False, "lost_at": None})
            r["projects"] = projects
            r["version"] = str(body.get("version") or "")[:32]
            # Tasks the runner no longer has ended while it was away.
            for tid, t in list(self.tasks.items()):
                if t["runner"] == name and t["state"] in ("starting", "running") and tid not in running:
                    self._finish(t, "failed", "%s restarted; the task was lost." % name)
            self.cond.notify_all()
        return 200, {"ok": True}

    def stream(self, name, write, stop=lambda: False):
        """Feed runner `name` until write() raises, a newer connection
        replaces this one, or stop() is true. stop() is checked at least once
        a second; the relay makes it true when the runner's token is revoked
        (v1.5, N-6), and the runner then shows as offline."""
        with self.cond:
            r = self.remote.setdefault(name, {"queue": [], "conn": 0, "online": False, "lost_at": None,
                                              "projects": [], "version": ""})
            r["conn"] += 1
            me = r["conn"]                # a newer connection replaces this one
            r["online"] = True
            r["lost_at"] = None
            for t in self.tasks.values():
                if t["runner"] == name:
                    t["lost_at"] = None
            self.cond.notify_all()
        last = self.clock()
        try:
            while not stop():
                with self.cond:
                    if r["conn"] != me:
                        return
                    if not r["queue"]:
                        self.cond.wait(timeout=1.0)
                    out, r["queue"] = r["queue"], []
                for m in out:
                    write(m)
                if out:
                    last = self.clock()
                elif self.clock() - last >= PING_EVERY_S:
                    write({"type": "ping"})
                    last = self.clock()
        finally:
            with self.cond:
                if r["conn"] == me:
                    r["online"] = False
                    r["lost_at"] = self.clock()
                    for t in self.tasks.values():
                        if t["runner"] == name and t["state"] in ("starting", "running"):
                            t["lost_at"] = self.clock()
                self.cond.notify_all()

    def report(self, name, tid, body):
        if not isinstance(body, dict) or body.get("state") not in ("running",) + FINAL_STATES:
            return 400, {"error": "state must be running, done, stopped, failed or timed_out"}
        with self.cond:
            t = self.tasks.get(tid)
            if t is None or t["runner"] != name:
                return 404, {"error": "no such task"}
            if t["state"] in FINAL_STATES:
                return 200, self._public(t)
            if body["state"] == "running":
                t["state"] = "running"
            else:
                reply = body.get("reply")
                t["reply"] = agentdeck_tasks.clip_utf8(reply, agentdeck_tasks.MAX_REPLY_BYTES) \
                    if isinstance(reply, str) else ""
                self._finish(t, body["state"], " ".join(str(body.get("summary") or "").split())[:200])
            return 200, self._public(t)

    # ---- device side ----
    def list_runners(self):
        with self.cond:
            out = [{"name": self.local_name, "projects": sorted(self.local.projects()), "online": True}]
            for name, r in sorted(self.remote.items()):
                if r["online"] and name != self.local_name:
                    out.append({"name": name, "projects": r.get("projects", []), "online": True})
        return 200, {"runners": out}

    def start(self, body):
        if not isinstance(body, dict):
            return 400, {"error": "malformed JSON"}
        runner = body.get("runner") or self.local_name
        model = body.get("model") or None
        allowed = self.allowed_models()
        if model is not None and (not isinstance(model, str) or not agentdeck_tasks.MODEL_RE.match(model)
                                  or (allowed is not None and model not in allowed)):
            return 400, {"error": "that model isn't allowed"}
        if runner == self.local_name:
            code, resp = self.local.start({"project": body.get("project"), "prompt": body.get("prompt"), "model": model})
            if code == 201:
                resp["runner"] = runner
            return code, resp
        prompt, project = body.get("prompt"), body.get("project")
        if not isinstance(prompt, str) or not prompt.strip():
            return 400, {"error": "prompt required"}
        if len(prompt) > agentdeck_tasks.MAX_PROMPT_CHARS:
            return 413, {"error": "prompt too long"}
        with self.cond:
            r = self.remote.get(runner) if isinstance(runner, str) else None
            if not r or not r["online"]:
                return 404, {"error": "that computer isn't online"}
            if project not in r.get("projects", []):
                return 404, {"error": "unknown project"}
            running = sum(1 for t in self.tasks.values() if t["runner"] == runner and t["state"] in ("starting", "running"))
            if running >= agentdeck_tasks.MAX_RUNNING:
                return 409, {"error": "%d tasks are already running on %s" % (agentdeck_tasks.MAX_RUNNING, runner)}
            tid = str(uuid.uuid4())
            self.tasks[tid] = {"id": tid, "runner": runner, "project": project, "model": model, "state": "starting",
                               "summary": "", "created": self.clock(), "lost_at": None,
                               "prompt": prompt, "reply": ""}
            r["queue"].append({"type": "start", "task_id": tid, "project": project, "prompt": prompt, "model": model})
            self._prune()
            self.cond.notify_all()
        return 201, {"id": tid, "project": project, "runner": runner, "model": model}

    def list(self):
        code, local = self.local.list()
        items = [dict(t, runner=self.local_name) for t in local["tasks"]]
        with self.cond:
            items += [self._public(t) for t in sorted(self.tasks.values(), key=lambda t: t["created"])]
        return 200, {"tasks": items}

    def reply(self, tid, offset=0):
        """v1.4.2: a page of a finished task's full reply, from a runner's
        report or this machine's own tasks."""
        if not isinstance(tid, str) or not UUID_RE.match(tid):
            return 404, {"error": "no such task"}
        with self.cond:
            t = self.tasks.get(tid)
            if t is not None:
                meta = {"id": tid, "project": t["project"], "prompt": t.get("prompt", ""), "model": t.get("model"),
                        "state": t["state"], "runner": t["runner"]}
                reply = t.get("reply", "")
            else:
                meta = None
        if meta is not None:
            return agentdeck_tasks.reply_page(meta, reply, offset)
        code, resp = self.local.reply(tid, offset)
        if code == 200:
            resp["runner"] = self.local_name
        return code, resp

    def stop(self, tid):
        if not isinstance(tid, str) or not UUID_RE.match(tid):
            return 404, {"error": "no such task"}
        with self.cond:
            t = self.tasks.get(tid)
            if t is not None:
                if t["state"] in ("starting", "running"):
                    r = self.remote.get(t["runner"])
                    if r is not None:
                        r["queue"].append({"type": "stop", "task_id": tid})
                    t["stop_requested"] = True
                    self.cond.notify_all()
                return 200, self._public(t)
        code, resp = self.local.stop(tid)
        if code == 200:
            resp["runner"] = self.local_name
        return code, resp

    def tick(self):
        """Expire unacknowledged starts and tasks whose runner stayed away."""
        with self.cond:
            now = self.clock()
            for t in list(self.tasks.values()):
                if t["state"] == "starting" and now - t["created"] >= ACK_TIMEOUT_S:
                    self._finish(t, "failed", "%s didn't start the task." % t["runner"])
                elif t["state"] in ("starting", "running") and t["lost_at"] is not None \
                        and now - t["lost_at"] >= OFFLINE_GRACE_S:
                    self._finish(t, "failed", "%s went offline." % t["runner"])

    # ---- internals (lock held) ----
    def _public(self, t):
        return {"id": t["id"], "runner": t["runner"], "project": t["project"], "model": t.get("model"), "state": t["state"],
                "age_s": int(self.clock() - t["created"]), "summary": t["summary"]}

    def _finish(self, t, state, summary):
        if t.get("stop_requested") and state != "failed":
            state = "stopped"
        t["state"], t["summary"] = state, summary
        task = types.SimpleNamespace(id=t["id"], project=t["project"], model=t.get("model"), state=state, summary=summary)
        try:
            self.post_event(agentdeck_tasks.finish_event(task, t["runner"]))
        except Exception:
            pass

    def _prune(self):
        done = sorted((t for t in self.tasks.values() if t["state"] in FINAL_STATES), key=lambda t: t["created"])
        for t in done[:max(0, len(done) - agentdeck_tasks.KEEP_FINISHED)]:
            del self.tasks[t["id"]]
