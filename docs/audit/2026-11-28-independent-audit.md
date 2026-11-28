# AgentDeck: independent pre-market audit

**Date:** 2026-11-28
**Scope:** everything in the repository at `master` = `3759d32` ("v1.4: choose the model, and see your usage limits (1.4.1)").
- Firmware: `firmware/`, version 1.4.1.
- Host services: `host/`.
- Tools: `tools/`.
- Docs: `README.md`, `docs/PRD.md`.
- Git history: 25 commits.

**Method:**
- Static review of the code. Doc claims were checked against the code, not taken on trust.
- Builds and tests were run where the sandbox allowed (see §0).
- No hardware was available, so nothing here was observed on a real T-Deck.

Severity scale:
- **Critical:** breaks the core safety promise or allows remote compromise with no preconditions.
- **High:** realistic path to a safety or security failure, or a crash or corruption in normal use.
- **Medium:** needs some precondition, or degrades reliability or privacy.
- **Low:** hardening.
- **Info:** observation.

Each finding has an ID (S = safety, SEC = security, M = memory, P = performance, R = reliability, MR = market readiness). Most were traced by hand through the code. Two internal review passes, one on firmware memory and performance and one on host security, contributed some items. Those I re-checked line by line are marked ✔. Items marked ◦ were reviewed but not fully re-traced in this pass.

---

## Executive summary

AgentDeck is carefully built for a hobby-scale project.
- The core approval logic in `src/core/approvals.*` is small, pure, unit-tested and correct.
  - Only `ApprovalQueue::decide()` can produce allow or deny.
  - It only acts on the current front approval, by id.
  - Every other path ends as expired or cancelled.
- The host hook fails closed on every error path I could find.
- The hub refuses decisions after expiry, and only the first decision counts.
- `claude` is always launched from an argument list with `--` before user text, never through a shell.
- No secrets are committed anywhere in the git history.

The promise this product sells is "never approves without a deliberate physical action". It does not fully hold today. In order of importance:

1. **S-1 (High): typing can approve.** The Y-key guard is a fixed 500 ms after the modal appears. Keys pressed during the guard are ignored but do not restart it. So someone typing into chat, or typing a deny reason, approves the next request as soon as they type a `y`. The same applies to the firmware-install prompt.
2. **S-2 (High): device tasks can run tools with no device prompt.** Tasks started from the device use `--setting-sources project,local`. Any `permissions.allow` rules or hooks in the target repo's `.claude/settings*.json` therefore run tools without asking the device. Project areas make every repo in a folder eligible, including cloned third-party repos.
3. **SEC-1 (High): LAN decisions are unauthenticated.** On the LAN path, the hook takes `{"decision":"allow"}` from any host that answers on `http://agentdeck.local:8080`. Nothing authenticates that reply, so anyone who can spoof mDNS or ARP on the LAN can approve.
4. **SEC-2 (High): unsigned firmware behind a cleartext token.** OTA images are not signed: MD5 is an integrity check only. The token that authorises upload travels in cleartext HTTP on every hook event. The install prompt shows a version string the uploader chooses. Combined with S-1, someone on the LAN can get firmware installed by a user who is merely typing.
5. **SEC-3 (High): chat can leak every relay secret.** Relay chat pre-approves `Read` and `WebFetch` with cwd `~`. One prompt injection in fetched web content can read every relay token and the Claude OAuth token, then send them out. Stolen tokens can then start tasks and approve them (SEC-4).
6. **M-1 (High): use-after-free on the voice buffer.** When a new approval interrupts a voice deny reason, the recording buffer is freed while the relay task is still uploading from it.

**Recommendation: NO-GO for market release as-is.**
- The product is a good fit for a personal or beta deployment in a trusted home network with the hub path.
- S-1, S-2, SEC-1, SEC-2, SEC-3 and M-1 must be fixed and re-verified on hardware first. All are tractable, roughly 1–2 engineering weeks.
- Regulatory work (§5) is a separate gating item for any commercial sale.

---

## 0. What was run and the results

| Step | Result |
|---|---|
| `python3 -m pytest host/tests` (Python 3.11) | **191 passed, 1 failed**: `test_hook.py::test_sigterm_sends_delete_and_no_output` fails with `ValueError: flush of closed file`. This is a **test bug, not a product bug**. The test calls `p.stdin.close()` and then `p.communicate()` (`host/tests/test_hook.py:312-319`), and on 3.11 `communicate()` flushes the closed stdin. Re-running the scenario by hand confirmed the product behaviour: no output, exit 0, and the `DELETE /api/v1/approvals/<id>` is sent. Fix: `p.communicate(input=...)`. |
| `pio test -e native` | **Could not run as configured.** The sandbox's network policy blocks `api.registry.platformio.org` and `dl.registry.platformio.org` (HTTP 403 at the egress proxy), and the `native` platform and `lib_deps` resolve from there. As an equivalent, the same sources were compiled with `g++ -std=gnu++17 -Wall -Wextra` against ArduinoJson v7.4.3 and Unity v2.6.1 fetched from GitHub. Result: **85 tests, 0 failures, 0 compiler warnings.** |
| `pio run -e tdeck` | **Could not complete** for the same reason. The pioarduino toolchain packages were installed from GitHub, but PlatformIO core then needs `tool-scons` and the 7 `lib_deps` from the blocked registry. **No RAM/flash summary could be produced.** §1.1 gives a static estimate instead. The release owner should paste the `RAM:`/`Flash:` lines from a real build into this report. |

