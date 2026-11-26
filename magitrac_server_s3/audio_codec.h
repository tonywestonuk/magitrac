#pragma once
#include <stdint.h>
#include <stddef.h>

// Shared ES8388 codec on the M5Stack Module Audio v2.2.  Init once at
// boot (after M5.begin() — the codec's I²C is the internal Wire1 bus), then
// SamplePlayer (TX) and mic_spectrum (RX) both share the codec full-duplex
// (the organ synth is a second TX user, exclusive with SamplePlayer; with the
// vocoder on it also reads RX).  No I²S0 mutex needed any more — ES8388 has
// independent TX/RX paths on the same I²S peripheral, and the IDF driver runs
// separate DMA channels for each direction.

bool audioCodecInit();           // returns true on success
bool audioCodecReady();          // safe to call from anywhere

// Blocking write — call from a task only.  `bytes` should be a multiple
// of 4 (16-bit stereo frames).  Returns false on failure.
bool audioCodecPlay(const uint8_t* buf, size_t bytes);

// Blocking read — call from a task only.  `bytes` should be a multiple
// of 4 (16-bit stereo frames).  Returns false on failure.
bool audioCodecRecord(uint8_t* buf, size_t bytes);

// Read up to `bytes`, waiting at most `waitMs` for them (0 = only what is
// already buffered).  Returns the number of bytes read — 0 if none arrived or
// the codec isn't ready.
size_t audioCodecRecordSome(uint8_t* buf, size_t bytes, uint32_t waitMs);

// Swap the I2S DMA pool: low=true → small (~8 ms, low latency, for the organ);
// low=false → large (~45 ms, rides out SD jitter, for SamplePlayer).  Tears the
// I2S channel down + back up, so the audio task must not be streaming across the
// call — drive it from the organ activate/deactivate path (mutually exclusive
// with sample playback).  Cheap no-op if already in the requested mode.
void audioCodecSetLowLatency(bool low);

// THE sample rate — playback and the mic share it, fixed at codec init.  This
// is the one line to change (32000 or 44100): everything rate-dependent is
// derived from it — the codec's clocking, the render block, the DMA pools, the
// organ's delay lines and filters.  The organ's FX were tuned at 32 kHz; at
// 32000 every derived value is exactly the original.
static const uint32_t AUDIO_CODEC_RATE_HZ = 44100;
static_assert(AUDIO_CODEC_RATE_HZ == 32000 || AUDIO_CODEC_RATE_HZ == 44100,
              "the ES8388 setup only knows these two");

// A length in samples tuned at 32 kHz, at this rate (rounded): the same time.
static constexpr int audioAt32k(int n32) {
    return (int)(((int64_t)n32 * AUDIO_CODEC_RATE_HZ + 16000) / 32000);
}

// The organ renders 4 ms a block at any rate (128 frames at 32 kHz, 176 at
// 44.1 kHz), so whatever steps once per block keeps its timing.
static const int AUDIO_BLOCK_FRAMES = (int)(AUDIO_CODEC_RATE_HZ / 250);
