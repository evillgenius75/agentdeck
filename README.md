# AgentDeck

A desk companion for Claude Code on a LilyGO **T-Deck Plus**. It shows what each Claude Code session is doing, beeps when one needs you, and lets you answer permission requests with a physical key press. It can also chat with Claude (typed or spoken) through a relay on your own server.

The full specification is in [docs/PRD.md](docs/PRD.md).

## Features

- **Status cards.** Up to 8 sessions, sorted by urgency: approval, waiting, error, working, done, idle. Each card shows the project, the machine (`host | detail`), elapsed time and the last tool or message. Select a card for details.
- **Approvals.** When Claude Code asks permission, the device shows the request with a countdown. Allow it with **Y** or a **1 s hold** on Allow; deny it with **N** or a tap on Deny. A tap never approves. If you don't answer, or anything goes wrong, nothing is decided and the terminal prompt is used as usual. After a deny you can type or say why ("use the staging database"), and Claude gets that reason so it can change course.
- **Alerts.** A different tone for waiting, approval, done and error, plus a flashing border. Quiet hours and a 1-hour mute are available.
- **Chat** (`T`). Ask Claude a question; the reply streams onto the screen. Chats run read-only on your server.
- **Any network** (v1.1). With the hub on your server, cards and approvals reach the device on any Wi-Fi or a phone hotspot, not just at home.
- **Hotel and airport Wi-Fi** (v1.2). When a network needs a sign-in page, the device says so, and you sign in from your phone through the T-Deck so the network lets the T-Deck online.
- **Model choice** (v1.4). Pick a cheaper model for chat (`/model`) or for each task.
- **Usage ring** (v1.4). A ring in the status bar fills with your plan's current-session usage; tap it (or press U) for the breakdown.
- **Tasks on any computer** (v1.3). Pick which machine runs a task: the server, or a laptop running the AgentDeck runner.
- **Tasks** (v1.1). `/task` in chat starts Claude Code on your server in a project you've allowed; it shows as a card and asks the device before changing anything.
- **Voice.** Press Enter on an empty line (or the mic button) and speak. The audio is transcribed on your server, and the text is placed in the input line for you to check before sending.
- **History.** The last 50 conversations are saved on the SD card; `/history` (or the list button) reopens one.
- **Touch.** Swipe to scroll, tap to open. Approvals still need Y or a 1 s hold.
- **Over-the-air updates.** New firmware goes over Wi-Fi, installs only after you confirm on the device, and rolls back automatically if it doesn't start properly.

## Hardware

- LilyGO T-Deck Plus (ESP32-S3, 16 MB flash, 8 MB PSRAM, 320×240 display, keyboard, trackball, GT911 touch, ES7210 microphone).
- A microSD card (optional, recommended). It holds config, logs, tones and chat history; the device works without one.

## Repository layout

| Path | What |
| --- | --- |
| `firmware/` | PlatformIO project. `src/core/` is pure C++ with native unit tests. |
| `host/agentdeck_hook.py` | Claude Code hook: sends session events and bridges approvals. |
| `host/install.py`, `host/uninstall.py` | Add or remove the hook in `~/.claude/settings.json`. |
| `host/agentdeck_relay.py`, `host/agentdeck_stt.py` | Chat relay and speech-to-text service for your server. |
| `tools/` | Provisioning, OTA, deploy, soak test, smoke test, simulators. |
| `docs/PRD.md` | Product spec (source in `design/`). |

## Build and flash over USB