Side finding (Low, SC-2): the pioarduino platform overrides `REQUESTS_CA_BUNDLE`/`SSL_CERT_FILE` with its own certifi bundle (`~/.platformio/platforms/espressif32/builder/penv_setup.py:916-918`). Builds therefore fail behind TLS-inspecting corporate proxies. This matters for CI and reproducible-build planning.

---

## 1. Memory evaluation and tuning

### 1.1 Static and PSRAM layout (estimated from source; a build is needed to confirm)

| Item | Size | Where | Ref |
|---|---|---|---|
| LVGL heap | 256 KB | PSRAM (`LV_MEM_POOL_ALLOC` → `heap_caps_malloc(SPIRAM)`) | `firmware/include/lv_conf.h:12-15` |
| LVGL draw buffers | 2 × 15 KB (320×24×2) | internal DMA | `firmware/src/ui/port.cpp:33-35` |
| Session store and approval queue (16 × ~1.6 KB) | ~30 KB | PSRAM | `firmware/src/app/state.cpp:17-22` ◦ |
| Logger buffers | 2 × 16 KB | PSRAM | `firmware/src/storage/logger.cpp:26-27` ◦ |
| Mic recording buffer | ~240 KB, only while recording | PSRAM | `firmware/src/audio/mic.cpp:126` |
| Approval log staging `static LogEntry pending[4]` | ~3 KB | **internal .bss** | `firmware/src/app/approvals.cpp:165` |
| mbedTLS allocations | per handshake, ~40–50 KB peak | PSRAM first, internal fallback | `firmware/src/board/tls_alloc.cpp:8-16` |

Overall the PSRAM strategy is sound. The custom mbedTLS allocator (`tls_alloc.cpp`, installed at `main.cpp:38`) is a good decision for internal-heap headroom. It has no telemetry, though, and may duplicate `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC` if the prebuilt sdkconfig already sets it. `EXT_RAM_BSS_ATTR` is never used.

### 1.2 FreeRTOS tasks

| Task | Stack | Prio | Core | Ref |
|---|---|---|---|---|
| loopTask (UI, LVGL, SD, console) | 8192 (Arduino default, not overridden) | 1 | 1 | `main.cpp` (no `SET_LOOP_TASK_STACK_SIZE`) |
| async_tcp | 8192 | 10 (lib default) | 0 | `platformio.ini:17-18` |
| relay | 12288 | 2 | 0 | `net/relay_client.cpp:510` ◦ |
| hub | **8192** | 1 | 0 | `net/hub_client.cpp:331` ✔ |
| portal | 6144 | 1 | 0 | `net/portal.cpp:202` ◦ |
| mic | 4096 | 4 | 0 | `audio/mic.cpp:115` ◦ |
| audio | 4096 | 3 | 0 | `audio/audio.cpp:75` ◦ |

No `uxTaskGetStackHighWaterMark` call exists anywhere, so none of these sizes is backed by measurement.

### 1.3 Findings

**M-1 (High) ✔ Use-after-free of the voice recording buffer in the deny-reason screen.**
- `ui::reason::stopVoice()` (`firmware/src/ui/reason.cpp:31-39`) calls `audio::mic::release()` whenever `s_voice != None`, including `Transcribing`.
- The comment at `reason.cpp:37-38` says the transcription "keeps running on the relay task". That upload reads straight from `mic::data()` (`reason.cpp:176`, `relay_client.cpp:27,332-341`), and `release()` has just `heap_caps_free`d it (`audio/mic.cpp:160-165`).
- Trigger: a new approval arrives while a spoken reason is transcribing. `refreshApproval` → `reason::finishNow()` → `finish()` → `stopVoice()` (`ui/ui.cpp:655`).
- Impact:
  - The relay receives freed PSRAM, which could include TLS heap (PSRAM-first, see `tls_alloc.cpp`) or chat text.
  - A heap-corruption crash is possible if the block is reused and written.
- Contrast: chat's `cancelVoice()` (`ui/chat.cpp:662-669`) correctly releases only while `Listening`.
- Fix: in `stopVoice()`, release only when `Listening`. For `Transcribing`, call `relay::cancel()` and free after the relay posts its Transcript or Error event, or have the relay own a copy of the buffer.

**M-2 (High) ◦ The hub task runs nested TLS sessions on an 8 KB stack.**
- `runStream` keeps the stream's `WiFiClientSecure` open (`hub_client.cpp:232`). Inside its loop it calls `sendDecisions` (`:264`) and `sendHealth` (`:267`), and each opens a second TLS `Conn` (`:165-171`, `:185-190`).
- `relay_client.cpp:393-394` already records that two TLS clients do not fit together on a 12 KB stack.
- Impact: a stack overflow and reboot exactly when a decision is being sent. The decision is lost, so the hook falls back to the terminal (fail-safe, but a reliability hit). It also holds two concurrent TLS heaps.
- Fix: raise the hub stack to 16 KB and log the high-water mark. Better, post decisions from a separate short-lived task, or keep one keep-alive connection for POSTs.

