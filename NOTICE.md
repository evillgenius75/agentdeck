# Third-party notices

AgentDeck's own code is MIT-licensed (see [LICENSE](LICENSE)). It is built on the
third-party software below, which keeps its own licence. Versions are the ones
pinned in `firmware/platformio.ini` and `tools/deploy_relay.sh` for AgentDeck 1.5.0.

Licences were read from each library's `LICENSE` file and `library.json` in
`firmware/.pio/libdeps/tdeck/` after a build, and from package metadata for the
rest. The full licence texts ship with each library's source; PlatformIO downloads
them into `firmware/.pio/libdeps/` and `~/.platformio/` when you build.

## Firmware (linked into the T-Deck image)

| Component | Version | Licence | Source |
| --- | --- | --- | --- |
| pioarduino platform-espressif32 (build platform, not linked) | 55.03.312 | Apache-2.0 | github.com/pioarduino/platform-espressif32 |
| Arduino core for ESP32 (arduino-esp32) | 3.3.12 | LGPL-2.1-or-later | github.com/espressif/arduino-esp32 |
| ESP-IDF (precompiled libraries used by the Arduino core) | 5.5.5 | Apache-2.0; bundled components keep their own licences (FreeRTOS: MIT, lwIP: BSD-3-Clause, Mbed TLS: Apache-2.0, among others) | github.com/espressif/esp-idf |
| LVGL | 9.2.2 | MIT | github.com/lvgl/lvgl |
| Montserrat font (built into LVGL, sizes 12/14/16/20/48) | — | SIL Open Font License 1.1 | github.com/JulietaUla/Montserrat |
| Font Awesome Free symbols (built into LVGL's fonts) | 5 | SIL Open Font License 1.1 | fontawesome.com |
| LovyanGFX | 1.2.33 | FreeBSD (BSD-2-Clause); includes code derived from Adafruit_GFX (BSD) and TFT_eSPI (FreeBSD, MIT parts) | github.com/lovyan03/LovyanGFX |
| RadioLib | 7.1.2 | MIT | github.com/jgromes/RadioLib |
| ArduinoJson | 7.4.3 | MIT | github.com/bblanchon/ArduinoJson |
| AsyncTCP (ESP32Async) | 3.5.0 | **LGPL-3.0** | github.com/ESP32Async/AsyncTCP |
| ESPAsyncWebServer (ESP32Async) | 3.12.1 | **LGPL-3.0** | github.com/ESP32Async/ESPAsyncWebServer |
| SensorLib | 0.5.1 | MIT | github.com/lewisxhe/SensorLib |
| ES7210 microphone driver (vendored in `firmware/lib/es7210/`, from LilyGO's T-Deck repo, commit `9aac147`) | 1.0.0 | Espressif MIT licence (see the file headers) | github.com/Xinyuan-LilyGO/T-Deck |

Audio playback and microphone capture use the Arduino core's own I2S driver
(`ESP_I2S`); no separate audio library is linked.

## Firmware test tooling (not in the device image)

| Component | Version | Licence |
| --- | --- | --- |
| Unity test framework (`pio test -e native`) | 2.6.1 | MIT |
| PlatformIO Core | latest from pip | Apache-2.0 |

## Host side

The hook, relay/hub, runner, tasks, status line and tools are Python standard
library only. Optional pieces:

| Component | Version | Licence | Used by |
| --- | --- | --- | --- |
| faster-whisper | 1.2.1 | MIT | `host/agentdeck_stt.py` (speech-to-text service) |
| CTranslate2 | 4.9.1 | MIT | faster-whisper |
| Whisper `small.en` model (CTranslate2 conversion, downloaded at first run) | — | MIT (OpenAI Whisper weights) | faster-whisper |
| NVIDIA cuBLAS (`nvidia-cublas-cu12`) | 12.9.1.4 | NVIDIA proprietary licence (CUDA Toolkit EULA); not redistributed by AgentDeck | GPU speech-to-text |
| NVIDIA cuDNN (`nvidia-cudnn-cu12`) | 9.10.2.21 | NVIDIA proprietary licence (cuDNN SLA); not redistributed by AgentDeck | GPU speech-to-text |
| pyserial | any | BSD-3-Clause | `tools/provision.py` |
| pytest | any | MIT | host tests |
| Claude Code CLI (`claude`) | installed by the user | Anthropic's terms | relay, runner and tasks call `claude -p` |

`tools/deploy_relay.sh` installs the speech-to-text packages into a virtual
environment on your server from PyPI; AgentDeck doesn't redistribute them.

## LGPL-3.0: AsyncTCP and ESPAsyncWebServer

AsyncTCP and ESPAsyncWebServer are licensed under the GNU Lesser General Public
License v3.0 and are statically linked into the firmware image. The Arduino core
is LGPL-2.1-or-later and is linked the same way. If you receive a built AgentDeck
firmware image, the LGPL gives you the right to replace these libraries with a
modified version and run the result. AgentDeck meets this by being built entirely
from source:

1. The complete source for the firmware is in this repository (`firmware/`), under
   the MIT licence, with the exact library versions pinned in
   `firmware/platformio.ini` (`lib_deps` and `platform`).
2. To use a modified library, point `lib_deps` at your copy, for example
   `ESP32Async/ESPAsyncWebServer @ symlink:///path/to/your/ESPAsyncWebServer`
   (or a Git URL or a folder under `firmware/lib/`), then rebuild:
   `cd firmware && pio run -e tdeck`.
3. Flash the result over USB (`pio run -e tdeck -t upload`). Over-the-air updates
   need the image signed with your own key; see [docs/OTA-KEYS.md](docs/OTA-KEYS.md)
   (`python3 tools/ota.py --keygen`, then one USB flash).

The source of the LGPL libraries themselves is at the URLs above, and PlatformIO
places it in `firmware/.pio/libdeps/tdeck/` during every build. Anyone shipping
pre-built AgentDeck devices must pass on this notice, the LGPL-3.0 and
LGPL-2.1 texts, and an offer of (or link to) the corresponding source.
