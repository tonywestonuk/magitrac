#include "fireworks_synth.h"
#include <math.h>
#include <pp_fireworks.h>

namespace {

constexpr float SR     = (float)FW_SYNTH_RATE;
constexpr float TWO_PI = 6.2831853f;

uint32_t frames(float seconds) { return (uint32_t)(seconds * SR); }

// Per-sample multiplier that decays by 1/e in tau seconds.  Envelopes step by
// multiplying: an expf per sample would make the big one take most of a
// second to build on the server.
float decayK(float tau) { return expf(-1.0f / (tau * SR)); }

struct Noise {
    uint32_t s;
    explicit Noise(uint32_t seed) : s(seed ? seed : 1) {}
    uint32_t bits() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    float operator()() { return (int32_t)bits() * (1.0f / 2147483648.0f); }   // -1..1
    float uni() { return (bits() >> 8) * (1.0f / 16777216.0f); }               // 0..1
};

struct Pole {
    float a = 1, z = 0;
    void  set(float hz) { a = 1.0f - expf(-TWO_PI * hz / SR); }
    float lp(float x) { z += a * (x - z); return z; }
    float hp(float x) { return x - lp(x); }
};

// Band-pass whose centre can move (set it every few dozen samples).
struct Svf {
    float lo = 0, bd = 0, f = 0, damp = 1;
    void  set(float hz, float q) { f = 2.0f * sinf(3.14159265f * hz / SR); damp = 1.0f / q; }
    float bp(float x) { lo += f * bd; float hi = x - lo - damp * bd; bd += f * hi; return bd; }
};

// ── A burst ───────────────────────────────────────────────────────────────────
// The crack of the charge, the boom of the shell's body (noise whose filter
// closes as it dies), a falling sine felt more than heard, and the rumble that
// rolls on.
struct BangSpec {
    float crack, crackTau;
    float boom, boomTau, boomHz;
    float thump, thumpHz, thumpTau;
    float rumble, rumbleTau;
};

struct Bang {
    BangSpec b;
    Noise    n;
    Pole     crackHp, boomLp, rum1, rum2;
    float    cEnv, bEnv, tEnv, rEnv, cK, bK, tK, rK;
    float    closing = 1, closeK, bend = 1.2f, bendK, phase = 0;
    uint32_t i = 0;