**M-3 (Medium) ✔ An SD write failure can restore a stale config, including a revoked token.**
- `config_store::save()` ignores `writeSd()`'s result and returns only the NVS result (`firmware/src/storage/config_store.cpp:97-101`).
- `load()` prefers the SD copy (`:75`).
- If the SD write fails (card full, removed or write-protected), the next boot silently restores the old SD config. That includes the previous pairing token after "new pairing token", so a revoked token becomes valid again.
- Fix: put a monotonically increasing `gen` (and a CRC) in both copies and load the newest valid one. Surface SD write failure in the UI.

**M-4 (Medium) ◦ Unbounded growth during chat.**
- `s_reply += e.text` grows for the whole reply (`ui/chat.cpp:838`).
- `chatlog::append` then makes a `std::vector` of twice that size (`storage/chatlog.cpp:87-92`).
- `trim()` recomputes `transcriptChars()` over all labels on every streamed event (`chat.cpp:209-222`), which is O(n²).
- The transcript is capped by characters, not by LVGL object count. With `LV_USE_ASSERT_MALLOC`, LVGL pool exhaustion hangs the UI until the watchdog fires.
- Fix:
  - cap `s_reply` and flush it in pieces;
  - keep a running character count;
  - cap the number of child labels, for example 200.

**M-5 (Medium) ◦ Heap churn in network paths.**
- `target(now)` is rebuilt about 50 times a second in the hub loop (`hub_client.cpp:262`, sleep 20 ms at `:273`). Each call builds about 6 `String`s.
- Relay and hub HTTP bodies are read one byte at a time and appended to an Arduino `String` (`relay_client.cpp:292,307,358,365,426,433`; `readLine` `:112`).
- Fix: cache the target behind a config generation counter. Read with `read(buf,n)` into a `reserve()`d or fixed buffer.

**M-6 (Medium) ◦ loopTask stack is left at the 8 KB default.** It carries a 2 KB `serializeConfig` buffer (`config_store.cpp:98`), a 769 B line buffer (`app/approvals.cpp:158`), ArduinoJson documents, FatFs and LVGL rendering. Fix: `SET_LOOP_TASK_STACK_SIZE(16 * 1024)` and report high-water marks in `/api/v1/health`.

**M-7 (Low) ✔ The second LVGL draw buffer is wasted, and allocation is unchecked.**
- Two internal DMA buffers are allocated (`ui/port.cpp:34-35`), but flushing is synchronous, so double buffering buys nothing.
- There is no NULL check before `lv_display_set_buffers`.
- Fix: drop to one buffer (frees 15 KB of internal RAM), or move to DMA flush with `lv_display_flush_ready` from the completion callback. Check both allocations either way.

**M-8 (Low) ◦ The device allocates request bodies before checking auth.**
- `collectBody` mallocs up to 8 KB per request before any auth check (`api/server.cpp:35-54`).
- There is no `index + len <= total` guard before `memcpy`. The library ensures this today, but nothing here checks it.
- The legacy `/status` POST is unauthenticated when enabled (`server.cpp:156-171`).
- Fix: check auth when `index == 0`, and bound-check before copying.

**M-9 (Info) ◦ Long-running Python services are bounded.**
- The hub event ring, approvals (`MAX_PENDING`), tasks, conversations and `last_ts` are all capped.
- Exception: relay threads are unbounded, with no socket timeout (see P-3).

### 1.4 Prioritised tuning plan

1. Fix M-1 (memory-safety bug).
2. Raise the hub stack and add high-water-mark reporting for all tasks (M-2, M-6).
3. Use one draw buffer (M-7); move `pending[4]` to PSRAM.
4. Use block reads and cache `target()` (M-5).
5. Bound chat growth (M-4).
6. Add a PSRAM-backed ArduinoJson allocator for large documents.

---

## 2. Performance evaluation

**P-1 (Medium) ◦ SD I/O runs on the UI task while holding the SPI mutex the display also uses.**
- Logger and chat-log flushes run every 3 s (`ui/ui.cpp:1176-1181`).
- `appendRolling` does exists/open/size/close/open (`storage/logger.cpp:77-106`) and renames 9 files at 1 MB.
- Display flush takes the same mutex (`ui/port.cpp:17`), so the UI freezes for hundreds of ms when a log rolls.
- SD removal is never detected after mount (`storage/sdcard.cpp:50-62`), so every flush retries with SPI timeouts while holding the bus. Several in a row approach the 8 s watchdog (`board/watchdog.cpp:8`).
- Fix: a low-priority storage task fed by a queue. Mark the card failed on an I/O error and back off.

**P-2 (Medium) ◦ A full TLS handshake for every short call.**
- Every chat message, transcription, task operation, hub decision and health post opens a new TLS connection with `Connection: close` (`relay_client.cpp:215,272,330,397`; `hub_client.cpp:105,165,185`).
- On an ESP32-S3 that is about 1–3 s per call.
- For approvals, this delay sits between the Y press and the hub learning the decision.
- `kHubDecisionMarginMs = 8000` (`core/approvals.h:31`) reserves time for it, so a slow handshake can land after hub expiry. That is fail-safe, because the hub refuses and the terminal prompts.
- Fix: one keep-alive TLS connection for POSTs, or send decisions on the existing stream as an upstream message.

**P-3 (Medium) ◦ The internet-facing relay has no socket timeouts and unbounded threads.**
- `ThreadingHTTPServer` with `daemon_threads` (`host/agentdeck_relay.py:795-796`) sets no handler `timeout`.
- A slowloris client, or a body shorter than `Content-Length` (`rfile.read(length)`, e.g. `:492`, `:643`, `:684`), pins a thread forever. That is cheap memory exhaustion of the home server.
- Fix:
  - `Handler.timeout = 20`;
  - a semaphore cap on concurrent handlers, for example 64;
  - a per-token cap on long-polls.

