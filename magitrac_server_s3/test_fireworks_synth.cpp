// Host test for fireworks_synth.cpp (the Fireworks light show's sounds).
//
// Run from Terminal — NOT through the Arduino IDE (it writes a binary here —
// don't commit it):
//   cd /Users/tonyweston/magitrac/magitrac_server_s3
//   g++ -std=c++17 -O2 -Wall -I ../../Documents/Arduino/pixelpost_proto/src \
//       fireworks_synth.cpp test_fireworks_synth.cpp -o test_fireworks_synth \
//       && ./test_fireworks_synth [wav-dir]
// Prints each sound's length, peak and loudness every 100 ms.  With a
// directory it writes each sound there as a WAV, and show.wav: one whole
// 49 s show (and two pad taps) cued and mixed the way the server plays it,
// eight voices and all.  `afplay show.wav` to listen.
#ifndef ARDUINO
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <string>
#include <vector>
#include "fireworks_synth.h"
#include <pp_fireworks.h>

static const char* NAMES[FWS_COUNT] = { "launch", "whistle", "peony", "willow", "crackle", "titan" };
static int failures = 0;

static void check(bool ok, const char* what) {
    if (!ok) { printf("FAIL: %s\n", what); failures++; }
}

static void writeWav(const std::string& path, const std::vector<int16_t>& pcm) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { printf("can't write %s\n", path.c_str()); return; }
    uint32_t rate = FW_SYNTH_RATE, bytes = pcm.size() * 2, riff = 36 + bytes, fmtLen = 16, byteRate = rate * 2;
    uint16_t pcmFmt = 1, ch = 1, align = 2, bits = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmtLen, 4, 1, f); fwrite(&pcmFmt, 2, 1, f); fwrite(&ch, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byteRate, 4, 1, f); fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&bytes, 4, 1, f);
    fwrite(pcm.data(), 2, pcm.size(), f);
    fclose(f);
}

static float db(double rms) { return rms > 1e-9 ? 20.0f * (float)log10(rms) : -99; }

// One character per 100 ms, from silence ' ' to full scale '@'.
static std::string meter(const std::vector<int16_t>& p) {
    static const char RAMP[] = " .:-=+*#%@";
    std::string s;
    uint32_t win = FW_SYNTH_RATE / 10;
    for (uint32_t a = 0; a < p.size(); a += win) {
        double sum = 0;
        uint32_t b = a + win < p.size() ? a + win : (uint32_t)p.size();
        for (uint32_t i = a; i < b; i++) sum += (p[i] / 32768.0) * (p[i] / 32768.0);
        float d = db(sqrt(sum / (b - a)));
        int k = (int)((d + 54) / 6);
        s += RAMP[k < 0 ? 0 : k > 9 ? 9 : k];
    }
    return s;
}

// Loudest 100 ms window after `from` seconds, in dB.
static float loudestAfter(const std::vector<int16_t>& p, float from, float to) {
    uint32_t win = FW_SYNTH_RATE / 10;
    float best = -99;
    for (uint32_t a = (uint32_t)(from * FW_SYNTH_RATE); a + win <= p.size() && a < to * FW_SYNTH_RATE; a += win / 2) {
        double sum = 0;
        for (uint32_t i = a; i < a + win; i++) sum += (p[i] / 32768.0) * (p[i] / 32768.0);
        best = fmaxf(best, db(sqrt(sum / win)));
    }
    return best;
}