Requires [PlatformIO](https://platformio.org/) (`pip install platformio`).

```bash
cd firmware && pio run -e tdeck -t upload
```

The device appears as `/dev/ttyACM0`. If the upload doesn't start, hold the trackball, press reset, then release the trackball. To watch the serial log:

```bash
cd firmware && pio device monitor
```

Tests:

```bash
cd firmware && pio test -e native
```

```bash
python3 -m pytest host/tests
```

## First setup

1. **Wi-Fi.** At first boot (or when no saved network is in range) the setup wizard scans for networks. Pick one, type the password, and wait for "Connected". Up to 3 networks can be saved (Settings, Wi-Fi networks). You can also add one over USB with `python3 tools/provision.py`.
2. **Pairing token.** The wizard then shows the device URL (`http://agentdeck.local:8080`) and a 24-character pairing token. You can see it again any time under **S → Pairing token**.
3. **Claude Code hook.** On each computer that runs Claude Code:

   ```bash
   python3 host/install.py
   ```

   It asks for the URL and token, checks that the device accepts them, shows the change to `~/.claude/settings.json`, and asks before writing (with a backup). The token is stored in `~/.agentdeck/config.json` (mode 600). Undo it with `python3 host/uninstall.py` (add `--purge` to delete `~/.agentdeck`). Since 1.5.0 the hook ignores `AGENTDECK_DISABLE`, `AGENTDECK_PROJECT` and `AGENTDECK_HOST` from the environment, so a project's settings can't relabel its cards or take the device out of the loop. To keep a run off the device, uninstall the hook or run Claude Code with `--setting-sources` that leave out your user settings.

## Chat relay and speech-to-text (optional)

Chat needs an always-on Linux machine with Claude Code signed in. Voice also needs a GPU (it falls back to CPU, slowly). From the repository root:

```bash
tools/deploy_relay.sh my-server
```

This copies the relay and speech service to `my-server`, installs `agentdeck-relay` and `agentdeck-stt` as systemd user services, and publishes the relay over HTTPS with Tailscale Funnel, so the device can reach it from any Wi-Fi. Before the first run on that machine:

- Run `sudo tailscale set --operator=$USER` once, so Funnel can be configured without root.
- Put `CLAUDE_CODE_OAUTH_TOKEN=...` (from `claude setup-token`) in `~/.config/agentdeck-relay/env`. That token never leaves the server.

Then give the device the relay URL and relay token (`agentdeck_relay.py token` on the server prints it). Either type them in **S → Chat server**, or send them over USB, which is easier for a long token:

```json
{"cmd":"set","relay_url":"https://my-server.tailnet.ts.net","relay_token":"..."}
```

Chats run `claude -p` in the server's home folder with read and web tools only. The relay only resumes conversations it created, handles one chat at a time, and stops a reply after 180 s. Audio is transcribed in memory and never stored.

## Away from home: the hub (v1.1)

The relay also acts as a hub: hooks send cards and approvals to it, and the device keeps one connection open to it, so everything works wherever the device has internet. Set it up once:

1. On the server, create a hook token for each computer that runs Claude Code (it prints the token; it isn't shown again):

   ```bash
   python3 ~/.local/share/agentdeck-relay/agentdeck_relay.py add-hook laptop
   ```

   Restart the relay afterwards (`systemctl --user restart agentdeck-relay`). `list-hooks` and `revoke-hook NAME` manage them.
2. On each computer, point the hook at the hub:

   ```bash
   python3 host/install.py --hub
   ```

   It asks for the hub URL (the same Funnel URL the device uses for chat) and that computer's hook token. `install.py --remove-hub` goes back to the local device.
3. On the device, **S → Hub (any network)** is On by default once a chat server is set. The status bar shows a loop icon: green when connected, amber while connecting.

The relay token is the device's token: only it can receive the stream and answer approvals. Hook tokens can send cards and ask for approvals, but never answer them. If the device hasn't been heard from in 90 s (for example, it's switched off), an approval goes straight to the terminal prompt. After a shorter drop, such as a Wi-Fi blip or a reboot, the hub holds it and the device shows it when it reconnects.

## Choosing a model (v1.4)

- **Chat:** type `/model` and pick one; the input line shows it ("Ask the server (haiku)..."). Default means the server's own Claude Code setting.
- **Tasks:** after you pick the project, a model list appears with your last task model highlighted; Enter keeps it. The card's title shows it, e.g. `website / haiku`.
- The choices come from the relay (`sonnet, haiku, opus, fable` by default). Change them on the server with `agentdeck_relay.py set-models haiku,sonnet` and restart the relay. Anything else is refused.

## Usage ring (v1.4)

The ring at the left of the status bar fills with your plan's **current session** (5-hour) usage: green under 70%, amber under 90%, red above. Tap it, or press **U** on Home, for every limit with when it resets ("Current session 70%, resets 3:10 PM", "This week (all models) 37%, resets Tue"), and where and how long ago the numbers came from. Crossing 90% shows a warning once.

The numbers refresh:
- after every chat and every task from the device (v1.4.2: the relay and runners read the limits `claude -p` reports), and
- whenever you use Claude Code interactively on a computer with the AgentDeck status line: `host/install.py` installs `agentdeck_statusline.py` as your status line (only if you don't have one), which also shows `Haiku 5.5 | 5h 70% | wk 37%` in your terminal and sends the limits to the hub at most once a minute.

## Reading a task's full reply (v1.4.2)

A task card shows the first 200 characters of Claude's answer. Open a finished card and press **R** for the whole reply in a reader: **N**/Space or ball right for the next page, **P** or ball left for the previous one, ball up/down to scroll, Backspace to go back. It loads page by page from the relay (the first page shows at once) and is saved to the SD card, so it opens again later without the network. The relay keeps the replies of the last 10 tasks per machine until it restarts (up to 64 KB each).

## Start tasks on any computer (v1.3)

By default `/task` runs on the server that runs the relay. Any other computer with Claude Code can take tasks too, wherever it is, by running the AgentDeck runner. It keeps one outbound connection to the hub, so it works on any network and needs no open ports.

1. On the server, create a runner token for the computer (use its hostname so cards and the picker match):

   ```bash
   python3 ~/.local/share/agentdeck-relay/agentdeck_relay.py add-runner ejv-predator
   ```

   Then restart the relay: `systemctl --user restart agentdeck-relay`.
2. On that computer, install the runner. It asks for the token and starts a systemd user service:

   ```bash
   python3 host/agentdeck_runner.py install --hub https://your-server.tailnet.ts.net
   ```

3. Allow the folders tasks may work in there:

   ```bash
   python3 ~/.local/share/agentdeck-runner/agentdeck_runner.py add-project website ~/code/website
   ```

   Or make a whole folder a **project area**, so every folder inside it is a project, including ones you create later (they show up within about a minute):

   ```bash
   python3 ~/.local/share/agentdeck-runner/agentdeck_runner.py add-area ~/code
   ```

   A project area means trusting every repo in it: the device can start Claude Code in any of them. Since v1.4.4, tasks load none of the repo's `.claude/settings*.json` (no allow rules, hooks or MCP servers from it), but its CLAUDE.md still reaches Claude. Symlinked folders inside an area are skipped.

   Folder names with spaces or other symbols get a safe name ("Dragon Hoard Game" shows as `Dragon-Hoard-Game`). The device lists up to 16 projects per computer (alphabetically). `list-projects` shows them all; `remove-area` undoes it. The server works the same way: `agentdeck_relay.py add-area ~/dev/projects`, then restart the relay.

On the device, `/task` now shows "pick a machine" when more than one is online, then that machine's projects. Tasks run there with that computer's own Claude login and the same rules as on the server: nothing pre-approved, every change asks the device. A computer that's asleep or offline isn't listed; if it drops off mid-task, the card changes to "<name> went offline" after 2 minutes. `agentdeck_runner.py status` shows its setup; `list-runners` and `revoke-runner` on the server manage tokens. A runner token can send cards and ask for approvals (for its own tasks), but can never answer approvals or start tasks.

## Hotel and airport Wi-Fi (v1.2)

Hotels, airlines, airline clubs and coffee shops often show a sign-in page before the internet works. The T-Deck has no browser, and those networks let each device online separately, so signing in on your phone doesn't help the T-Deck. Instead:

1. Join the network on the T-Deck as usual (**S → Wi-Fi networks**; leave the password empty for an open network). Up to 5 networks are remembered.
2. If the hub can't be reached, the device checks the connection. When a sign-in page is in the way, it beeps and says **"This Wi-Fi needs a sign-in page: press W"**; the hub icon shows "!".
3. Press **W** on Home, then **Enter**. The T-Deck starts its own small Wi-Fi network (`AgentDeck-xxxx`, a new 12-character password each time) and shows a QR code.
4. Scan the QR code with your phone's camera to join it. **Use an Android phone or a laptop for now:** iPhones join the T-Deck's network but don't get an address from it (a known v1.2 limitation, still being investigated). The hotel's sign-in page opens on the phone; sign in there. Your phone's traffic goes out through the T-Deck, so the hotel lets the T-Deck online.
5. The T-Deck notices the internet works, shows **Signed in**, and turns its own network off after 5 seconds. The hub reconnects by itself.

The T-Deck's network stays on for at most 10 minutes; Backspace turns it off. Some networks (paid per device, or ones that block this) won't work; use your phone's hotspot there. Some hotels let you register a device by MAC address instead ("connect a streaming device"): the T-Deck's MAC is in **S → Device info** and on the sign-in screen.

## Tasks from the device (v1.1)

Allow the folders tasks may work in, on the server:

```bash
python3 ~/.local/share/agentdeck-relay/agentdeck_relay.py add-project website ~/code/website
```

Then, in chat on the device, type `/task`, pick the project, and type or say what to do. Claude Code runs on the server in that folder with the normal tools, but with nothing pre-approved: every change asks the device first, and no answer means no. The task shows as a card (host = your server); open it and press **K**, then **Y**, to stop it. At most 2 tasks run at once, each for up to 30 minutes. Tasks load no Claude Code settings files at all (not yours, not the project's `.claude/settings*.json`) and no MCP servers, only AgentDeck's hook (v1.4.4), so nothing in a repo can pre-approve a step or run a hook.

## Keys and touch

| Where | Input | Action |
| --- | --- | --- |
| Anywhere | Trackball up/down, press, left | Move, open/close, back |
| Anywhere | First key, move or touch while the screen is off | Wakes the screen only |
| Home | `S` | Settings |
| Home | `T` | Chat |
| Home | `D` / `C` | Dismiss the selected done session / clear all done |
| Home | `M` | Mute alerts for 1 hour (again to unmute) |
| Home | `W` | Wi-Fi sign-in page helper (v1.2) |
| Home | `U`, or tap the ring | Usage limits (v1.4) |
| Chat | `/model` | Choose the chat model (v1.4) |
| Home | `F` twice within 5 s | Format the SD card (only offered when it can't be read) |
| Approval | `Y`, or hold Allow 1 s | Allow |
| Approval | `N`, or tap Deny | Deny |
| Update prompt | `Y`, or hold Install 1 s | Install |
| Update prompt | `N`, or tap Cancel | Discard |
| Chat | Enter | Send (on an empty line: start recording) |
| Chat | Enter or tap while recording | Stop and transcribe; Backspace discards |
| Chat | Trackball press or tap on the transcript | Stop a reply |
| Chat | `/new`, `/history` | New conversation, past conversations |
| Chat | `/task`, or tap ▶ | Start a task: pick a machine, then a project |
| After a deny | Type or Enter on empty to speak, then Enter | Send Claude the reason; Backspace or Skip sends none |
| Task card detail | `K`, then `Y` within 5 s | Stop the task |
| Chat | Backspace on an empty line | Back to Home |

Typing can't answer a prompt (v1.4.4). Y and N work only after 800 ms with no keypress, counted from when the prompt appears and from every key since. If you were typing in the 2 s before it appeared (a chat message, a deny reason), its keys start **locked**: the prompt says so, and a trackball click unlocks them. Touch is unchanged: tap Deny, or hold Allow for 1 s (ignored in the first 500 ms).

Since 1.5.0:
- **Keys start locked when a text field is open.** If chat, a task, a deny reason or the setup wizard had the keyboard, the prompt's keys start locked however long you'd paused.
- **Scroll to the end before allowing.** If the details are longer than the screen, Allow (Y or the hold) works only once you've scrolled to the end. Deny always works.
- **Masked secrets block Allow.** A well-known secret (an API key or a Bearer token) is masked on the card, and that card can only be allowed in the terminal.

When a request is too long to show in full on the device (over 1 KB of input), the prompt says how many bytes aren't shown and Allow is disabled; deny on the device or answer in the terminal.

## Firmware updates over Wi-Fi

Build, then send:

```bash
cd firmware && pio run -e tdeck
```

```bash
python3 tools/ota.py
```

Updates are signed (v1.4.4). Once, on the machine that builds firmware:

```bash
python3 tools/ota.py --keygen
```

That makes an ECDSA P-256 key in `~/.config/agentdeck/ota_signing_key.pem` (mode 600, keep it private) and writes its public half to `firmware/src/app/ota_pubkey.h`, which is built into the firmware. Flash that build over USB once. From then on the device only offers images signed with that key, and the version it shows is part of what's signed. An older version is shown in red and installs only with the 1 s hold on Install. Losing the key means the next update goes over USB.

`ota.py` reads the device URL and token from `~/.agentdeck/config.json` (or `--url` and `AGENTDECK_TOKEN`), uploads the image with its MD5 and signature, and waits. The device beeps and asks **"Install firmware X?"**. Press **Y** or hold **Install** within 2 minutes; **N**, Cancel, or no answer discards it. Approvals that arrive meanwhile are shown on top of the prompt.

After installing, the device restarts into the new version. It keeps it once it has run for 30 s with Wi-Fi (or 90 s without). If the new version crashes, hangs or restarts before then, the device returns to the previous version by itself, shows "Update to X failed; back on Y", and `ota.py` reports `ROLLED BACK`.

The first OTA-capable firmware (1.0.0), and the first with your update key (1.4.4), must be flashed over USB once.

## HTTP API

Port 8080, JSON. Since v1.4.4 every request except `GET /api/v1/health` and the legacy `/status` is signed with the pairing token instead of carrying it, so the token never crosses your network:

```
Authorization: AgentDeck ts=<unix time>,nonce=<16 hex>,sig=<hex HMAC-SHA256(token, METHOD\npath\nts\nnonce\nsha256hex(body))>
```

A wrong signature, a reused nonce, a timestamp no newer than the oldest request the device has forgotten, or a time more than 2 minutes off gets 401 (`Bearer` is no longer accepted).

Since 1.5.0:
- **What `path` means:** the URL-decoded path, plus `?` and the decoded query parameters joined by `&` in order.
- **Signed create reply:** the 201 reply to `POST /api/v1/approvals` carries `X-AgentDeck-Sig: HMAC(token, "created\n" + id + "\n" + createNonce)`.
- **Signed decisions:** an allow or deny answer to `GET /api/v1/approvals/{id}` carries `X-AgentDeck-Sig: HMAC(token, "decision\n" + id + "\n" + decision + "\n" + pollNonce + "\n" + createNonce)`. Here `createNonce` is the nonce of the request that created the approval. The hook ignores either answer without a valid signature.
- **Clock required:** approval creates and OTA uploads get 503 until the device has set its clock by NTP.
- **OTA signing:** an OTA request signs its `X-Firmware-Signature` header value as its body. `sign_request` in `host/agentdeck_hook.py` does the signing for the tools. The API refuses phones on the Wi-Fi sign-in pass-through (403). Bodies over 8 KB get 413, malformed JSON gets 400.

| Method | Path | Purpose |
| --- | --- | --- |
| GET | `/api/v1/health` | Without a signature: `{"ok","version","api"}`. Signed: version, uptime, heap, PSRAM, RSSI, battery, SD, last reset reason, boot partition, OTA state, stack and loop timing. |
| POST | `/api/v1/events` | Hook event: `{"session_id","project","event","tool"?,"message"?,"host"?}`. |
| GET | `/api/v1/sessions` | All sessions. |
| DELETE | `/api/v1/sessions/{id}` | Remove a session. |
| POST | `/api/v1/approvals` | `{"session_id","project","tool","summary","detail","timeout_s","hidden_bytes"?}` → 201 `{"id"}`. `hidden_bytes` > 0 disables Allow on the device. |
| GET | `/api/v1/approvals/{id}?wait=25` | Long-poll for `{"decision": "pending" \| "allow" \| "deny" \| "expired" \| "cancelled"}`. |
| DELETE | `/api/v1/approvals/{id}` | Cancel (answered in the terminal instead). |
| POST | `/api/v1/ota` | Raw `firmware.bin`, headers `X-Firmware-Version`, `X-Firmware-MD5`, `X-Firmware-Signature`. 202 when it's stored; the device checks the signature, then asks. |
| GET | `/api/v1/ota` | `idle`, `receiving`, `awaiting_confirmation`, `installing`, `declined` or `failed` (with `reason`). |
| POST/GET | `/status` | Legacy Pi Zero format `{"state","text","source"}`, no token. **Off by default since 1.5.0** (turn it on in Settings). `GET` returns only `source`, `state` and `elapsed_s`, never prompt or reply text. |

Examples:

```bash
curl http://agentdeck.local:8080/api/v1/health
```

```bash
python3 host/agentdeck_hook.py check
```

`AGENTDECK_TOKEN=... tools/smoke.sh` checks every endpoint, and `tools/simulate.py` drives fake sessions.

## Serial console

Over USB at 115200 baud, one JSON object per line (as `tools/provision.py` does). Secrets are never echoed back.

| Command | Purpose |
| --- | --- |
| `{"cmd":"info"}` | Version, IP, URL, saved networks, relay URL (not the token), time. |
| `{"cmd":"set", ...}` | `volume` (off/low/medium/high), `quiet_start`/`quiet_end` ("22:00"), `quiet_off`, `brightness` (1–16), `screen_timeout_s`, `relay_url`, `relay_token`. |
| `{"cmd":"wifi_add","ssid":"...","psk":"..."}`, `wifi_list`, `wifi_clear` | Saved networks. |
| `{"cmd":"log","bytes":4000}` | End of the current log file. |
| `{"cmd":"clean"}` | Delete chat history, saved task replies and logs from the SD card, then restart. Wi-Fi, pairing and relay settings stay. |
| `{"cmd":"mic_test","ms":3000}` | Microphone levels while you talk. |
| `{"cmd":"chat","message":"..."}` | Send a chat as if typed. |
| `{"cmd":"alert","kind":"waiting"}` | Play an alert (waiting, approval, done, error). |
| `{"cmd":"hang"}` | Test only: freeze the device; the watchdog restarts it within about 10 s. |

## Privacy and network traffic

The device makes outbound connections only for:

- **NTP** (`pool.ntp.org`, `time.google.com`) for the clock.
- **mDNS** on the local network, to advertise `agentdeck.local`.
- **A connectivity check** (`http://connectivitycheck.gstatic.com/generate_204`), only when the hub can't be reached, to tell a sign-in page from no internet. It sends nothing about you.
- **HTTPS to your own chat relay**, only when one is configured, checked against built-in root certificates. Chat messages, voice recordings, the hub stream, decisions and task requests go there and nowhere else.

There is no telemetry. Everything else is inbound: the hook and tools call the device on your LAN. The device API is plain HTTP, so keep it on a trusted network.

## Troubleshooting

- **Wizard can't connect.** Check the password, and that the network is 2.4 GHz (the T-Deck has no 5 GHz Wi-Fi).
- **Device not found at `agentdeck.local`.** Some networks block mDNS. Use the IP address shown on the idle screen and in **S → Device info**, and rerun `host/install.py` with it.
- **iPhone shows a 169.254.x.x address on AgentDeck-xxxx.** Known v1.2 limitation: iPhones don't get an address from the T-Deck's network. Use an Android phone or a laptop to sign in, or your phone's hotspot. For diagnostics, the serial command `{"cmd":"ap_test","open":true,"napt":false,"dns":false,"classic_ip":true}` starts a stripped-down test network.
- **"This Wi-Fi needs a sign-in page".** Press W and follow the steps above. If the phone doesn't open the page by itself, open any `http://` site in its browser while joined to the T-Deck's network.
- **Cards don't arrive away from home.** Check the hub icon in the status bar, `curl https://<your-funnel-url>/api/v1/health` (it shows `"devices": 1` while the device is connected), and that `install.py --hub` was run on that computer.
- **Hook does nothing.** Check `~/.agentdeck/hook.log` on that computer, and that `curl http://agentdeck.local:8080/api/v1/health` answers. Rerun `host/install.py` if the token changed.
- **Factory reset** (**S → Factory reset**, confirm with Y) erases Wi-Fi, settings, the relay setting and the pairing token. Afterwards, rerun `host/install.py` on each computer and set the chat server again.
- **"Couldn't reach the chat server."** On the server: `systemctl --user status agentdeck-relay` and `tailscale funnel status`. Funnel needs the `--operator` step above.
- **"Speech service unavailable".** `systemctl --user status agentdeck-stt` on the server; the model takes a few seconds to load after a restart.
- **"Didn't hear anything".** Speak closer to the device; `{"cmd":"mic_test"}` shows the levels.
- **SD card error.** The card must be FAT32. If it can't be read, the device offers to format it (`F` twice on Home). This erases the card.
- **"Update to X failed; back on Y".** The new firmware didn't stay up for its first 30–90 s. The device is back on the previous version; read the log for the cause.
- **Unexpected restarts.** `GET /api/v1/health` shows `reset_reason` (for example `task_wdt` for a watchdog restart, `panic` for a crash). Logs are in `/agentdeck/logs/` on the SD card, or over USB with `{"cmd":"log"}`. Approval decisions are in `/agentdeck/logs/decisions.jsonl`.

## Soak test

`tools/soak.py` runs on a server for a week: it records device health every 5 minutes, sends events for 3 fake sessions every minute, and every 10 minutes creates an approval and cancels it (it never decides one). When the server's hook config has a hub, events and approvals go through the hub, and the report also fails if the device's hub connection was down in more than 5% of samples.

```bash
python3 tools/soak.py install --host my-server
```

```bash
python3 tools/soak.py start --host my-server
```

Afterwards: `python3 tools/soak.py report --host my-server`. It fails on any restart, or if free heap ends more than 10% below its level after the first hour.

## Licence, privacy and keys

- [LICENSE](LICENSE): AgentDeck is MIT-licensed.
- [NOTICE.md](NOTICE.md): third-party libraries, their versions and licences, including how to rebuild with your own copy of the LGPL-3.0 libraries (ESPAsyncWebServer, AsyncTCP).
- [docs/PRIVACY.md](docs/PRIVACY.md): what leaves the device and where it goes, what's on the SD card, and what to do if the device is lost.
- [docs/OTA-KEYS.md](docs/OTA-KEYS.md): the firmware update signing key: backup, rotation and what to do if it leaks.
- CI (`.github/workflows/ci.yml`) runs the native tests, the `tdeck` firmware build and the host tests on every push and pull request.
- The `tdeck-badimage` rollback test image only builds with `AGENTDECK_ALLOW_BADIMAGE=1` set.