**P-4 (Low) ◦ Hub stream starvation.** `sendDecisions` can block for about 27 s per decision without refreshing `lastByte`, while the idle timeout is 45 s (`hub_client.cpp:22`). Two decisions in a row drop the stream. Fix: refresh `lastByte` after sends, as `sendHealth` already does (`:268`).

**P-5 (Low) ✔ Busy-waits in the UI task.** `while (mic::state()==Recording) delay(5)` in `reason.cpp:33` and `chat.cpp:665`. These are bounded to one 20 ms frame, but they still block LVGL. The OTA mutex is held across flash writes (`app/ota.cpp:118-127`) ◦, so UI calls to `ota::state()` stall during upload.

**P-6 (Info) Watchdog.**
- The task WDT is 8 s with panic on loopTask and core-0 idle (`board/watchdog.cpp:8-17`).
- The long legitimate operations (mic level test, SD format) feed or pause it.
- The remaining risk is SD timeouts (P-1).
- Margins have not been measured on hardware: there is no instrumentation of maximum loop time. Recommendation: record the maximum `loop()` duration and expose it in `/health`.

**P-7 (Info) Host hook latency.**
- LAN status events can each block Claude Code for up to 1 s (`agentdeck_hook.py:49,371`) ◦. Hub status events are forked off.
- If the hub has no device, an approval returns 503 within about 7 s, after which the terminal prompts.
- Otherwise the worst case is `timeout_s + 5` (default 65 s) before the terminal prompt. This is by design and documented.

**P-8 (Info) OTA path.**
- Streamed writes, `esp_ota_end` validation and rollback through `verifyRollbackLater()` → `mark_valid` (`app/ota.cpp:16`, `:234-235`) are correct.
- "Healthy" means only 30 s up with Wi-Fi, or 90 s without (`core/ota.h:45-46`, `core/ota.cpp:52`). The API server, hook path and UI loop are never exercised, so a build that boots but cannot serve approvals is marked valid.
- Fix: gate `mark_valid` on a self-test (API loopback, at least N UI loop ticks, LVGL alive).

**P-9 (Info) Relay and hub scalability.**
- Single process, one `Condition` lock, about one thread per connection.
- Adequate for one user with a few machines. Not designed for multiple tenants, which matches the product.

---

## 3. Safety evaluation (the core promise)

Promise under test: no allow without Y or a 1 s hold, never a tap, and any error or timeout gives no decision.

### What holds (verified)
- **One place decides.** `approvals::decide()` is called only from `ui.cpp:875` (`decideFront`). `decideFront` is reached only from:
  - the Y/N key (`modalInput`, `ui.cpp:854-863`);
  - a Deny tap (`ui.cpp:383-387`);
  - a completed hold (`tickHold`, `ui.cpp:953-957`).
- **No API path decides.**
  - The device HTTP API has no decide endpoint (`api/server.cpp:482-500`).
  - The serial console has no approve command (`app/console.cpp`).
- **Decisions are bound to an id.** `ApprovalQueue::decide` only acts on the current front and requires its id (`core/approvals.cpp:274-277`). A swap between render and keypress makes `decide` fail with "That request already ended".
- **Hold to approve is sound.**
  - The hold is reset whenever the front changes (`ui.cpp:655-657`).
  - Presses inside the 500 ms guard are discarded rather than deferred (`core/approvals.cpp:336-341`).
  - A finger already on the screen at wake is swallowed (`ui.cpp:966-974`).
- **The hub is strict.** It accepts decisions only from the device token. It refuses after expiry (it ticks before checking) and accepts only the first decision (`host/agentdeck_hub.py:268-287`).
- **The hook fails closed.**
  - It returns allow only when the target answers `allow` for the id it just created (`agentdeck_hook.py:419-443`).
  - Every exception, non-2xx, `expired`/`cancelled` and signal path gives no output (`:445-450`, `:488-506`).
  - Nothing is cached or replayed.
- **Deny-reason window.** It only delays when the hook learns of a *deny*. It is capped at the approval timeout plus 2 s (LAN) or minus 8 s (hub) (`core/approvals.cpp:280-289`). It cannot convert anything into an allow.

### Findings

**S-1 (High) ✔ Continuous typing approves: the 500 ms guard does not need a pause in typing.**
- `modalInput` ignores Y/N only while `now - s_modalShownMs < 500` (`ui/ui.cpp:859-862`). Keys inside the guard are dropped, but the guard is never restarted by them.
- Key routing gives the approval modal priority over chat text entry, the deny-reason editor, settings and the wizard (`ui.cpp:988-1023`, approval check at `:1005`).
- Scenario A: the user is typing a chat message or `/task` prompt. An approval pops up. The first `y` typed 500 ms or more later approves it.
- Scenario B, the most natural case: the user presses **N** on approval A and starts typing a reason ("you should use…"), with approval B queued. B immediately takes the screen (`refreshApproval` → `reason::finishNow()`, `ui.cpp:653-656`), and the reason keystrokes now go to B's modal.
- The OTA prompt has the same pattern (`ui.cpp:1009-1013`), so a firmware install can also be confirmed by typing (see SEC-2).
- Impact: an approval that is not deliberate, which is exactly what the product promises can't happen. `n` is more common in English than `y`, so most accidents deny, but `y`-first words ("you", "yes", "yarn", "yaml") are common.
- Fix, any one of these, preferably the first two together:
  - (a) restart the guard on every keypress, so a modal arms only after 500–800 ms with no key input;
  - (b) after any typing in the 2 s before the modal appeared, require a double-press or a 1 s hold of Y;
  - (c) when the modal steals focus from a text field, show it disarmed until a non-letter key (trackball click) arms it.