    Bang(const BangSpec& spec, uint32_t seed) : b(spec), n(seed) {
        crackHp.set(500); rum1.set(160); rum2.set(160);
        cEnv = b.crack; bEnv = b.boom; tEnv = b.thump; rEnv = b.rumble;
        cK = decayK(b.crackTau); bK = decayK(b.boomTau); tK = decayK(b.thumpTau); rK = decayK(b.rumbleTau);
        closeK = decayK(0.12f); bendK = decayK(0.04f);
    }
    float next() {
        if ((i & 31) == 0) boomLp.set(110 + b.boomHz * closing);
        float att1 = i < 22  ? i / 22.0f  : 1.0f;     // 1 ms
        float att3 = i < 66  ? i / 66.0f  : 1.0f;     // 3 ms
        float attR = i < 900 ? i / 900.0f : 1.0f;     // 40 ms
        float x = n();
        float s = crackHp.hp(x) * cEnv * att1
                + boomLp.lp(x) * bEnv * att3 * 1.2f
                + rum2.lp(rum1.lp(x)) * rEnv * attR * 2.5f;
        if (tEnv > 1e-4f) {
            phase += TWO_PI * b.thumpHz * (1.0f + bend) / SR;
            if (phase > TWO_PI) phase -= TWO_PI;
            s += sinf(phase) * tEnv * att1;
            tEnv *= tK; bend *= bendK;
        }
        cEnv *= cK; bEnv *= bK; rEnv *= rK; closing *= closeK;
        i++;
        return s;
    }
};

// Reflections off whatever is around: delayed, duller copies of what has
// already been written (so they echo their own echoes, more faintly).
struct Echoes {
    int      count = 0;
    uint32_t d[3];
    float    g[3];
    Pole     lp[3];
    void add(float seconds, float gain, float hz) { d[count] = frames(seconds); g[count] = gain; lp[count].set(hz); count++; }
    float tap(const int16_t* out, uint32_t i) {
        float s = 0;
        for (int k = 0; k < count; k++)
            if (i >= d[k]) s += g[k] * lp[k].lp(out[i - d[k]] * (1.0f / 32767.0f));
        return s;
    }
};

// ── Falling sparks ────────────────────────────────────────────────────────────
// A hiss that swells in and dies away, with a slow grain so it isn't steady.
struct Sizzle {
    Noise n;
    Pole  hp1, hp2, grainLp;
    float start, peak, env = 0, k;
    float hold = 0;
    explicit Sizzle(uint32_t seed, float startS, float peakS, float tau) : n(seed), start(startS), peak(peakS) {
        hp1.set(2800); hp2.set(2800); grainLp.set(30); k = decayK(tau);
    }
    float next(float t) {
        if (t < start) return 0;
        if (t < peak) env = (t - start) / (peak - start); else env *= k;
        if (n.uni() < 1.0f / 260) hold = n.uni();
        float grain = 0.45f + 0.55f * grainLp.lp(hold) * 1.6f;
        return hp2.hp(hp1.hp(n())) * env * grain;
    }
};

// Crackle: sharp clicks at random, `rate` a second; now and then a fatter pop.
struct Crackles {
    Noise n;
    Pole  hp, popLp;
    float env = 0, k = 0, pop = 0, popK = 0;
    explicit Crackles(uint32_t seed) : n(seed) { hp.set(1800); popLp.set(900); }
    float next(float rate) {
        if (rate > 0 && n.uni() < rate / SR) {
            float a = n.uni();
            a = 0.2f + 0.8f * a * a;
            if (a > env) { env = a; k = decayK(0.0012f + 0.0025f * n.uni()); }
            if (n.uni() < 0.12f) { pop = 0.5f + 0.5f * n.uni(); popK = decayK(0.006f + 0.006f * n.uni()); }
        }
        float x = n();
        float s = hp.hp(x) * env + popLp.lp(x) * pop * 3.0f;
        env *= k; pop *= popK;
        return s;
    }
};

// Rate envelope: nothing before `from`, up to `rate` by `full`, falling away
// to nothing at `to`.
float rateAt(float t, float from, float full, float to, float rate) {
    if (t < from || t >= to) return 0;
    if (t < full) return rate * (t - from) / (full - from);
    float u = (to - t) / (to - full);
    return rate * u * u;
}

// The mortar's lift charge as the shell leaves the tube: a low body whose
// pitch drops, the tube's hollow ring, and a sharp pop on the front.
struct Mortar {
    Noise n;
    Pole  popLp;
    Svf   tube;
    float env, k, tubeEnv, tubeK, popEnv, popK, bend = 1.5f, bendK, phase = 0, hz;
    Mortar(uint32_t seed, float level, float baseHz, float tau) : n(seed), env(level), hz(baseHz) {
        popLp.set(2500); tube.set(baseHz * 4.0f, 4.0f);
        k = decayK(tau); tubeEnv = level * 0.9f; tubeK = decayK(tau * 0.6f);
        popEnv = level * 0.7f; popK = decayK(0.004f); bendK = decayK(0.025f);
    }
    float next() {
        if (env < 1e-4f) return 0;
        phase += TWO_PI * hz * (1.0f + bend) / SR;
        if (phase > TWO_PI) phase -= TWO_PI;
        float x = n();
        float s = sinf(phase) * env + tube.bp(x) * tubeEnv * 2.0f + popLp.lp(x) * popEnv * 2.0f;
        env *= k; tubeEnv *= tubeK; popEnv *= popK; bend *= bendK;
        return s;
    }
};

void write(int16_t* out, uint32_t i, uint32_t total, float s) {
    uint32_t left = total - i;
    if (left < 1800) s *= left / 1800.0f;          // the last 80 ms fade
    float v = s * 32767.0f;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32767.0f) v = -32767.0f;
    out[i] = (int16_t)lrintf(v);
}

