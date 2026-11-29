// Microphone (M5d): ES7210 ADC on its own I2S port, 16 kHz mono 16-bit.
// Records one voice question at a time on a background task, compressing it
// to IMA ADPCM (core::AdpcmEncoder, 4:1) as it goes into a PSRAM buffer that
// exists only while a recording is held (M5e). core::Endpointer decides when
// you've stopped talking.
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

// The recording as IMA ADPCM blocks, valid while Stopped and until release().
const uint8_t* data();
size_t bytes();
size_t sampleCount();  // samples recorded (for "too short" checks)
void release();        // back to Idle; frees the buffer
// Stop (if recording) and free the buffer once the recording has ended,
// without waiting: poll() finishes the job. UI task only.
void discard();

void poll();     // power the ADC down after a recording ends

// Debug (serial "mic_test"): record `ms` and report the RMS of each channel.
bool testLevels(uint32_t ms, uint16_t& left, uint16_t& right);

}  // namespace audio::mic