- Add a native unit test for the guard state machine (move the guard into `core/`).

**S-2 (High) ✔ Device-started tasks honour project and local permission rules and hooks.**
- `TaskManager.command()` passes `--setting-sources project,local` (`host/agentdeck_tasks.py:172-174`).
- With those sources, Claude Code applies:
  - the repo's `.claude/settings.json` and `.claude/settings.local.json` `permissions.allow` rules;
  - its own hooks (a `PreToolUse` or `PermissionRequest` hook can return allow);
  - MCP enablement.
- Allowed tools never reach the AgentDeck `PermissionRequest` hook, so the device is never asked.
- `.claude/settings.local.json` accumulates "always allow" rules from normal interactive use.
- Project areas (`project_roots`, `agentdeck_tasks.py:118-143`) make every subfolder a task target, including cloned third-party repos that ship their own `.claude/` config.
- The module docstring ("Nothing is pre-approved and nothing is skipped", `agentdeck_tasks.py:4-8`) is therefore not true in general. The PRD promise that tasks go through the device is conditional on repo contents.
- Also unverified: `--permission-mode manual` (`:172`) is not a mode name I can confirm in current Claude Code (`default`, `acceptEdits`, `plan`, `dontAsk`, `bypassPermissions`). If the CLI rejects it, tasks fail closed. If it is silently mapped, behaviour is undefined. Verify against the pinned CLI version.
- Fix:
  - `--setting-sources ""`, with only the injected `--settings`;
  - `--strict-mcp-config` with no MCP config;
  - an explicit `--permission-mode default`;
  - refuse, or warn on the device, when the project contains `.claude/settings*.json` with `allow` rules or hooks;
  - document that a project area means trusting every repo in it.

**S-3 (High; also SEC-1) ✔ The LAN decision channel is unauthenticated plaintext.**
- The hook accepts whatever JSON the host at `http://agentdeck.local:8080` returns (`agentdeck_hook.py:426-443`; default URL `install.py:39`).
- An attacker on the LAN (mDNS reply race, ARP spoofing, rogue AP) can answer `{"decision":"allow"}` to any approval, with no physical action at all.
- Fix (any of):
  - (a) the device returns `HMAC(token, approval_id ‖ decision ‖ created)` and the hook verifies it;
  - (b) TLS with a pinned self-signed device certificate set at pairing;
  - (c) on the LAN path, default to the hub when one is configured. Warn at install when only `http://` is configured.

**S-4 (Medium) ✔ Truncated content can be approved.**
- The approval detail is clipped to 1 KB and the summary to 160 chars, with a trailing "..." (`agentdeck_hook.py:52-53,234,254,275`; device `kDetailLen` `core/approvals.h:17`).
- A long Bash command whose harmful tail lies past the cut (or after padding with whitespace or comments) is shown only as its harmless head, and Y approves the whole thing.
- Fix: when truncated, show "N bytes not shown" in red. Either disable device Allow (the user answers in the terminal) or require scrolling to the end.

**S-5 (Medium) ◦ Device-token holders and the hub itself can approve.** `/decision` trusts the device token. `via` is self-reported and never enforced (`agentdeck_hub.py:281-282`). The same token can start tasks (`agentdeck_relay.py:621-627`), so a leaked device token means "start a task and approve it": remote code execution on any runner. See SEC-4.

**S-6 (Low) ✔ Hub approvals use the full timeout from local receipt.** `createFromHub` stamps `createdMs = now` with the hub's `timeout_s` (`app/approvals.cpp:86-96`). After a reconnect backlog, the device countdown can show time the hub no longer has. This is fail-safe (the hub returns 409 or expired, and the terminal prompts), but the user may press Y on something already dead. Fix: the hub sends `remaining_ms`.

**S-7 (Info) Failure modes.**
- Watchdog reset: pending approvals vanish and hooks hit 404 or a timeout, so no decision. Safe.
- Power loss mid-decision: same.
- OTA rollback: covered by the bootloader, but see P-8.
- SD errors: decisions are still made, but the decision log is lost silently (P-1, M-3).

---

## 4. Security evaluation

### Threat model summary

| Surface | Exposure | Auth |
|---|---|---|
| Device HTTP API | LAN, plaintext :8080, all interfaces including the soft-AP | One bearer token, shared by hooks, OTA and the legacy API |
| Relay and hub | Internet via Tailscale Funnel; binds 127.0.0.1:8788 | Device token, per-machine hook tokens, runner tokens; constant-time compare (`agentdeck_relay.py:363-374`) |
| STT service | 127.0.0.1, no auth | none |
| USB serial console | physical | none (prints the device token: `app/console.cpp:51`) |
| Soft-AP pass-through | RF nearby, while a sign-in session is on | WPA2, 8-digit numeric PSK |

### Findings

