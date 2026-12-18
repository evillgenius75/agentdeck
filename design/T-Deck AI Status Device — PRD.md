# T-Deck AI Status Device — PRD

Nov 25, 2026 · @Eddie

## Overview

AgentDeck (working name) turns a LilyGO T-Deck Plus into a desk-side status console for Claude Code. It shows what every agent session is doing, alerts when one needs you, and lets you approve or deny tool requests from its keyboard.

**Problem.** Long-running agent sessions stall silently on permission prompts or finish while you are in another window. You only find out by checking the terminal.

**Vision.** A glance at the desk tells you which sessions are working, which are blocked, and which are done. A keypress unblocks them.

### Goals (v1)

- Show live state for up to 8 concurrent Claude Code sessions on the same LAN.
- Alert within 1 second when a session needs input (screen flash + tone).
- Approve or deny Claude Code permission requests from the device, with a safe fallback to the terminal prompt.
- Zero-install device setup: Wi-Fi and pairing done on the device with its keyboard.
- Keep the HTTP API compatible with the existing Pi Zero status display, so both can run from the same hooks.

### Non-goals (v1)

- Typing prompts or chatting with Claude from the device.
- Running any model on the device.
- Access from outside the LAN (no cloud relay).
- LoRa/Meshtastic transport (planned for v2; see Roadmap).
- Support for agents other than Claude Code (the API stays generic so they can be added later).

## Users and use cases

The primary user is a single developer running several Claude Code sessions on one or more machines on a home LAN. The device sits on the desk within arm's reach.

| ID | User story | Priority |
| --- | --- | --- |
| US-1 | As a developer, I see every active session, its project and its state at a glance. | P0 |
| US-2 | When a session needs my input, the device beeps and flashes so I notice from across the room. | P0 |
| US-3 | When Claude asks permission to run a tool, I can read what it wants and press Y or N on the device. | P0 |
| US-4 | If I ignore an approval, Claude falls back to the normal terminal prompt and never hangs or auto-approves. | P0 |
| US-5 | I set up Wi-Fi and pair the device using only its keyboard and screen. | P0 |
| US-6 | I scroll between sessions with the trackball and open one for detail (last tool, last message, elapsed time). | P1 |
| US-7 | I set volume and quiet hours so it doesn't beep at night. | P1 |
| US-8 | When a session finishes, I see it marked done with how long it ran. | P1 |
| US-9 | I update the firmware over Wi-Fi without plugging in USB. | P2 |
| US-10 | Other tools (scripts, CI jobs) post status to the device with curl. | P2 |

## Hardware platform

