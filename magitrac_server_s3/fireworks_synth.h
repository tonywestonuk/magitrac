#pragma once
#include <stdint.h>

// The Fireworks light show's sounds, synthesised (no sample files): rocket
// launches, the big one's whistle, and a burst for each kind of shell.  Mono
// 16-bit at FW_SYNTH_RATE; the sample player resamples them like any other.
// Pure code — no Arduino — so test_fireworks_synth.cpp can run it on the Mac.

enum FwSound : uint8_t {
    FWS_LAUNCH,     // the mortar's quiet pop as a shell leaves its tube
    FWS_WHISTLE,    // the big one's 2 s climb: a rising whistle, ends at its burst
    FWS_PEONY,      // crack, boom, rumble, two echoes
    FWS_WILLOW,     // a softer boom, then the long hiss of falling sparks
    FWS_CRACKLE,    // a bang, then the crackle as the sparks glitter out (0.7 s on)
    FWS_TITAN,      // the big one: a huge boom and rumble, glittering from 2.4 s
    FWS_COUNT
};

static const uint32_t FW_SYNTH_RATE = 22050;

uint32_t fwSoundFrames(FwSound which);
// Fills fwSoundFrames(which) samples.  The same every time.
void     fwSoundRender(FwSound which, int16_t* out);

// ── When ──────────────────────────────────────────────────────────────────────
// The show's timetable is pp_fireworks.h (pixelpost_proto), the same code the
// posts draw from, so these land on the posts' launches and bursts.

struct FwCue {
    FwSound sound;
    float   pitch;      // semitones
    uint8_t volume;     // as samplePlayBuffer: 127 = as rendered
};

// The cues due as the show's tick moves from `from` (exclusive) to `to`, for
// `posts` posts.  They all play at once, so launches or bursts of one sound
// merge into one louder cue (a span longer than a tick is a catch-up after a
// stall).  Returns how many it wrote (up to `max`).
int fwCuesBetween(uint32_t from, uint32_t to, int posts, FwCue* out, int max);
// The same for a rocket a pad tap launched at `tapTick`.
int fwTapCuesBetween(uint32_t tapTick, uint8_t x, uint8_t y, uint32_t from, uint32_t to,
                     int posts, FwCue* out, int max);