**SEC-1 (High).** See S-3: an unauthenticated decision channel on the LAN. Also, the device token is sent in cleartext on every LAN status event (`agentdeck_hook.py:149-151`).

**SEC-2 (High) ✔ Unsigned OTA, with an attacker-chosen version shown.**
- `POST /api/v1/ota` needs only the shared LAN token plus an MD5 (`api/server.cpp:384-411`; `app/ota.cpp:72-137`).
- There is no signature and no Secure Boot.
- The confirmation dialog shows the `X-Firmware-Version` header, not the image's `esp_app_desc_t` (`app/ota.cpp:92-96`, `ui/ui.cpp:914-918`).
- Downgrades are allowed.
- Anyone who has sniffed the token (SEC-1) can stage arbitrary firmware labelled "1.4.2", and with S-1 it can be confirmed by typing.
- Fix:
  - sign images (ECDSA P-256 over SHA-256, verified before `esp_ota_set_boot_partition`, or IDF Secure Boot v2 with flash encryption for production);
  - display the version from the image's app descriptor;
  - refuse downgrades unless forced on the device;
  - use a separate OTA credential.

**SEC-3 (High) ◦ Relay chat can read and send out secrets.**
- `READ_ONLY_TOOLS = "Read,Grep,Glob,WebSearch,WebFetch"` are pre-approved with `dontAsk`, and the working directory is `~` (`agentdeck_relay.py:97,399-404`).
- A prompt injection in a search result or fetched page can `Read` `~/.config/agentdeck-relay/config.json` (all hook, runner and device tokens), the systemd `env` file (`CLAUDE_CODE_OAUTH_TOKEN`) or `~/.ssh/*`, and send them out through a `WebFetch` URL.
- With the device token the attacker gets task start plus approve (SEC-4): code execution on every runner.
- Fix:
  - run chat in an empty sandbox directory, with deny rules for `Read(~/.config/**)`, `Read(~/.ssh/**)` and the env file;
  - drop `WebFetch`, or restrict it to a domain allowlist;
  - move tokens out of the readable home tree (systemd `LoadCredential`).

**SEC-4 (Medium) ◦ Token roles: one device token does everything.**
- Role separation between hook and runner tokens versus the device token is correct: hooks cannot reach `/decision`, `/api/v1/stream` or `/v1/tasks` (`agentdeck_relay.py:534-536,580-582,621`).
- But the single device token covers decisions, the stream, chat, tasks and usage.
- Hook tokens can also spoof `host`/`project` on events and approvals, and can loop create/cancel with no per-token rate limit (`agentdeck_hub.py:117-189`). That enables social engineering and display spam.
- Revoked tokens stay valid until restart (`agentdeck_relay.py:834,854,925`).
- Fix:
  - split the decide/stream credential from the chat/tasks credential;
  - stamp `host` from the token name;
  - per-token rate limits;
  - reload tokens on SIGHUP or on file change.

**SEC-5 (Medium) ✔/◦ Relay rate limiting trusts the client and can lock everyone out.**
- `client_key()` uses the *first* `X-Forwarded-For` entry (`agentdeck_relay.py:452-454` ✔), which a client can forge if Funnel appends to rather than replaces the header. This needs confirming against Tailscale.
- `GLOBAL_FAIL_LIMIT = 30` (`:157`) is checked before token identification (`:267`), so anyone can trigger a global lockout, including the device stream. That fails safe (the terminal prompts), but it is a denial of service.
- Fix: key on the right-most proxy-added entry. Never apply the global lock to requests carrying a valid token.

**SEC-6 (Medium) ✔ Soft-AP pass-through: weak PSK and the API is reachable.**
- The PSK is 8 random decimal digits (`net/portal.cpp:225`), about 26.6 bits. A captured WPA2 handshake falls to an offline search of 10⁸ candidates in minutes on a GPU.
- A joined attacker gets NAT onto the hotel network under the user's paid sign-in, and can reach the device API on 172.31.254.1:8080. `/api/v1/health` (MAC, IP, hostname, battery) is reachable unauthenticated there.
- The session closes only on sign-in detection, or by hand in forced or test mode.
- Fix:
  - a 12+ character alphanumeric PSK (shown as a QR code);
  - a hard session timeout (for example 10 min);
  - bind the API server to the STA interface only, or reject requests from the AP subnet;
  - WPA3-SAE where phones support it.

**SEC-7 (Medium) ◦ `--setting-sources project,local` doubles as a code-execution vector.** See S-2: a third-party repo in a project area can run hooks and MCP servers on the relay or runner when the device starts a task there.

**SEC-8 (Low) ✔ Unauthenticated info endpoints.** The device `/api/v1/health` (`api/server.cpp:475-480`) reveals MAC, IP, battery, versions and reset reason. The relay `/api/v1/health` reveals whether a device is online ◦. Fix: authenticate them, or reduce them to `{ok, version}`.

**SEC-9 (Low) ◦ Client-side secret hygiene.**
- `install.py --token` exposes the token in `ps` and shell history (`install.py:278`).
- `~/.agentdeck/` and `hook.log` use the default umask (`install.py:210,265`; `agentdeck_hook.py:119`).
- `AGENTDECK_URL`/`TOKEN`/`CONFIG` env overrides (`agentdeck_hook.py:103-108`) let project settings redirect approvals to a server that answers allow.
- Fix:
  - read the token from stdin;
  - create the directory as 0700;
  - ignore env overrides while running as the `PermissionRequest` hook.