Target: LilyGO T-Deck Plus, 915 MHz variant, with a 128 GB microSD card. Specs below are from the [LILYGO product page](https://lilygo.cc/products/t-deck-plus-meshtastic).

| Component | Part / spec | Used in v1 |
| --- | --- | --- |
| MCU | ESP32-S3FN16R8, dual-core LX7, 16 MB flash, 8 MB PSRAM | Yes |
| Display | 2.8" ST7789 SPI IPS LCD, 320 × 240 | Yes |
| Keyboard | QWERTY, read over I2C from a co-processor | Yes (Y/N, setup, navigation) |
| Trackball | 4 directions + press | Yes (scroll, select) |
| Speaker | Onboard | Yes (alert tones) |
| Microphone | Onboard | No |
| Storage | microSD | Yes (config, logs, assets) |
| Wireless | 2.4 GHz Wi-Fi, Bluetooth 5 LE | Wi-Fi only |
| LoRa | SX1262, 915 MHz | No (v2) |
| GPS | Onboard module | No (keep powered off) |
| Battery | 2000 mAh Li-ion | Yes (level shown) |

### Constraints for the build

- **Pins and peripheral init come from LilyGO's official repo** ([Xinyuan-LilyGO/T-Deck](https://github.com/Xinyuan-LilyGO/T-Deck)), not from memory. Copy its pin header and board power-on sequence into `board/pins.h` and cite the source commit.
- **Shared SPI bus.** The display, SD card and LoRa radio share one SPI bus. At boot, drive every chip-select high before initialising any device, or the bus locks up.
- **SD card format.** FAT32. The firmware must show a clear on-screen error if the card is missing or exFAT, then continue with defaults from NVS.
- **GPS and LoRa radio.** Hold both in their lowest-power state in v1 to save battery.
- **Memory.** Put LVGL draw buffers and the session store in PSRAM. Keep internal SRAM for Wi-Fi and the network stack.

## System architecture

&#91;embedded content: system architecture · host, LAN, device\]

Every hook event goes over HTTP to the device's API. Approval decisions travel back on the same long-poll, and the only way to produce one is the device keyboard.

### Firmware components

| Component | Responsibility |
| --- | --- |
| `board/` | Pins, power-on sequence, SPI bus init and mutex, battery reading (from LilyGO's reference code) |
| `net/` | Wi-Fi manager, reconnect, mDNS, NTP |
| `api/` | Async HTTP server, routes, auth, request validation |
| `core/` | State store: sessions, state machine, approval queue. Pure C++, no Arduino calls, unit-tested on the host |
| `ui/` | LVGL screens, theme, status bar, toasts |
| `input/` | Keyboard and trackball drivers, mapped to UI events |
| `audio/` | I2S tone and WAV playback |
| `storage/` | SD mount, config load/save, NVS mirror, rolling logs |

### Threading rules

- The UI task (core 1) is the only code that touches LVGL.
- Network and API handlers run on core 0 and talk to the state store through a mutex-protected API.
- The state store posts change notifications to the UI task over a FreeRTOS queue.
- No handler blocks: long-polls are answered asynchronously when the approval is decided or times out.

### Tech stack

| Layer | Choice |
| --- | --- |
| Build | PlatformIO, Arduino-ESP32 core 3.x |
| Display driver | LovyanGFX, configured from LilyGO's ST7789 settings |
| UI | LVGL 9 |
| Web server | ESPAsyncWebServer + AsyncTCP (a maintained fork) |
| JSON | ArduinoJson 7 |
| Audio | ESP-IDF I2S driver, 16 kHz mono WAV |
| Storage | SD (FAT32) + Preferences (NVS) |
| Tests | PlatformIO `native` env with Unity; pytest for the host program |
| Host program | Python 3.9+, standard library only |

### Repo layout

```
agentdeck/
  firmware/
    platformio.ini        # envs: tdeck, native
    src/  board/ net/ api/ core/ ui/ input/ audio/ storage/  main.cpp
    test/                 # native unit tests for core/ and api/ parsing
    data/                 # default config, tone WAVs (copied to SD)
  host/
    agentdeck_hook.py
    install.py  uninstall.py
    tests/                # pytest
  tools/
    simulate.py  smoke.sh  soak.py
  docs/
    PRD.md  api.md  test-checklist.md
  CLAUDE.md               # build, flash and test commands; rules from this PRD
```

## Functional requirements

Requirement IDs (FR-x.y) are referenced by the milestones and tests below. "Must" items are v1 scope.

### FR-1 Networking

- FR-1.1 Must join a saved Wi-Fi network at boot. Up to 3 networks can be saved; try them in order of last success.
- FR-1.2 Must reconnect automatically after a drop, with backoff of 1, 2, 4, then 8 s (capped), and without rebooting.
- FR-1.3 Must advertise `agentdeck.local` over mDNS with an `_agentdeck._tcp` service on port 8080.
- FR-1.4 Must sync the clock over NTP and use the time zone from config.
- FR-1.5 Must show Wi-Fi state and signal strength in the status bar.
- FR-1.6 Sign-in pages (added in v1.2): when the hub can't be reached, the device probes `http://connectivitycheck.gstatic.com/generate_204` (at most once a minute) and tells an open internet, a captive portal and no internet apart. On a portal it beeps, shows "This Wi-Fi needs a sign-in page: press W" and marks the hub icon. Up to 5 networks are saved.
- FR-1.7 Sign-in pass-through (added in v1.2): W then Enter starts a WPA2 soft-AP (`AgentDeck-xxxx`, a new random 8-digit password each time, at most 2 clients, 10 minutes at most) that forwards (NAT) to the joined network and hands out its DNS, with a QR code to join. A phone joining it sees the portal and signs the T-Deck in. The device re-probes every 5 s and turns the AP off 5 s after the internet answers. Device info shows the MAC address for hotels that register devices by MAC. Known limitation in 1.2.4: iPhones associate but don't complete DHCP on the soft-AP (Android works); a 20 MHz channel helped only for the first AP after boot without NAT.

### FR-2 HTTP API (port 8080, JSON, API version v1)

Every mutating request needs `Authorization: Bearer <token>`. GETs on `/api/v1/health` need no token.

| Method | Path | Purpose |
| --- | --- | --- |
| POST | `/api/v1/events` | Hook event from the host. Body: `{"session_id","project","event","tool"?,"message"?,"host"?}`. Updates the session store. |
| GET | `/api/v1/sessions` | All sessions with state, project, last tool, last message, started\_at, state\_since. |
| DELETE | `/api/v1/sessions/{id}` | Remove a session. |
| POST | `/api/v1/approvals` | Create an approval request. Body: `{"session_id","project","tool","summary","detail","timeout_s"}`. Returns `{"id"}` (201). |
| GET | `/api/v1/approvals/{id}?wait=25` | Long-poll for the decision. Returns \`{"decision":"pending |
| DELETE | `/api/v1/approvals/{id}` | Cancel (answered in the terminal instead). Clears the modal. |
| GET | `/api/v1/health` | Firmware version, uptime, free heap, free PSRAM, RSSI, battery %. |
| POST | `/status` | Legacy Pi Zero format `{"state","text","source"}`, mapped to a session named by `source`. No token required, so old hooks keep working; can be disabled in config. |

- FR-2.1 Must reject a missing or wrong token with 401 and an empty body.
- FR-2.2 Must reject bodies over 8 KB with 413 and malformed JSON with 400.
- FR-2.3 Must handle at least 4 concurrent connections, including 2 open long-polls, without blocking the UI.

### FR-3 Session model

A session is keyed by `session_id` (from Claude Code) and holds: project (directory name), host, state, last tool, last message (max 200 chars), started\_at, state\_since.

How hook events change the state:

| Event | New state | Notes |
| --- | --- | --- |
| SessionStart | idle | Creates the session. |
| UserPromptSubmit | working | Resets the elapsed timer. |
| PreToolUse / PostToolUse | working | Sets last tool. |
| Notification | waiting | Sets last message; triggers the alert. |
| Approval created | approval | Opens the approval modal. |
| Approval decided / cancelled | working |  |
| Stop | done | Shows run time. |
| SessionEnd | removed | Removed after 10 s fade. |
| Error (any event with `error`) | error |  |

- FR-3.1 Must hold up to 8 sessions. When full, evict the oldest done or idle session; if none, refuse with 507.
- FR-3.2 Must mark a session stale (greyed out) after 30 min with no events, and drop it after 24 h.
- FR-3.3 Must keep the session store in RAM only; a reboot starts empty.

### FR-4 User interface

Built with LVGL 9 at 320 × 240, landscape. Dark theme. State colours: working = blue, waiting = amber, approval = red, done = green, error = red, idle/stale = grey. Each state also has an icon, so colour is never the only cue.

- FR-4.1 **Status bar** (always visible, 20 px): time, Wi-Fi signal, battery %, count of sessions needing attention.
- FR-4.2 **Home** (default): list of session cards sorted by urgency (approval, waiting, error, working, done, idle). Each card: state icon + colour, project name, state word, elapsed time, last tool or message on a second line. Spinner animation on working cards.
- FR-4.3 **Session detail**: opened by selecting a card. Shows host, session id (short), full last message, last 5 tools with timestamps, run time.
- FR-4.4 **Approval modal**: covers the screen whenever an approval is pending, over any other screen. Shows project, tool name, a summary line (e.g. the shell command or file path), scrollable detail, a countdown, and Allow / Deny buttons labelled with their keys ("Y / hold: allow", "N / tap: deny"). Multiple pending approvals queue oldest first, with a "1 of 3" counter.
- FR-4.5 **Idle screen**: when there are no sessions, show clock, date, IP address and `agentdeck.local`.
- FR-4.6 **Settings**: volume (off, low, medium, high), quiet hours, brightness, screen timeout, show pairing token, saved networks, legacy endpoint on/off, firmware version, reboot.
- FR-4.7 **Setup wizard**: runs at first boot or when no network connects. Steps: scan and choose Wi-Fi, type password, connect, then show the pairing token and URL.
- FR-4.8 **Toasts**: short banners for "Session done", "Wi-Fi lost", "SD card error", auto-dismiss after 3 s.
- FR-4.9 **Touch** (added in M5c): the GT911 touchscreen works alongside the keyboard and trackball. Swipe scrolls lists, the chat and the approval detail; a tap does what Enter does on that row (open a card, choose a setting or network, finish the wizard); a tap on the detail screen goes back; a tap on the chat transcript stops a reply. The touch that wakes the screen does nothing else. Destructive confirmations (factory reset, forget network) still need the Y key.

### FR-5 Alerts

- FR-5.1 Must play a distinct tone for each of: waiting (two short beeps), approval (three rising beeps, repeated every 15 s until answered), done (one soft chime), error (one low tone).
- FR-5.2 Must flash the screen border in the state colour for waiting and approval.
- FR-5.3 Must wake the screen at full brightness on any alert.
- FR-5.4 Must stay silent during quiet hours, but still show and flash.
- FR-5.5 Should store tones as short WAV files on the SD card so they can be swapped, with built-in fallbacks.

### FR-6 Approvals

- FR-6.1 Y approves and N denies the front approval. On the touchscreen, tapping Deny denies, and holding Allow for 1 s approves (a progress fill shows the hold; letting go early cancels). The device must ignore Deny taps and the start of an Allow hold if the modal has been visible for under 500 ms, so a finger already on the screen when it appears can't decide it. Typing must never decide (v1.4.4, audit S-1): Y/N count only after 800 ms with no keypress (from the modal appearing and from every key since), and if a key was pressed in the 2 s before the modal appeared, its keys start locked until a trackball click unlocks them.
- FR-6.1a When part of a request isn't shown on the device (`hidden_bytes` > 0: the input passed the 1 KB detail limit), the device must say how many bytes aren't shown and must not allow it (Y and the hold are disabled; deny still works). Added in v1.4.4 (audit S-4).
- FR-6.2 Must expire an approval after its `timeout_s` (default 60 s) and report `expired`.
- FR-6.3 Must never approve anything without a deliberate physical action: the Y key or a 1 s hold on the Allow button. A tap never approves. There is no "always allow" on the device in v1.
- FR-6.4 Must log each decision (time, project, tool, summary, decision, and `via`: key or touch) to the SD card.
- FR-6.5 Deny with a reason (added in v1.1): after a deny, the device offers a short window to type or speak a reason; the hook passes it to Claude as the deny message ("Denied from AgentDeck: <reason>"). The window never runs past the approval's timeout plus 2 s, so a late deny can't become "no decision". A reason can never turn a deny into an allow.

### FR-7 Input

- FR-7.1 Trackball up/down moves the selection; press opens or closes; left goes back.
- FR-7.2 Keyboard shortcuts on Home: `S` settings, `D` dismiss the selected done session, `C` clear all done sessions, `M` mute alerts for 1 hour.
- FR-7.3 Any key or trackball move wakes the screen; that first input only wakes it and does nothing else.

### FR-8 Configuration and storage

- FR-8.1 Config lives in `/agentdeck/config.json` on the SD card and is mirrored to NVS, so the device still boots without a card.
- FR-8.2 Fields: `wifi[]` (ssid, psk), `token`, `hostname`, `timezone`, `volume`, `quiet_hours` (start, end), `brightness`, `screen_timeout_s`, `legacy_status` (default off since 1.5.0).
- FR-8.2a (1.5.0, re-audit N-7) Secrets are stored in NVS only: Wi-Fi passwords, the pairing token, and the relay URL and token. The SD card copy holds only preferences. A card can change preferences, but never networks, tokens or the relay.
- FR-8.3 Must generate a random 24-character token at first boot and show it in the setup wizard and Settings.
- FR-8.4 Must write logs to `/agentdeck/logs/`, rolling at 1 MB per file and keeping 10 files.

### FR-9 Firmware update (P2)

- FR-9.1 Should accept a firmware upload over HTTP at `POST /api/v1/ota` (token required, with an MD5 of the image), written to the inactive partition. It is installed only after confirmation on the device (Y, or a 1 s hold on Install; N, a tap on Cancel or 2 minutes without an answer discards it), because new firmware could change the approval rules. Approvals take priority over the prompt. The new image is kept only after it has run for 30 s with Wi-Fi (or 90 s); if it crashes, hangs or restarts first, the bootloader rolls back to the previous image and the device says so.

### FR-10 Chat (added in M5b)

- FR-10.1 `T` on Home opens a chat screen: type a question on the keyboard, Enter sends it, and the reply streams into a scrolling transcript. A trackball press stops a reply; `/new` starts a new conversation; Backspace on an empty line goes back.
- FR-10.2 Messages go over HTTPS to a relay on the user's always-on server (`host/agentdeck_relay.py`), published with Tailscale Funnel so it works on any Wi-Fi. The relay runs `claude -p` in the server's home folder with the server's own token, which never leaves the server.
- FR-10.3 The relay requires its own bearer token (constant-time compare, rate-limited), handles one chat at a time, caps a reply at 180 s and only resumes conversations it created.
- FR-10.4 v1 chats are read-only: only read and web tools are available and anything needing permission is denied. Device approvals for actions in chats come later.
- FR-10.5 Approvals and alerts take priority over the chat screen; a reply that finishes while chat is hidden shows a toast.
- FR-10.6 Voice questions (added in M5d): Enter on an empty line, or the mic button, records from the built-in microphone (ES7210, MIC1, 16 kHz). Recording stops on Enter or a tap, after 2 s of silence, or at 30 s; Backspace discards it, and an approval arriving cancels it. The audio is compressed on the device as it is recorded (IMA ADPCM, 4:1) into a PSRAM buffer that exists only while a recording is held, and goes only to the user's relay (`POST /v1/transcribe`), which transcribes it on the server (faster-whisper, English) without storing it. Recordings are never written to the SD card. The transcript is placed in the input line to check before Enter sends it. Voice never decides an approval.
- FR-10.7 Chat history (added in M5e): conversations are saved on the device's SD card only (`/agentdeck/chats/`, one file per conversation plus an index), keeping the last 50. Opening chat after a reboot continues the most recent conversation; `/history` or the list button shows past conversations by date and first question, and picking one shows it and continues it. Without an SD card, chat works without history.

### FR-11 Hub (added in v1.1)

- FR-11.1 The relay also serves the device's event and approval API as a hub. Hooks configured with a hub target send there instead of to the LAN device; the device keeps one HTTPS stream open to the relay, receives a replay of recent events and pending approvals on connect, and sends decisions back.
- FR-11.2 The relay token is the device token: only it may read the stream or decide. Each computer gets its own hook token, which can post events and create, poll and cancel approvals but never decide.
- FR-11.3 An approval is refused at once if the device hasn't been heard from in 90 s (it sends a heartbeat every 10 s), so the terminal prompt appears without delay. Within 90 s of a drop (a Wi-Fi blip, reboot or OTA), it is held for the device's return and expires to the terminal as usual (v1.5.1). Each approval can be decided once, and never after it expires. Hub state is in memory only.

### FR-12 Tasks (added in v1.1)

- FR-12.1 `/task` in chat lists the projects allowed on the server (`agentdeck_relay.py add-project`), then starts `claude -p` there with the normal tools, nothing pre-approved, and only project settings plus AgentDeck's hook. Every permission request goes to the device through the hub; no answer means denied. Skipping permissions is never used.
- FR-12.2 A task is an ordinary session card (its id is the task id). K then Y on its detail screen stops it. At most 2 tasks run at once, each for at most 30 minutes.

### FR-13 Runners (added in v1.3)

- FR-13.1 Any computer can take tasks by running `agentdeck_runner.py`, which keeps an outbound connection to the hub with a runner token and reports its own project allow-list. The relay's machine is a built-in runner. `/task` lists online runners (skipping the choice when only one is online), then that runner's projects; `POST /v1/tasks` without `runner` still runs on the relay's machine.
- FR-13.2 A runner token can post events and create/poll/cancel approvals (its tasks' hook uses it), hold its runner stream and report on its own tasks only. It can't read the device stream, decide approvals or start tasks.
- FR-13.3 The hub closes a remote task's card itself when the runner reports the end. A start the runner doesn't acknowledge within 15 s, or a task whose runner stays offline for 2 minutes, closes as an error naming the machine.
- FR-13.4 (v1.4.2) The relay and runners keep a task's whole reply (up to 64 KB; the last 10 tasks, in memory) and the device token can read it in 4 KB pieces (`GET /v1/tasks/{id}/reply?offset=N`). R on a finished card opens a paged reader; a fully loaded reply is saved to SD.

### FR-14 Model choice (added in v1.4)

- FR-14.1 The relay offers an allow-list of models (`GET /v1/models`, default sonnet, haiku, opus, fable; `set-models`). Chat and task requests may carry `model`; anything off the list (or not matching `^[a-z0-9][a-z0-9.-]*$`) is refused, and runners re-check it. No model means the CLI's default.
- FR-14.2 The device remembers a chat model (`/model`) and a task model (a step after picking the project, last choice preselected). Task cards show the model in their title.

### FR-15 Usage limits (added in v1.4)

- FR-15.1 `agentdeck_statusline.py`, installed as the Claude Code status line when none is set, forwards the status line's `rate_limits` to the hub at most once a minute (detached, never delaying the terminal). The hub keeps the latest and streams it to the device.
- FR-15.2 The status bar shows a ring for the current-session percentage (green/amber/red at 70/90%); a tap or U shows every window with its reset time and the data's age and source. Crossing 90% shows one warning.
- FR-15.3 (v1.4.2) The relay and runners also forward the limits `claude -p` reports (`rate_limit_event` in stream-json) after every device chat and task, merged with any per-model windows the status line sent.

## Host integration (Claude Code)

One small host-side program, `agentdeck-hook`, connects Claude Code to the device. Claude Code runs it for each hook event; it reads the event JSON from stdin and calls the device API.

**Before implementing, check the current hook event names, input fields and decision output format against the official Claude Code hooks documentation.** The schema has changed between releases. The design below assumes the documented `PermissionRequest` hook, with `PreToolUse` as the fallback.

### HI-1 The hook program

- Python 3.9+, standard library only, so it runs on macOS, Linux and Windows with no install step.
- Reads the device URL and token from `~/.agentdeck/config.json`, overridable by `AGENTDECK_URL` and `AGENTDECK_TOKEN`.
- Supports several targets (for example the T-Deck and the Pi Zero display) and sends events to all of them.
- Derives `project` from the basename of `cwd` in the hook input, and `host` from the machine hostname.
- Also works as a CLI for scripts: `agentdeck-hook status --source backup --state working --text "Nightly backup"`.

### HI-2 Status events (fire-and-forget)

- Hooked events: SessionStart, UserPromptSubmit, PreToolUse, PostToolUse, Notification, Stop, SessionEnd.
- Connect timeout 300 ms, total timeout 1 s. Any failure exits 0 with no output, so an offline device never slows down or breaks Claude Code.
- Must add under 50 ms to a hook when the device is reachable, and under 350 ms when it isn't.

### HI-3 Approval bridge (blocking)

1. On a permission request, build a summary from the tool input: Bash shows the command; Edit and Write show the file path; WebFetch shows the URL; any other tool shows its name and first argument.
2. Truncate the detail to 1 KB and mask anything that looks like a secret (tokens, `KEY=value` pairs, bearer headers).
3. `POST /api/v1/approvals`, then long-poll `GET /api/v1/approvals/{id}?wait=25` until it is decided or the timeout passes (default 60 s).
4. **allow / deny** → print the hook's decision JSON so Claude Code applies it. For deny, include the reason "Denied from AgentDeck".
5. **expired, unreachable, or any error** → exit 0 with no decision. Claude Code then shows its normal terminal prompt. **The bridge must never approve by default.**
6. If the hook process is killed (for example the user answers in the terminal), send `DELETE /api/v1/approvals/{id}` from a signal handler on a best-effort basis.

### HI-4 Install

- `install.py` copies the hook to `~/.agentdeck/`, asks for the device URL and token, runs a health check, and merges the hook entries into `~/.claude/settings.json` without overwriting existing hooks (it makes a backup first).
- `uninstall.py` removes only the entries it added.
- The repo ships a sample `settings.json` snippet for manual setup.

## Non-functional requirements

| ID | Area | Requirement | How to verify |
| --- | --- | --- | --- |
| NFR-1 | Latency | Hook event to pixels on screen: under 300 ms on the LAN (p95). | Timestamped curl loop, 100 events |
| NFR-2 | Latency | Keypress to decision returned to the hook: under 1 s. | Approval test script |
| NFR-3 | UI | 30 fps or better while animating; no visible stutter during network traffic. | LVGL perf monitor |
| NFR-4 | Boot | Power-on to home screen with Wi-Fi connected: under 8 s. | Stopwatch, 5 runs |
| NFR-5 | Stability | 7 days of continuous running without a reboot or heap leak (free heap stays within 10% of its 1-hour value). | Soak test, `/health` sampled every 5 min |
| NFR-6 | Recovery | A hardware watchdog reboots a hung device within 10 s; it boots back to a usable state. | Forced hang test |
| NFR-7 | Security | Mutating endpoints need the bearer token; it is compared in constant time; failed attempts are rate-limited to 5 per minute per IP. | API tests |
| NFR-8 | Security | The device never stores or shows full tool input beyond the 1 KB truncated, masked detail. | Code review + test |
| NFR-9 | Privacy | No outbound traffic except NTP, mDNS and, when chat is configured, HTTPS to the user's own chat relay (FR-10), including voice recordings for transcription (FR-10.6), which the relay does not store, and the hub stream, decisions and task requests (FR-11, FR-12); plus, only when the hub can't be reached, a connectivity probe to `connectivitycheck.gstatic.com` that carries nothing about the user (FR-1.6). No telemetry. | Packet capture |
| NFR-10 | Power | On battery with screen timeout 60 s: at least 8 h of normal use. Screen dims to 30% after 30 s idle. | Battery run-down test |
| NFR-11 | Code quality | Firmware builds with no warnings at `-Wall`; core logic (session store, API parsing, config) is free of Arduino and hardware calls so it runs in native unit tests. | CI build |

On security: v1 uses plain HTTP on a trusted home LAN. The token stops casual or accidental requests, not a determined attacker on the same network. That is acceptable because the API has no way to submit a decision: approvals are only decided by a deliberate physical action on the device (FR-6.3). The worst case is fake status cards or a spoofed approval prompt.

## Milestones and build plan

Build in seven milestones, in order. Each one ends with firmware flashed to the real device and every acceptance check passing before the next starts. Commit at the end of each milestone with a tag (`m0`, `m1`, …).

**Instructions for Claude Code:** start each milestone by restating its scope and listing the files you will touch. Flash and read serial output after every meaningful change. When a check needs a human (a sound, a keypress, how something looks), stop and ask me to confirm.

1. **M0 Board bring-up**
   - Display shows a test pattern and "AgentDeck M0"; backlight brightness changes.
   - Every keyboard key and every trackball direction prints to serial.
   - Speaker plays a test tone.
   - SD card mounts and reads/writes a test file; a missing card shows an on-screen error.
   - Battery % prints to serial. GPS and LoRa radio are put in low-power mode.
2. **M1 Network and API skeleton** (FR-1, FR-2, FR-8.1–8.3)
   - Joins Wi-Fi from `config.json`; reconnects after the router is restarted.
   - `curl agentdeck.local:8080/api/v1/health` returns JSON.
   - `POST /api/v1/events` with a valid token returns 200; a bad token returns 401; an 8.1 KB body returns 413.
   - Legacy `POST /status` with the Pi Zero payload is accepted.
   - Native unit tests for JSON parsing and token check pass.
3. **M2 Session store and UI** (FR-3, FR-4.1–4.3, FR-4.5, FR-7)
   - `tools/simulate.py` drives 8 fake sessions through every state; cards appear, sort by urgency, and update in under 300 ms.
   - A ninth session evicts the oldest done session.
   - Trackball navigation and session detail work.
   - Unit tests cover every state transition in the FR-3 table.
4. **M3 Alerts and power** (FR-5, NFR-10)
   - Each alert tone plays and the border flashes for waiting and approval.
   - Quiet hours silence tones but keep the flash.
   - Screen dims and turns off on schedule and wakes on alerts and input.
5. **M4 Host hook and approvals** (FR-6, HI-1 to HI-3)
   - With the hooks installed, a real Claude Code session shows up and moves through working, waiting and done.
   - A Bash permission request shows the command on the device; Y lets it run and N blocks it, both within 1 s.
   - Ignoring it for 60 s falls back to the terminal prompt.
   - Unplugging the device mid-session adds no noticeable delay to Claude Code.
   - Python tests for the hook program pass, including the fail-safe paths.
6. **M5 Setup and settings** (FR-4.6, FR-4.7, FR-8.4, HI-4)
   - A wiped device boots into the wizard; Wi-Fi and pairing finish using only its keyboard.
   - `install.py` sets up the hooks on a clean machine and keeps existing hooks.
   - Settings changes survive a reboot.
7. **M6 Hardening and release** (NFR-5 to NFR-9, FR-9)
   - 7-day soak test passes. Forced hang recovers via the watchdog.
   - OTA update works and rolls back a bad image.
   - README covers flashing, setup, the API and troubleshooting. Tag `v1.0.0`.

## Testing, risks and roadmap

### Testing strategy

- **Native unit tests** (PlatformIO `native` env, Unity framework): session state machine, eviction, API request parsing, token check, config load and validation. Run on every build.
- **Hook program tests** (pytest): summary building per tool, secret masking, timeouts, unreachable device, allow/deny/expired output, settings.json merge.
- **Device integration**: `tools/simulate.py` sends scripted event sequences; `tools/smoke.sh` curls every endpoint and checks status codes.
- **Manual checklist** in `docs/test-checklist.md`, one row per acceptance check from the milestones, ticked before each tag.
- **Soak test**: `tools/soak.py` sends random events for 7 days and logs `/health`.

### Risks

| Risk | Impact | Mitigation |
| --- | --- | --- |
| Claude Code hook schema changes | Approvals or status stop working | Pin to documented fields; hook program logs unknown events and fails safe; one integration test per hook event |
| SPI bus conflicts (display, SD, LoRa) | Garbled screen or SD errors | All chip-selects high at boot; one bus mutex; SD access only from one task |
| Not enough internal RAM with Wi-Fi + LVGL + web server | Crashes under load | LVGL buffers and session store in PSRAM; watch free heap in `/health`; load test in M2 |
| Long-polls blocking the web server | UI freezes, missed events | Async web server; approvals answered from a queue, never by blocking the request task |
| Keyboard co-processor firmware differs between units | Keys missing or wrong | Use LilyGO's reference keyboard code; key mapping kept in one table |
| Battery life short | Device lives on USB | Acceptable for a desk device; dimming and screen-off in M3 |

### Open questions

- Final product name (AgentDeck is a placeholder).
- Should a session's approval also be answerable from the Pi Zero display, or is the T-Deck the only approver?
- Is 60 s the right default approval timeout?
- Which tools, if any, should skip the device and always use the terminal prompt?

### Roadmap after v1

- **v1.1 (done)** Deny with a reason (FR-6.5), relay hub so cards and approvals work on any network (FR-11), tasks started from the device (FR-12).
- **v1.2 (built) Wi-Fi sign-in pages** Detect captive portals (hotels, airports, airline clubs, coffee shops) and say so on the device; sign in from a phone through a short-lived AgentDeck Wi-Fi network that the T-Deck forwards (NAT), so the portal authorises the T-Deck itself; show the MAC address for hotels that register devices by MAC.
- **v1.3 (built) Tasks on any computer** Runners on other machines take tasks through the hub (FR-13).
- **v1.4 (built) Model choice and usage ring** (FR-14, FR-15).
- **v1.5 LoRa fallback** A gateway board on the server relays compact card states, approval summaries and allow/deny over LoRa (encrypted and authenticated, replay-protected) when the T-Deck has no internet.
- **Later** Mirror mode for the Pi Zero OLED display; per-project mute; support for other agents and CI jobs through the generic events API; "always allow this tool for this session" with an on-device confirmation.