int main(int argc, char** argv) {
    std::string dir = argc > 1 ? argv[1] : "";
    std::vector<int16_t> pcm[FWS_COUNT];

    printf("%-8s %5s %6s  loudness every 100 ms\n", "sound", "secs", "peak");
    for (int w = 0; w < FWS_COUNT; w++) {
        pcm[w].assign(fwSoundFrames((FwSound)w), 0x5555);
        fwSoundRender((FwSound)w, pcm[w].data());
        int peak = 0;
        for (int16_t v : pcm[w]) peak = abs(v) > peak ? abs(v) : peak;
        float pk = db(peak / 32768.0);
        printf("%-8s %5.2f %5.1f  |%s|\n", NAMES[w], pcm[w].size() / (float)FW_SYNTH_RATE, pk, meter(pcm[w]).c_str());
        check(peak < 32767, "clips");
        check(pk > -30, "too quiet");
        std::vector<int16_t> again(pcm[w].size());
        fwSoundRender((FwSound)w, again.data());
        check(again == pcm[w], "not the same every time");
        check(abs(pcm[w].back()) < 50, "doesn't end in silence");
        if (!dir.empty()) writeWav(dir + "/" + NAMES[w] + ".wav", pcm[w]);
    }

    // The crackle should start when the sparks glitter: tau 0.55 of 70 ticks.
    float early = loudestAfter(pcm[FWS_CRACKLE], 0.45f, 0.65f);
    float late  = loudestAfter(pcm[FWS_CRACKLE], 0.8f, 1.3f);
    printf("crackle: %.1f dB just before the glitter, %.1f dB during it\n", early, late);
    check(late > early + 3, "crackle doesn't come in with the glitter");
    float tEarly = loudestAfter(pcm[FWS_TITAN], 1.9f, 2.2f);
    float tLate  = loudestAfter(pcm[FWS_TITAN], 2.6f, 3.4f);
    printf("titan:   %.1f dB before its glitter, %.1f dB during it\n", tEarly, tLate);
    check(tLate > tEarly, "titan's glitter doesn't come through");

    // A whole show, cued tick by tick as the server does, with two pad taps.
    const int posts = 6;
    const uint32_t start = 10 * ppfw::CYCLE, ticks = ppfw::CYCLE;
    struct Tap { uint32_t tick; uint8_t x, y; } taps[] = { { start + 150, 40, 60 }, { start + 400, 220, 200 } };
    struct Voice { const int16_t* d; uint32_t n; double pos, step; float gain; uint32_t seq; bool on; };
    Voice v[8] = {};
    uint32_t seq = 0, cues = 0, steals = 0;
    int bursts[FWS_COUNT] = {};
    const uint32_t perTick = FW_SYNTH_RATE / 50;
    std::vector<float> mix((ticks + 300) * perTick, 0.0f);
    for (uint32_t t = start; t < start + ticks; t++) {
        FwCue c[16];
        int n = fwCuesBetween(t - 1, t, posts, c, 16);
        for (const Tap& tp : taps)
            if (t >= tp.tick && t <= tp.tick + 200)
                n += fwTapCuesBetween(tp.tick, tp.x, tp.y, t - 1, t, posts, c + n, 16 - n);
        for (int i = 0; i < n; i++) {
            int pick = 0;
            for (int k = 0; k < 8; k++) {
                if (!v[k].on) { pick = k; break; }
                if (v[k].seq < v[pick].seq) pick = k;
            }
            if (v[pick].on) steals++;
            float g = c[i].volume / 127.0f;
            v[pick] = { pcm[c[i].sound].data(), (uint32_t)pcm[c[i].sound].size(), 0,
                        pow(2.0, c[i].pitch / 12.0), g * g, ++seq, true };
            cues++;
            bursts[c[i].sound]++;
        }
        for (uint32_t s = 0; s < perTick; s++) {
            float acc = 0;
            for (Voice& vo : v) {
                if (!vo.on) continue;
                uint32_t i = (uint32_t)vo.pos;
                if (i + 1 >= vo.n) { vo.on = false; continue; }
                double fr = vo.pos - i;
                acc += (float)((vo.d[i] * (1 - fr) + vo.d[i + 1] * fr) * vo.gain);
                vo.pos += vo.step;
            }
            mix[(t - start) * perTick + s] = acc;
        }
    }
    int clipped = 0;
    std::vector<int16_t> show(mix.size());
    for (size_t i = 0; i < mix.size(); i++) {
        float x = mix[i];
        if (fabsf(x) > 32767) { clipped++; x = x > 0 ? 32767 : -32767; }
        show[i] = (int16_t)x;
    }
    printf("show: %u cues (", cues);
    for (int w = 0; w < FWS_COUNT; w++) printf("%s%s %d", w ? ", " : "", NAMES[w], bursts[w]);
    printf("), %u voices stolen, %d samples clipped\n", steals, clipped);
    check(bursts[FWS_TITAN] == 1 && bursts[FWS_WHISTLE] == 1, "the big one isn't cued once");
    check(clipped < (int)FW_SYNTH_RATE / 100, "the show clips");
    if (!dir.empty()) writeWav(dir + "/show.wav", show);

    printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
#endif