// ── The sounds ────────────────────────────────────────────────────────────────

void launch(int16_t* out, uint32_t total) {
    Mortar m(0x77, 0.11f, 70, 0.05f);
    for (uint32_t i = 0; i < total; i++) write(out, i, total, m.next());
}

void whistle(int16_t* out, uint32_t total) {
    Noise    n(0x5EED);
    Svf      air;
    Mortar   m(0x99, 0.22f, 50, 0.08f);
    Crackles tail(0x3141);
    float    phase = 0;
    for (uint32_t i = 0; i < total; i++) {
        float t  = i / SR;
        float hz = 1000.0f * powf(2.6f, t / 2.0f) * (1.0f + 0.012f * sinf(TWO_PI * 7.0f * t));
        if ((i & 31) == 0) air.set(hz, 6.0f);
        phase += TWO_PI * hz / SR;
        if (phase > TWO_PI) phase -= TWO_PI;
        float env  = t < 0.25f ? t / 0.25f : 1.0f + 0.3f * (t - 0.25f);   // swells as it climbs
        float tone = sinf(phase) * 0.10f + air.bp(n()) * 0.035f;
        write(out, i, total, tone * env + m.next() + tail.next(30) * 0.05f);
    }
}

void peony(int16_t* out, uint32_t total) {
    Bang   b({ 0.55f, 0.022f,  0.75f, 0.30f, 900,  0.45f, 48, 0.13f,  0.55f, 0.8f }, 0xBEEF);
    Echoes e;
    e.add(0.19f, 0.30f, 2000); e.add(0.47f, 0.18f, 1500);
    for (uint32_t i = 0; i < total; i++) write(out, i, total, 0.6f * b.next() + e.tap(out, i));
}

void willow(int16_t* out, uint32_t total) {
    Bang   b({ 0.30f, 0.025f,  0.65f, 0.40f, 700,  0.40f, 44, 0.15f,  0.55f, 1.0f }, 0xF00D);
    Sizzle z(0x5122, 0.25f, 0.9f, 0.9f);
    Echoes e;
    e.add(0.21f, 0.28f, 1800); e.add(0.52f, 0.16f, 1300);
    for (uint32_t i = 0; i < total; i++) {
        float t = i / SR;
        write(out, i, total, 0.65f * b.next() + e.tap(out, i) + z.next(t) * 0.07f);
    }
}

void crackle(int16_t* out, uint32_t total) {
    Bang     b({ 0.50f, 0.020f,  0.55f, 0.25f, 1000, 0.35f, 52, 0.11f,  0.45f, 0.7f }, 0xC0DE);
    Crackles c(0xC4AC);
    Echoes   e;
    e.add(0.18f, 0.28f, 2200); e.add(0.44f, 0.16f, 1600);
    for (uint32_t i = 0; i < total; i++) {
        float t = i / SR;
        write(out, i, total, 0.65f * b.next() + e.tap(out, i) + c.next(rateAt(t, 0.7f, 0.82f, 1.8f, 280)) * 0.42f);
    }
}

void titan(int16_t* out, uint32_t total) {
    Bang     b({ 0.70f, 0.030f,  1.00f, 0.60f, 700,  0.80f, 34, 0.30f,  0.80f, 1.8f }, 0x717A);
    Sizzle   z(0x5133, 1.0f, 2.0f, 1.4f);
    Crackles c(0xC4AD);
    Echoes   e;
    e.add(0.25f, 0.30f, 1200); e.add(0.62f, 0.22f, 1000); e.add(1.15f, 0.14f, 800);
    for (uint32_t i = 0; i < total; i++) {
        float t = i / SR;
        float s = 0.6f * b.next() + e.tap(out, i) + z.next(t) * 0.05f
                + c.next(rateAt(t, 2.3f, 2.6f, 5.0f, 340)) * 0.38f;
        write(out, i, total, s);
    }
}

}  // namespace

