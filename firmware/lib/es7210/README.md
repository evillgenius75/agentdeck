# ES7210 driver (vendored)

Copied unchanged from LilyGO's T-Deck repository, commit
`9aac147a313975ad063594b3fe11e28a96d94936`, `lib/es7210/` (Espressif MIT
license, see the file headers). Used by `src/audio/mic.cpp` (M5d). The I2S
side of LilyGO's example (legacy core-2.0.9 driver) is not used; the firmware
reads the mic with core 3's `ESP_I2S`.
