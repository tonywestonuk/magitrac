#include <Arduino.h>
#include <esp_heap_caps.h>
#include <pixelpost_proto.h>
#include <pp_fireworks.h>
#include "fireworks_sound.h"
#include "fireworks_synth.h"
#include "SamplePlayer.h"
#include "drawbar_organ.h"
#include "midi_player.h"
#include "sample_record.h"
#include "MagiMsg.h"
#include "debug_log.h"

void pixelpostShowState(uint8_t* effect, uint8_t* posts, bool* lit);   // pixelpost_send.ino

namespace {

// Cues run this far ahead of the clock: the sample player's DMA queue holds
// ~45 ms, and a post draws a tick up to 20 ms after it starts.  So the bang
// lands with the flash (and the audience, further off, hears it just after).
constexpr uint32_t LEAD_MS     = 40;
constexpr uint32_t MAX_CATCHUP = 5;      // ticks: after a stall, drop late cues rather than bunch them
constexpr uint32_t RETRY_MS    = 30000;  // after PSRAM ran short

int16_t* s_pcm[FWS_COUNT] = {};
int      s_built    = 0;
uint32_t s_retryAt  = 0;
bool     s_running  = false;
uint32_t s_lastTick = 0;
int      s_voices[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };   // what we started, to stop it
int      s_nextVoice = 0;

struct Tap { uint32_t tick, cuedTo; uint8_t x, y; bool used; };
constexpr int TAPS = 4;
portMUX_TYPE s_tapMux = portMUX_INITIALIZER_UNLOCKED;
Tap          s_taps[TAPS] = {};
int          s_nextTap = 0;

// One sound per call, so the loop task never stalls for long (the big one
// takes the longest).  True once all are there.
bool buildNext() {
    if (s_built == FWS_COUNT) return true;
    if (s_retryAt && (int32_t)(millis() - s_retryAt) < 0) return false;
    FwSound w = (FwSound)s_built;
    int16_t* p = (int16_t*)heap_caps_malloc(fwSoundFrames(w) * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!p) {
        debugPrintf("[FW] no PSRAM for sound %d (%u bytes) - trying again in 30 s\n",
                    (int)w, (unsigned)(fwSoundFrames(w) * sizeof(int16_t)));
        s_retryAt = millis() + RETRY_MS;
        return false;
    }
    uint32_t t0 = millis();
    fwSoundRender(w, p);
    s_pcm[w] = p;
    s_built++;
    s_retryAt = 0;
    debugPrintf("[FW] sound %d built in %u ms\n", (int)w, (unsigned)(millis() - t0));
    return s_built == FWS_COUNT;
}

void play(const FwCue* c, int n) {
    for (int i = 0; i < n; i++) {
        s_voices[s_nextVoice] = samplePlayBuffer(s_pcm[c[i].sound], fwSoundFrames(c[i].sound),
                                                 FW_SYNTH_RATE, c[i].pitch, c[i].volume);
        s_nextVoice = (s_nextVoice + 1) % 8;
    }
}

// Fireworks is no longer what's heard: fade what's still ringing (the big
// one's tail runs 5 s) so it doesn't carry over another effect or a song.  A
// handle whose voice has ended or been reused stops nothing.
void silence() {
    for (int& h : s_voices) { sampleStopVoice(h); h = -1; }
}

}  // namespace

void fireworksSoundTap(uint8_t x, uint8_t y) {
    uint32_t tick = millis() / 20;
    portENTER_CRITICAL(&s_tapMux);
    s_taps[s_nextTap] = { tick, tick - 1, x, y, true };
    s_nextTap = (s_nextTap + 1) % TAPS;
    portEXIT_CRITICAL(&s_tapMux);
}

void fireworksSoundTick() {
    uint8_t effect, posts;
    bool    lit;
    pixelpostShowState(&effect, &posts, &lit);
    // Quiet under a song, the editor's preview, the organ, and ADD SAMPLE (a
    // take must not catch the bangs, nor its playback lose a voice to them).
    if (effect != ppfw::EFFECT_ID || !lit || !posts || sequencerIsRunning() || sequencerIsPreviewing() ||
        organActive() || sampleRecState() != SAMPLE_REC_IDLE) {
        if (s_running) silence();
        s_running = false;
        portENTER_CRITICAL(&s_tapMux);
        for (Tap& t : s_taps) t.used = false;
        portEXIT_CRITICAL(&s_tapMux);
        return;
    }
    if (!buildNext()) return;

    uint32_t now = (millis() + LEAD_MS) / 20;
    if (!s_running) {                    // just came on: from here, no catching up
        s_running  = true;
        s_lastTick = now;
    }
    FwCue c[16];
    if (now != s_lastTick) {
        uint32_t from = now - s_lastTick > MAX_CATCHUP ? now - MAX_CATCHUP : s_lastTick;
        play(c, fwCuesBetween(from, now, posts, c, 16));
        s_lastTick = now;
    }

    // A tap's rocket is on its way the moment it's seen: its launch plays at
    // once, its burst on time.
    Tap taps[TAPS];
    portENTER_CRITICAL(&s_tapMux);
    memcpy(taps, s_taps, sizeof(taps));
    for (Tap& t : s_taps) {
        if (!t.used) continue;
        t.cuedTo = now;
        if (now > t.tick + ppfw::TAP_RISE + 5) t.used = false;
    }
    portEXIT_CRITICAL(&s_tapMux);
    for (const Tap& t : taps)
        if (t.used && now > t.cuedTo)
            play(c, fwTapCuesBetween(t.tick, t.x, t.y, t.cuedTo, now, posts, c, 16));
}