uint32_t fwSoundFrames(FwSound which) {
    switch (which) {
        case FWS_LAUNCH:  return frames(0.4f);
        case FWS_WHISTLE: return frames(2.04f);
        case FWS_PEONY:   return frames(2.4f);
        case FWS_WILLOW:  return frames(3.2f);
        case FWS_CRACKLE: return frames(2.4f);
        case FWS_TITAN:   return frames(5.6f);
        default:          return 0;
    }
}

void fwSoundRender(FwSound which, int16_t* out) {
    uint32_t total = fwSoundFrames(which);
    switch (which) {
        case FWS_LAUNCH:  launch(out, total);  break;
        case FWS_WHISTLE: whistle(out, total); break;
        case FWS_PEONY:   peony(out, total);   break;
        case FWS_WILLOW:  willow(out, total);  break;
        case FWS_CRACKLE: crackle(out, total); break;
        case FWS_TITAN:   titan(out, total);   break;
        default: break;
    }
}

// ── When ──────────────────────────────────────────────────────────────────────

namespace {

FwSound burstSound(ppfw::Kind k) {
    switch (k) {
        case ppfw::WILLOW:  return FWS_WILLOW;
        case ppfw::CRACKLE: return FWS_CRACKLE;
        case ppfw::TITAN:   return FWS_TITAN;
        default:            return FWS_PEONY;
    }
}

struct CueList {
    FwCue* out;
    int    max, n = 0;
    int    merged[FWS_COUNT] = {};    // cues of each sound in this list so far
    int    first[FWS_COUNT];
    CueList(FwCue* o, int m) : out(o), max(m) { for (int i = 0; i < FWS_COUNT; i++) first[i] = -1; }

    void push(const FwCue& c, bool merge) {
        if (merge && first[c.sound] >= 0) {
            // n bursts at once: one voice, about 2 dB louder per doubling.
            int k = ++merged[c.sound];
            float g = sqrtf(1.0f + 0.25f * log2f((float)k));
            FwCue& f = out[first[c.sound]];
            f.volume = (uint8_t)fminf(255.0f, f.volume * g / sqrtf(1.0f + 0.25f * log2f((float)(k - 1))));
            return;
        }
        if (n >= max) return;
        if (merge) { first[c.sound] = n; merged[c.sound] = 1; }
        out[n++] = c;
    }
};

void cueShell(const ppfw::Shell& s, uint32_t from, uint32_t to, CueList& cl) {
    bool big = s.kind == ppfw::TITAN;
    if (s.t0 > from && s.t0 <= to) {
        // Each tube pops at its own pitch; tubes firing together merge.
        if (big) cl.push({ FWS_WHISTLE, 0, 127 }, false);
        else     cl.push({ FWS_LAUNCH, (ppfw::rnd(s.seed, 40) - 0.5f) * 6.0f, 110 }, true);
    }
    uint32_t burst = s.t0 + s.rise;
    if (burst > from && burst <= to) {
        // Higher bursts are bigger shells: a touch deeper.
        float pitch = big ? 0 : (ppfw::rnd(s.seed, 41) - 0.5f) * 3.0f - (s.h - 0.7f) * 4.0f;
        uint8_t vol = big ? 127 : (uint8_t)(110 + 17 * ppfw::rnd(s.seed, 42));
        cl.push({ burstSound(s.kind), pitch, vol }, true);
    }
}

}  // namespace

int fwCuesBetween(uint32_t from, uint32_t to, int posts, FwCue* out, int max) {
    if (to <= from) return 0;
    CueList cl(out, max);
    ppfw::forEachShell(to, posts, [&](const ppfw::Shell& s) { cueShell(s, from, to, cl); });
    return cl.n;
}

int fwTapCuesBetween(uint32_t tapTick, uint8_t x, uint8_t y, uint32_t from, uint32_t to,
                     int posts, FwCue* out, int max) {
    if (to <= from) return 0;
    CueList cl(out, max);
    cueShell(ppfw::tapShell(tapTick, x, y, posts), from, to, cl);
    return cl.n;
}
