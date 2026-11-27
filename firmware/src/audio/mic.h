// Microphone (M5d): ES7210 ADC on its own I2S port, 16 kHz mono 16-bit.
// Records one voice question at a time into a PSRAM buffer on a background
// task; core::Endpointer decides when you've stopped talking.
// begin/start/poll/release/testLevels: loop/UI task only (they use I2C).
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../core/vad.h"

namespace audio::mic {

enum class State : uint8_t { Off, Idle, Recording, Stopped };

bool begin();    // probe + configure the ES7210; false if absent
bool present();

bool start();    // begin recording; false if absent or already busy
void stop();     // ask the recording to end now (any task)
State state();
core::Endpointer::Stop stopReason();  // valid once Stopped (None = stopped by you)
bool heardSpeech();
uint16_t level();       // current RMS for a level bar
uint32_t elapsedMs();

// The recording, valid while Stopped and until release().
const int16_t* samples();
size_t sampleCount();
void release();  // back to Idle

void poll();     // power the ADC down after a recording ends

// Debug (serial "mic_test"): record `ms` and report the RMS of each channel.
bool testLevels(uint32_t ms, uint16_t& left, uint16_t& right);

}  // namespace audio::mic
