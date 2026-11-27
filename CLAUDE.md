# AgentDeck

Firmware + host hook for a LilyGO T-Deck Plus that shows Claude Code session status and answers permission requests. Spec: `docs/PRD.md` (source in `design/`). Plan/milestones: M0–M6 in the PRD.

## Commands
- Build: `cd firmware && pio run -e tdeck`
- Flash: `cd firmware && pio run -e tdeck -t upload` (device on `/dev/ttyACM0`)
- Serial: `cd firmware && pio device monitor`
- Native tests: `cd firmware && pio test -e native`
- Host tests: `python3 -m pytest host/tests`

## Rules (from the PRD)
- Pins and init come from LilyGO's repo (`firmware/src/board/pins.h` cites the commit). Don't change them from memory.
- Drive every SPI chip-select high before initialising any SPI device (`board::begin()`); take `board::spiMutex()` for SD access.
- `src/core/` is pure C++ (no Arduino/hardware calls) so it runs in the `native` test env.
- Only the UI task touches LVGL. Network handlers never block; long-polls are answered asynchronously.
- The device never approves without a deliberate physical action: the Y key or a 1 s hold on the on-screen Allow button, never a tap. The hook never approves by default; any error/timeout means no decision (terminal prompt).
- Each milestone ends flashed on the real device with its acceptance checks passing, then a commit tagged `mN`.