**SEC-10 (Low) ◦ Robustness of input parsing.**
- Deeply nested JSON raises `RecursionError`, which the `except ValueError` handlers do not catch (`agentdeck_relay.py:492-495,643-645`). It is authenticated-only and kills just that connection.
- Security checks use `assert` (`agentdeck_tasks.py:166,176`), which is stripped under `python -O`.
- Fix: catch `RecursionError`; replace the asserts with explicit checks.

**SEC-11 (Low) ◦ Project areas follow symlinks.** `os.path.isdir` follows links (`agentdeck_tasks.py:135`), so a symlink to `~` or `/` inside a project area becomes a task target. Names are otherwise allowlist-resolved with `NAME_RE` and `realpath` (`:145-152`), so the device cannot send a path, and no traversal was found. Fix: skip symlinks, or require `realpath` to stay under the root.

**SEC-12 (Info) What holds up.**
- `claude` argument lists, never a shell, with `--` before the prompt (`agentdeck_relay.py:409`, `agentdeck_tasks.py:176`).
- Model names checked by regex and allowlist.
- Bodies capped at 8 KB and audio at 960 KB.
- Tokens are 32 characters from 62.
- TLS to the relay is pinned to bundled root CAs on the device (`hub_client.cpp:93`, `relay_client.cpp:185`) and uses the default context in Python.
- Config files are 0600.
- No secrets anywhere in the 25-commit history (scanned for `tskey-`, `sk-ant-`, `ghp_`, AWS keys, PEM keys and long token literals; only test fixtures matched).
- Personal hostnames appear in `tools/deploy_relay.sh:5,9`, `README.md:138` and `host/tests/test_runners.py:199`. They are not secrets, but scrub them before publishing.

**SEC-13 (Info) Privacy, i.e. what leaves the device or host.**
- The LAN carries tool names, the first 160 chars and 1 KB of tool input, after regex secret-masking that is best-effort only.
- The hub additionally receives the first line of each prompt and of Claude's last message (`agentdeck_hook.py:295,302`), and on-device voice audio goes to the self-hosted STT.
- Chat goes to Anthropic through the relay's `claude`.
- None of this is disclosed in a privacy notice. A market product needs one.

**Supply chain.**
- **SC-1 (Medium):**
  - `platformio.ini:21` pulls the platform zip by URL with no checksum;
  - the pioarduino toolchains come from a personal GitHub "registry" release (`pioarduino/registry`) ✔;
  - `deploy_relay.sh:26-29` pins pip versions without hashes and runs `pip install --upgrade pip` unpinned ◦;
  - the Whisper model is downloaded at deploy time.

  Fix: vendor or mirror the toolchain with SHA-256 checks, `pip --require-hashes` with a lock file, and pinned model revisions.
- **SC-2 (Low):** see §0 (build breaks behind TLS proxies).
- Host Python is standard library only; `tools/provision.py` needs pyserial, which is unpinned.

---

## 5. Market readiness

**MR-1 (High) Regulatory, radio.**
- The T-Deck Plus contains an ESP32-S3 (2.4 GHz Wi-Fi/BLE), an SX1262 LoRa radio (`docs/PRD.md:60`, 915 MHz) and a GNSS receiver.
- Selling it as an "AgentDeck" product makes the seller responsible for:
  - FCC Part 15 (15.247 for Wi-Fi, and LoRa at 902–928 MHz);
  - ISED;
  - CE/RED (EN 300 328, EN 300 220 — note that 915 MHz is **not** legal in the EU, where 868 MHz is required);
  - UKCA.
- Whether LilyGO's module grants carry over must be checked: the ESP32-S3 module may be pre-certified, but the SX1262 front end and the finished assembly need their own assessment.
- The firmware never transmits on LoRa. It only initialises the chip and sleeps it (`board/board.cpp:118-127`). That helps, but does not remove the intentional-radiator classification of the hardware.
- The v1.5 "LoRa fallback" roadmap (`docs/PRD.md:400`) would need region-locked frequency plans.
- The soft-AP feature makes the device an access point, which affects DFS and channel rules per region.

**MR-2 (High) Regulatory, battery and safety.**
- A 2000 mAh Li-ion cell (`docs/PRD.md:62`) requires UN 38.3 test reports for shipping, IEC 62368-1 or IEC 62133-2 for the pack, and WEEE and battery-directive labelling in the EU.
- The firmware has no charge, temperature or low-battery cutoff logic; it only reads voltage. This depends on the board's charger IC, which should be confirmed and documented.

**MR-3 (Medium) Legal and docs gaps.**
- There is no `LICENSE`, and no third-party notices for LVGL (MIT), LovyanGFX (FreeBSD), RadioLib (MIT), ArduinoJson (MIT), ESPAsyncWebServer (LGPL-3.0, which needs relinking provisions for a distributed binary) or the Montserrat font (OFL).
- There is no privacy notice (SEC-13), no user-facing threat model or trust statement, and no recovery or factory-reset procedure for lost tokens.
- `agentdeck_tasks.py:4-8` overstates the guarantees (S-2).

