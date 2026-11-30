# Privacy

AgentDeck has no cloud service of its own and sends nothing to its authors. No
analytics, no telemetry, no accounts. Everything runs on your T-Deck, your
computers and, if you set one up, your own server. This page lists what leaves
each part and where it goes. It covers AgentDeck 1.5.0.

## The short version

- **On your home network (LAN mode),** the hook on each computer talks to the
  T-Deck directly. These messages are **signed but not encrypted**: anyone on
  the same network can read them.
- **Through the hub,** everything travels over HTTPS (Tailscale Funnel) to a
  server you run. Use this on networks you don't trust.
- **Chat, tasks and voice** go to your server. Chat and tasks are answered by
  Claude, so your messages go to Anthropic under your own Claude account.
- **The SD card** holds chat history, task replies and logs, but no passwords
  or tokens.

## What leaves the device, and where it goes

### 1. The LAN API (hook ↔ T-Deck on the same network)

When Claude Code runs on a computer with the hook installed, the hook sends the
T-Deck:

- the session's project name and the computer's name;
- the name of each tool Claude uses (for example `Bash`, `Edit`) and a short summary;
- for permission requests, up to about 1 KB of detail (the command, the file
  path, the start of the edit);
- the first line of each prompt you type, of Claude's last message, and of
  any error;
- your Allow/Deny answer and any reason you type or say.

Every request is signed with the pairing token (HMAC-SHA256), so nobody else
can forge a card or an answer. **But the traffic is not encrypted.** Anyone who
can see your Wi-Fi traffic (someone else on the same network, a compromised
router, a shared office or hotel network) can read the tool names, summaries,
details and prompt first lines. The pairing token itself never crosses the
network.

The hook masks things that look like secrets (API keys, passwords in URLs)
before sending, but this is best effort, so don't rely on it.

**If that matters to you,** use the hub (below) instead of LAN mode. When a hub
is configured, the hook doesn't send to the device over the LAN at all.

The optional **legacy `/status`** page (Settings → Legacy /status) is
unauthenticated: when it's on, anyone on your LAN can read session names,
prompts and Claude's last messages. Leave it off unless you need it.

### Background connections

Without any chat server configured, the device only reaches out for the clock
(NTP: `pool.ntp.org`, `time.google.com`), advertises `agentdeck.local` on your
network (mDNS), and, when the hub can't be reached, checks for a hotel-style
sign-in page (`http://connectivitycheck.gstatic.com/generate_204`). None of these
send anything about you or your sessions.

### 2. The relay/hub (over Tailscale Funnel)

If you set up the relay on your own server, it is published with Tailscale
Funnel, so traffic is HTTPS (TLS) from the T-Deck and your computers to your
server. Tailscale's servers forward the encrypted connection; the TLS ends on
your server.

Through the hub go the same cards and approvals as in LAN mode, plus chat
messages, voice clips, task requests and replies, the device's health report
(every 5 minutes: firmware version, uptime, memory, battery, Wi-Fi strength, its local IP and MAC address, and session counts) and usage figures.
The server holds them in memory. It saves to disk only:

- `~/.config/agentdeck-relay/state.json`: the IDs of chats it started (so it
  can resume them);
- `~/.config/agentdeck-relay/usage.json`: the last usage figures (below);
- the systemd journal: request lines and errors, but not message contents.

Task replies stay in the relay's memory (the last 10 per computer, up to 64 KB
each) until it restarts.

### 3. Speech-to-text

When you speak to the T-Deck, it records up to 30 seconds of 16 kHz audio and
sends it to your relay over HTTPS. The relay passes it to the speech-to-text
service on the same server (`agentdeck_stt.py`, which only listens on
127.0.0.1). The audio is transcribed in memory with a local Whisper model and
then thrown away. It is never stored, and it never goes to a third party. The
text comes back to the T-Deck for you to check before sending.

### 4. Claude (`claude -p`) for chat and tasks

Chat and tasks run the Claude Code CLI (`claude -p`) on your server, or for
tasks on a computer running the AgentDeck runner. That means **your chat
messages, task prompts and anything Claude reads while working go to
Anthropic**, under the Claude account signed in on that machine, and are
handled under Anthropic's terms and privacy policy. AgentDeck adds nothing
else. Chat may use web search, so search queries can go to the search provider
Claude uses.

The Claude login token (`CLAUDE_CODE_OAUTH_TOKEN`) stays on the server; it is
never sent to the T-Deck.

### 5. Usage data

The status bar's usage ring shows how much of your Claude plan you've used. The
AgentDeck status line helper, the relay and the runners read this from Claude
Code and send it to your hub: the percentage used and reset time for each limit
window, and the computer's name. The hub keeps only the latest figures (in
`usage.json`) and shows them on the T-Deck. They go nowhere else.

## What's on the SD card

The microSD card is removable, so treat it as readable by anyone who holds it.
From 1.5.0 it holds:

| Path | What |
| --- | --- |
| `/agentdeck/config.json` | Settings with **no secrets**: no Wi-Fi passwords, pairing token or relay token. Those stay in the device's internal flash. |
| `/agentdeck/chats/` | The last 50 conversations: your messages and Claude's replies. |
| `/agentdeck/replies/` | Full replies of finished tasks you've opened. |
| `/agentdeck/logs/agentdeck.log` | The device log (connections, errors). |
| `/agentdeck/logs/decisions.jsonl` | Each approval: time, project, tool, summary and your answer. |
| `/agentdeck/tones/` | Alert sounds. |

Before 1.5.0 the card's `config.json` also held the Wi-Fi passwords and both
tokens. If you used an earlier version, follow the lost-device steps below for
any card that may have been copied, then update; 1.5.0 rewrites the card's copy
without secrets.

To clear chats and replies, delete those folders with the card in a computer.

## If the device or its SD card is lost or stolen

Someone holding the T-Deck can use it as you until you revoke it: see your
sessions, answer approvals and start tasks on your computers. Do this straight
away:

1. **Revoke the device's relay token.** The relay token is the device's
   identity on the hub. On your server, remove `"token"` from
   `~/.config/agentdeck-relay/config.json`, then create a new one and restart
   the relay so any open connection drops:

   ```bash
   python3 ~/.local/share/agentdeck-relay/agentdeck_relay.py init
   ```

   ```bash
   systemctl --user restart agentdeck-relay
   ```

   `init` only creates a token when none is set, so remove the old one first.
   The old token stops working at once. Hook and runner tokens live on your
   computers, not on the device, so they don't need changing.
2. **Re-pair a new or recovered device.** Give it the new token
   (`agentdeck_relay.py token` prints it) in **S → Chat server**, or over USB.
   On the device, **S → Factory reset** makes a new pairing token; then run
   `python3 host/install.py` again on each computer.
3. **Change your Wi-Fi passwords** if those networks matter. Without flash
   encryption (planned with Secure Boot), someone with the device and a USB
   cable can read them from its internal flash.

## Questions

AgentDeck is open source; the code that does everything above is in this
repository. Open an issue on GitHub if something here is unclear or wrong.