**MR-4 (Medium) Test coverage gaps.**
- There is no CI (`.github/` is absent), so the 85 native and 192 host tests run only by hand, and one is broken (§0).
- None of the following is covered:
  - UI input routing and guard behaviour (S-1). It lives in `ui/`, which is not in the native build;
  - `reason.cpp` voice lifecycle (M-1);
  - SD failure injection;
  - OTA end to end with a bad signature (no signing exists);
  - relay slowloris or concurrency;
  - task settings isolation (S-2).
- Fix: add GitHub Actions running the native tests, pytest and `pio run`. Move the modal guard logic into `core/` so it is unit-tested.

**MR-5 (Medium) Operational risks.**
- Single-user design: the relay holds every machine's tokens in one file.
- Revoking a token needs a restart.
- No log rotation is documented for the relay.
- Soak results exist only as a tool (`tools/soak.py`), not as recorded evidence in the repo.
- Hardware acceptance per milestone is claimed (tags `m0`–`m6` are referenced in CLAUDE.md), but **no tags exist in the repository**, so this audit could not verify that release gate.

**MR-6 (Low) Release engineering.** The `tdeck-badimage` env (`platformio.ini:44-52`) aborts on purpose. It must be excluded from any release pipeline (consider guarding it behind an explicit environment variable).

---

## Consolidated finding list

| ID | Sev | Title | Primary ref |
|---|---|---|---|
| S-1 | High | Continuous typing approves (500 ms guard not reset by keypresses); OTA prompt too | `firmware/src/ui/ui.cpp:853-863, 1009-1013` |
| S-2 / SEC-7 | High | Tasks load project/local settings, so allow rules and hooks bypass the device | `host/agentdeck_tasks.py:172-174` |
| S-3 / SEC-1 | High | Unauthenticated plaintext LAN decision channel | `host/agentdeck_hook.py:426-443` |
| SEC-2 | High | Unsigned OTA; version label chosen by the uploader; downgrades allowed | `firmware/src/app/ota.cpp:72-137` |
| SEC-3 | High | Relay chat Read + WebFetch from `~` lets secrets leak | `host/agentdeck_relay.py:97,399-404` |
| M-1 | High | Use-after-free of the mic buffer during transcription | `firmware/src/ui/reason.cpp:31-39` |
| M-2 | High | Nested TLS on the 8 KB hub stack | `firmware/src/net/hub_client.cpp:232-267,331` |
| MR-1/2 | High | Radio and battery certification not addressed | `docs/PRD.md:60-62` |
| S-4 | Medium | Truncated commands can be approved | `host/agentdeck_hook.py:52-53,254,275` |
| S-5 / SEC-4 | Medium | One device token does decide + tasks; `via` not enforced | `host/agentdeck_hub.py:268-287` |
| SEC-5 | Medium | XFF-trusting limiter; global lockout | `host/agentdeck_relay.py:157,267,452-454` |
| SEC-6 | Medium | 8-digit soft-AP PSK; API on the AP interface | `firmware/src/net/portal.cpp:225-241` |
| M-3 | Medium | SD save failure restores a stale config or token | `firmware/src/storage/config_store.cpp:97-101` |
| M-4 | Medium | Unbounded chat strings; O(n²) trim | `firmware/src/ui/chat.cpp:209-222,838` |
| M-5 | Medium | Byte-wise `String` reads; `target()` rebuilt every 20 ms | `firmware/src/net/relay_client.cpp:292-433` |
| M-6 | Medium | loopTask 8 KB, no high-water marks | `firmware/src/main.cpp` |
| P-1 | Medium | SD I/O on the UI task under the SPI mutex; no runtime SD failure detection | `firmware/src/ui/ui.cpp:1176-1181` |
| P-2 | Medium | Full TLS handshake per call, including decisions | `firmware/src/net/hub_client.cpp:165` |
| P-3 | Medium | Relay: no socket timeouts, unbounded threads | `host/agentdeck_relay.py:795-796` |
| SC-1 | Medium | Unhashed toolchain and pip dependencies | `firmware/platformio.ini:21`, `tools/deploy_relay.sh:26-29` |
| MR-3/4/5 | Medium | No LICENSE or notices, no CI, no tags, no privacy notice | repo root |
| S-6 | Low | Hub approvals restart their countdown on the device | `firmware/src/app/approvals.cpp:86-96` |
| M-7 | Low | Wasted second draw buffer; unchecked allocations | `firmware/src/ui/port.cpp:34-35` |
| M-8 | Low | Body allocated before auth; legacy `/status` unauthenticated | `firmware/src/api/server.cpp:35-54,156` |
| P-4 | Low | Hub stream starved during decision sends | `firmware/src/net/hub_client.cpp:22,264` |
| P-5 | Low | Busy-waits; OTA mutex held across flash writes | `firmware/src/ui/reason.cpp:33` |
| SEC-8..11 | Low | Info endpoints, client secret hygiene, parsing robustness, symlinked areas | see §4 |
| SC-2 | Low | pioarduino overrides CA env vars | `penv_setup.py:916-918` |
| test | Low | Broken SIGTERM test (test bug) | `host/tests/test_hook.py:312-319` |

## Go / no-go

**No-go** for a market release.

**Conditional go for a private beta** once S-1, S-2, M-1 and SEC-3 are fixed, if:
- users are told to use the hub (TLS) path rather than LAN `http://`;
- OTA is restricted to USB until signing lands.

A full go requires:
- all High items fixed and re-verified on hardware;
- a reproducible `pio run` RAM/flash report attached;
- CI green;
- the certification plan in MR-1 and MR-2 underway.
