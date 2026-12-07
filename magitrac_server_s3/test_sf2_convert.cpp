// Host test for sf2_convert: synthetic SoundFonts (pitch, loops, layers, stereo,
// zone merging, fitting) played back through a copy of the FM-1's own decoder
// (SPAMPY firmware/src/eng_sample.c sample_next / sample_render, with FM-1_1013's
// full-precision step), then every
// preset of any real .sf2 named on the command line.  With -o DIR it writes
// each real preset's scale and chord as DIR/<n>.wav to listen to.
//
//   g++ -std=c++11 -O2 -I . sf2_convert.cpp test_sf2_convert.cpp -o /tmp/test_sf2 && \
//     /tmp/test_sf2 [-o DIR] [file.sf2 ...]
#ifndef ARDUINO   // (a host test: the sketch build skips it)
#include "sf2_convert.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <string>
#include <vector>

static int fails = 0, checks = 0;
static void check(bool ok, const char* what) {
    checks++;
    if (!ok) { fails++; printf("  FAIL: %s\n", what); }
}

// ---- the slot, read as the FM-1 reads it --------------------------------------
struct FmZone { uint32_t off, n, ls, le, rate; int16_t root16, pred; uint8_t idx, lo, hi, looped; };
static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

static uint32_t crc32(const uint8_t* p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

// smp_user_scan + smp_zone_ok: true = the FM-1 would take this slot
static bool slotValid(const uint8_t* img, std::vector<FmZone>* zs, const char** why) {
    *why = "";
    if (rd32(img) != SF_SLOT_MAGIC || rd16(img + 4) != 1) { *why = "magic/version"; return false; }
    int nz = img[6];
    uint32_t dl = rd32(img + 16);
    if (!nz || nz > 16) { *why = "zone count"; return false; }
    if (dl > SF_SLOT_SIZE - SF_SLOT_DATA) { *why = "data_len"; return false; }
    if (crc32(img + SF_SLOT_DATA, dl) != rd32(img + 20)) { *why = "crc"; return false; }
    zs->clear();
    for (int i = 0; i < nz; i++) {
        const uint8_t* e = img + 32 + i * 28;
        FmZone z = { rd32(e), rd32(e + 4), rd32(e + 8), rd32(e + 12), rd32(e + 16), (int16_t)rd16(e + 20),
                     (int16_t)rd16(e + 22), e[24], e[25], e[26], e[27] };
        bool ok = z.off <= dl && z.n <= 2u * SF_SLOT_SIZE && z.off + (z.n + 1u) / 2u <= dl && z.idx <= 88u &&
                  z.rate && z.rate <= 4u << 16 && z.ls <= z.le && z.le < z.n && z.lo <= z.hi;
        if (!ok) { *why = "zone"; return false; }
        zs->push_back(z);
    }
    return true;
}

static const int16_t IMA_STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
    4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767};
static const int8_t IMA_IDX[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
static int32_t clampi(int32_t v, int32_t a, int32_t b) { return v < a ? a : v > b ? b : v; }

struct Voice { uint32_t pos = 0, frac = 0; int32_t pred = 0, idx = 0, prev = 0, cur = 0; bool ended = false, gate = true; };

static int32_t sampleNext(const uint8_t* data, const FmZone& z, Voice& v) {
    uint32_t b = data[z.off + (v.pos >> 1)], code = (v.pos & 1) ? b >> 4 : b & 15;
    int32_t step = IMA_STEP[v.idx], vd = step >> 3;
    if (code & 4) vd += step;
    if (code & 2) vd += step >> 1;
    if (code & 1) vd += step >> 2;
    v.pred = clampi(v.pred + ((code & 8) ? -vd : vd), -32768, 32767);
    v.idx = clampi(v.idx + IMA_IDX[code & 7], 0, 88);
    v.pos++;
    if (v.pos > z.le && z.looped && (z.looped != 2 || v.gate)) { v.pos = z.ls; v.pred = z.pred; v.idx = z.idx; }
    return v.pred;
}

// note at 44.1 kHz for `secs`, the key let go after `gateSecs`; no envelope
static std::vector<float> render(const uint8_t* img, int note, double secs, double gateSecs = 1e9) {
    std::vector<FmZone> zs;
    const char* why;
    std::vector<float> out((size_t)(secs * 44100), 0.0f);
    if (!slotValid(img, &zs, &why)) return out;
    int zi = -1;
    for (size_t i = 0; i < zs.size(); i++) if (note >= zs[i].lo && note <= zs[i].hi) zi = (int)i;
    if (zi < 0) return out;
    const FmZone& z = zs[zi];
    const uint8_t* data = img + SF_SLOT_DATA;
    int32_t d16 = clampi(note * 16 - z.root16, -1536, 576);
    uint32_t r = (uint32_t)lround(pow(2.0, d16 / 192.0) * 65536.0);
    uint32_t stepq = (uint32_t)(((uint64_t)r * z.rate) >> 16);
    Voice v;
    v.cur = sampleNext(data, z, v);
    for (size_t i = 0; i < out.size(); i++) {
        v.gate = i < gateSecs * 44100;
        v.frac += stepq;
        while (v.frac >= 65536u) {
            v.frac -= 65536u;
            v.prev = v.cur;
            if (v.pos >= z.n) { v.ended = true; v.cur = 0; break; }
            v.cur = sampleNext(data, z, v);
        }
        if (v.ended) break;
        out[i] = (float)(v.prev + (((v.cur - v.prev) * (int32_t)(v.frac >> 1)) >> 15));
    }
    return out;
}

static double pitchHz(const std::vector<float>& x, double t0, double t1) {   // rising zero crossings
    size_t a = (size_t)(t0 * 44100), b = (size_t)(t1 * 44100);
    if (b > x.size()) b = x.size();
    double first = -1, last = -1;
    int n = 0;
    for (size_t i = a + 1; i < b; i++)
        if (x[i - 1] < 0 && x[i] >= 0) {
            double t = (i - 1) + x[i - 1] / (x[i - 1] - x[i]);
            if (first < 0) first = t;
            last = t;
            n++;
        }
    return n > 1 ? (n - 1) * 44100.0 / (last - first) : 0;
}
static double cents(double f, double ref) { return 1200.0 * log2(f / ref); }
static float peakOf(const std::vector<float>& x, double t0, double t1) {
    float p = 0;
    for (size_t i = (size_t)(t0 * 44100); i < x.size() && i < t1 * 44100; i++) p = fabsf(x[i]) > p ? fabsf(x[i]) : p;
    return p;
}

// ---- a SoundFont written in memory ----------------------------------------------
struct SfBuild {
    struct Sh { char name[20]; uint32_t start, end, ls, le, rate; uint8_t root; int8_t corr; uint16_t link, type; };
    struct Zn { std::vector<std::pair<uint16_t, uint16_t>> g; };
    struct In { std::vector<Zn> zones; };
    struct Pr { char name[20]; uint16_t prog, bank; std::vector<Zn> zones; };
    std::vector<int16_t> smpl;
    std::vector<Sh> sh;
    std::vector<In> inst;
    std::vector<Pr> pre;

    int sample(const std::vector<int16_t>& d, uint32_t rate, uint8_t root, uint32_t ls, uint32_t le,
               int8_t corr = 0, uint16_t type = 1, uint16_t link = 0) {
        Sh s = {};
        snprintf(s.name, sizeof s.name, "s%d", (int)sh.size());
        s.start = (uint32_t)smpl.size();
        s.end = s.start + (uint32_t)d.size();
        s.ls = s.start + ls; s.le = s.start + le;
        s.rate = rate; s.root = root; s.corr = corr; s.type = type; s.link = link;
        smpl.insert(smpl.end(), d.begin(), d.end());
        smpl.insert(smpl.end(), 46, 0);
        sh.push_back(s);
        return (int)sh.size() - 1;
    }
    static uint16_t range(int lo, int hi) { return (uint16_t)(lo | hi << 8); }

    std::vector<uint8_t> build() const {
        std::vector<uint8_t> pdta, sdta, f;
        auto p8 = [](std::vector<uint8_t>& v, uint32_t x) { v.push_back((uint8_t)x); };
        auto p16 = [&](std::vector<uint8_t>& v, uint32_t x) { p8(v, x); p8(v, x >> 8); };
        auto p32 = [&](std::vector<uint8_t>& v, uint32_t x) { p16(v, x); p16(v, x >> 16); };
        auto name = [&](std::vector<uint8_t>& v, const char* s, int n) { for (int i = 0; i < n; i++) p8(v, i < (int)strlen(s) ? s[i] : 0); };
        auto chunk = [&](std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& body) {
            out.insert(out.end(), id, id + 4); p32(out, (uint32_t)body.size());
            out.insert(out.end(), body.begin(), body.end());
            if (body.size() & 1) out.push_back(0);
        };
        std::vector<uint8_t> phdr, pbag, pmod(10, 0), pgen, ihdr, ibag, imod(10, 0), igen, shdr;
        uint32_t nb = 0, ng = 0;
        for (const Pr& p : pre) {
            name(phdr, p.name, 20); p16(phdr, p.prog); p16(phdr, p.bank); p16(phdr, nb); p32(phdr, 0); p32(phdr, 0); p32(phdr, 0);
            for (const Zn& z : p.zones) { p16(pbag, ng); p16(pbag, 0); nb++; for (auto& g : z.g) { p16(pgen, g.first); p16(pgen, g.second); ng++; } }
        }
        name(phdr, "EOP", 20); p16(phdr, 0); p16(phdr, 0); p16(phdr, nb); p32(phdr, 0); p32(phdr, 0); p32(phdr, 0);
        p16(pbag, ng); p16(pbag, 0);
        p32(pgen, 0);
        nb = ng = 0;
        for (const In& in : inst) {
            name(ihdr, "inst", 20); p16(ihdr, nb);
            for (const Zn& z : in.zones) { p16(ibag, ng); p16(ibag, 0); nb++; for (auto& g : z.g) { p16(igen, g.first); p16(igen, g.second); ng++; } }
        }
        name(ihdr, "EOI", 20); p16(ihdr, nb);
        p16(ibag, ng); p16(ibag, 0);
        p32(igen, 0);
        for (const Sh& s : sh) {
            name(shdr, s.name, 20); p32(shdr, s.start); p32(shdr, s.end); p32(shdr, s.ls); p32(shdr, s.le);
            p32(shdr, s.rate); p8(shdr, s.root); p8(shdr, (uint8_t)s.corr); p16(shdr, s.link); p16(shdr, s.type);
        }
        name(shdr, "EOS", 46);
        pdta.insert(pdta.end(), {'p', 'd', 't', 'a'});
        chunk(pdta, "phdr", phdr); chunk(pdta, "pbag", pbag); chunk(pdta, "pmod", pmod); chunk(pdta, "pgen", pgen);
        chunk(pdta, "inst", ihdr); chunk(pdta, "ibag", ibag); chunk(pdta, "imod", imod); chunk(pdta, "igen", igen);
        chunk(pdta, "shdr", shdr);
        std::vector<uint8_t> sm;
        for (int16_t v : smpl) p16(sm, (uint16_t)v);
        sdta.insert(sdta.end(), {'s', 'd', 't', 'a'});
        chunk(sdta, "smpl", sm);
        std::vector<uint8_t> info = {'I', 'N', 'F', 'O'}, ifil = {2, 0, 1, 0};
        chunk(info, "ifil", ifil);
        std::vector<uint8_t> body = {'s', 'f', 'b', 'k'};
        chunk(body, "LIST", info); chunk(body, "LIST", sdta); chunk(body, "LIST", pdta);
        chunk(f, "RIFF", body);
        return f;
    }
};

struct MemIo { std::vector<uint8_t> d; };
static bool memRead(void* ctx, uint32_t off, void* dst, uint32_t n) {
    MemIo* m = (MemIo*)ctx;
    if (off + n > m->d.size()) return false;
    memcpy(dst, m->d.data() + off, n);
    return true;
}
static bool fileRead(void* ctx, uint32_t off, void* dst, uint32_t n) {
    FILE* f = (FILE*)ctx;
    return fseek(f, off, SEEK_SET) == 0 && fread(dst, 1, n, f) == n;
}

static std::vector<int16_t> sine(double hz, double rate, int n, double amp = 20000) {
    std::vector<int16_t> d(n);
    for (int i = 0; i < n; i++) d[i] = (int16_t)lround(amp * sin(2 * M_PI * hz * i / rate));
    return d;
}

static bool convert(const std::vector<uint8_t>& sf, int preset, std::vector<uint8_t>& img, Sf2ConvertStats& st) {
    MemIo m{sf};
    Sf2Io io = { memRead, &m, (uint32_t)sf.size() };
    SfSlotExt x = {};
    strcpy(x.name, "TEST");
    x.id = 0x1234567u + (uint32_t)preset;
    img.assign(SF_SLOT_SIZE, 0xFF);
    uint32_t len = 0;
    bool ok = sf2ConvertPreset(io, (uint16_t)preset, x, img.data(), &len, &st);
    if (!ok) printf("  convert failed: %s\n", st.err);
    if (ok) {   // the server's cache check: this image passes, a changed byte or another id doesn't
        check(sf2ImageValid(img.data(), len, x.id), "image passes the cache check");
        check(!sf2ImageValid(img.data(), len, x.id + 1), "cache check: another preset's id fails");
        img[len - 1] ^= 0x10;
        check(!sf2ImageValid(img.data(), len, x.id), "cache check: a changed data byte fails");
        img[len - 1] ^= 0x10;
    }
    return ok;
}

// ---- synthetic cases ------------------------------------------------------------
static void testPitchAndLoop() {
    printf("test_pitch_and_loop\n");
    SfBuild b;
    // 440 Hz at 44 kHz = exactly 100 samples a period; loop 10 periods
    b.sample(sine(440, 44000, 2000), 44000, 69, 1000, 2000);
    b.sample(sine(440, 44000, 2000), 44000, 69, 1000, 2000, 0);
    b.inst.push_back({{ {{{43, SfBuild::range(0, 127)}, {54, 1}, {53, 0}}} }});
    b.inst.push_back({{ {{{43, SfBuild::range(0, 127)}, {52, (uint16_t)50}, {54, 1}, {53, 1}}} }});   // +50 cents
    b.pre.push_back({"SINE", 0, 0, {{{{41, 0}}}}});
    b.pre.push_back({"SHARP", 1, 0, {{{{41, 1}}}}});
    std::vector<uint8_t> sf = b.build(), img;
    Sf2ConvertStats st;
    check(convert(sf, 0, img, st), "converts");
    std::vector<FmZone> zs;
    const char* why;
    check(slotValid(img.data(), &zs, &why), "the FM-1 takes the slot");
    check(zs.size() == 1 && zs[0].looped == 1 && zs[0].lo == 0 && zs[0].hi == 127, "one looped zone, every key");
    for (int note : {57, 69, 81, 93}) {
        double want = 440.0 * pow(2.0, (note - 69) / 12.0), got = pitchHz(render(img.data(), note, 1.5), 0.3, 1.4);
        printf("  note %d: %.2f Hz (want %.2f, %+.2f cents)\n", note, got, want, cents(got, want));
        check(fabs(cents(got, want)) < 3, "pitch within 3 cents");
    }
    std::vector<float> y = render(img.data(), 69, 2.0);
    float p0 = peakOf(y, 0.2, 0.5), p1 = peakOf(y, 1.5, 1.9);
    printf("  loop level: %.0f then %.0f\n", p0, p1);
    check(p1 > 0.95f * p0 && p1 < 1.05f * p0, "the loop holds its level");
    check(p0 > 25000 && p0 < 31000, "normalised near 30000");
    check(convert(sf, 1, img, st), "converts the tuned one");
    double got = pitchHz(render(img.data(), 69, 1.5), 0.3, 1.4), want = 440.0 * pow(2.0, 50 / 1200.0);
    printf("  fine +50: %.2f Hz (want %.2f)\n", got, want);
    check(fabs(cents(got, want)) < 3, "fine tune carried into the root");
}

static void testLayersAndStereo() {
    printf("test_layers_and_stereo\n");
    SfBuild b;
    int soft = b.sample(sine(440, 44000, 4400), 44000, 69, 1000, 4000);
    int hard = b.sample(sine(880, 44000, 4400), 44000, 69, 1000, 4000);   // a different tone: which one won
    int left = b.sample(sine(660, 44000, 4400), 44000, 69, 1000, 4000, 0, 4, 3);
    int right = b.sample(sine(660, 44000, 4400, 10000), 44000, 69, 1000, 4000, 0, 2, 2);
    b.inst.push_back({{ {{{43, SfBuild::range(0, 127)}, {44, SfBuild::range(0, 63)}, {54, 1}, {53, (uint16_t)soft}}},
                        {{{43, SfBuild::range(0, 127)}, {44, SfBuild::range(64, 127)}, {54, 1}, {53, (uint16_t)hard}}} }});
    b.inst.push_back({{ {{{43, SfBuild::range(0, 127)}, {54, 1}, {53, (uint16_t)right}}},
                        {{{43, SfBuild::range(0, 127)}, {54, 1}, {53, (uint16_t)left}}} }});
    b.pre.push_back({"LAYERS", 0, 0, {{{{41, 0}}}}});
    b.pre.push_back({"STEREO", 1, 0, {{{{41, 1}}}}});
    std::vector<uint8_t> sf = b.build(), img;
    Sf2ConvertStats st;
    check(convert(sf, 0, img, st), "converts the layers");
    double f = pitchHz(render(img.data(), 69, 1.0), 0.2, 0.9);
    printf("  layer kept plays %.1f Hz\n", f);
    check(fabs(f - 880) < 2, "the velocity-100 layer is the one kept");
    check(convert(sf, 1, img, st), "converts the pair");
    std::vector<FmZone> zs;
    const char* why;
    check(slotValid(img.data(), &zs, &why) && zs.size() == 1, "a stereo pair is one zone");
    std::vector<float> y = render(img.data(), 69, 1.0);
    printf("  pair plays %.1f Hz\n", pitchHz(y, 0.2, 0.9));
    check(fabs(pitchHz(y, 0.2, 0.9) - 660) < 2, "the left channel's zone, right mixed in");
}

static void testManyZones() {
    printf("test_many_zones\n");
    SfBuild b;
    SfBuild::In in;
    for (int k = 0; k < 40; k++) {                // 40 two-key zones from key 24, each sampled at its own root
        int root = 24 + 2 * k;                    // (a whole number of periods in each loop: a rate to suit)
        double hz = 440.0 * pow(2.0, (root - 69) / 12.0);
        int P = (int)lround(44100 / hz);
        uint32_t rate = (uint32_t)lround(hz * P);
        int s = b.sample(sine(hz, rate, P * 31), rate, (uint8_t)root, (uint32_t)P * 10, (uint32_t)P * 30);
        in.zones.push_back({{{43, SfBuild::range(root, root + 1)}, {54, 1}, {53, (uint16_t)s}}});
    }
    b.inst.push_back(in);
    b.pre.push_back({"MANY", 0, 0, {{{{41, 0}}}}});
    std::vector<uint8_t> sf = b.build(), img;
    Sf2ConvertStats st;
    check(convert(sf, 0, img, st), "converts");
    std::vector<FmZone> zs;
    const char* why;
    check(slotValid(img.data(), &zs, &why), "valid");
    printf("  %zu zones, %d samples, %u Hz\n", zs.size(), st.samples, st.rateHz);
    check(zs.size() <= 16, "16 zones at most");
    bool covered = true;
    for (int k = 0; k < 128; k++) {
        int n = 0;
        for (auto& z : zs) n += k >= z.lo && k <= z.hi;
        covered &= n == 1;
    }
    check(covered, "every key in exactly one zone");
    double worst = 0;
    for (int note = 30; note <= 100; note += 7) {
        double want = 440.0 * pow(2.0, (note - 69) / 12.0), got = pitchHz(render(img.data(), note, 0.8), 0.2, 0.75);
        if (fabs(cents(got, want)) > worst) worst = fabs(cents(got, want));
    }
    printf("  worst pitch error %.2f cents\n", worst);
    check(worst < 4, "every key at its pitch");
}

static void fitCase(double len, bool wantCut) {
    SfBuild b;
    std::vector<int16_t> d((size_t)(44100 * len));     // a one-shot, decaying
    for (size_t i = 0; i < d.size(); i++)
        d[i] = (int16_t)lround(20000 * exp(-(double)i / (44100.0 * len / 4)) * sin(2 * M_PI * 220 * i / 44100));
    int s = b.sample(d, 44100, 57, 0, 0);
    b.inst.push_back({{ {{{43, SfBuild::range(0, 127)}, {53, (uint16_t)s}}} }});
    b.pre.push_back({"LONG", 0, 0, {{{{41, 0}}}}});
    std::vector<uint8_t> sf = b.build(), img;
    Sf2ConvertStats st;
    check(convert(sf, 0, img, st), "converts");
    std::vector<FmZone> zs;
    const char* why;
    check(slotValid(img.data(), &zs, &why), "valid");
    double secs = zs.empty() ? 0 : zs[0].n / (double)(st.rateHz ? st.rateHz : 1);
    printf("  %.0f s one-shot: %u Hz, %.2f s kept, cut %d, %u bytes\n", len, st.rateHz, secs, st.truncated, st.dataLen);
    check(st.truncated == wantCut, wantCut ? "cut short" : "kept whole");
    if (wantCut) check(st.rateHz <= 12100, "only after the rate is down at the floor");
    else check(fabs(secs - len) < 0.01, "all of it");
    std::vector<float> y = render(img.data(), 57, secs + 0.2);
    double endAt = secs - 0.005;
    float head = peakOf(y, 0.1, 0.2), tail = peakOf(y, endAt, secs);
    printf("  peak %.0f at the start, %.0f in the last 5 ms\n", head, tail);
    check(head > 25000, "normalised");
    check(tail < head * (wantCut ? 0.02f : 0.03f), wantCut ? "faded out at the cut" : "its own decay at the end");
    check(fabs(cents(pitchHz(y, 0.2, 1.0), 220)) < 3, "pitch right after resampling");
}

static void testFitting() {
    printf("test_fitting\n");
    fitCase(8, false);
    fitCase(20, true);
}

// ---- real files -------------------------------------------------------------------
static void writeWav(const char* path, const std::vector<float>& x) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    uint32_t n = (uint32_t)x.size() * 2;
    auto w32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto w16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f); w32(36 + n); fwrite("WAVEfmt ", 1, 8, f); w32(16); w16(1); w16(1);
    w32(44100); w32(88200); w16(2); w16(16); fwrite("data", 1, 4, f); w32(n);
    for (float v : x) { int s = (int)lrintf(v); w16((uint16_t)(int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s)); }
    fclose(f);
}

static void mixNote(std::vector<float>& out, const uint8_t* img, int note, double at, double len, float g) {
    std::vector<float> y = render(img, note, len + 0.4, len);
    size_t o = (size_t)(at * 44100);
    for (size_t i = 0; i < y.size() && o + i < out.size(); i++) {
        float env = i < len * 44100 ? 1.0f : expf(-(float)(i - len * 44100) / 4410.0f);   // a short release
        out[o + i] += g * env * y[i];
    }
}

static void testFile(const char* path, const char* outDir) {
    FILE* f = fopen(path, "rb");
    if (!f) { printf("  (no %s)\n", path); return; }
    fseek(f, 0, SEEK_END);
    Sf2Io io = { fileRead, f, (uint32_t)ftell(f) };
    std::vector<Sf2PresetInfo> ps(4096);
    int total = 0, n = sf2ListPresets(io, ps.data(), (int)ps.size(), &total);
    printf("%s: %d presets\n", path, total);
    check(n == total && n > 0, "lists its presets");
    std::vector<uint8_t> img(SF_SLOT_SIZE);
    int ok = 0, bad = 0, cut = 0;
    double worstMs = 0, sumMs = 0;
    for (int i = 0; i < n; i++) {
        SfSlotExt x = {};
        memcpy(x.name, ps[i].name, strlen(ps[i].name) < 20 ? strlen(ps[i].name) : 20);
        x.id = (uint32_t)i;
        uint32_t len = 0;
        Sf2ConvertStats st;
        auto t0 = std::chrono::steady_clock::now();
        bool good = sf2ConvertPreset(io, ps[i].index, x, img.data(), &len, &st);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        sumMs += ms;
        if (ms > worstMs) worstMs = ms;
        std::vector<FmZone> zs;
        const char* why = "";
        if (good && slotValid(img.data(), &zs, &why)) {
            ok++;
            cut += st.truncated;
            bool shown = n <= 40 || i % (n / 20) == 0;
            if (shown)
                printf("  %3d %3d:%3d %-20s %2d zones %2d samples %5u Hz %5u B%s%s%s\n", i, ps[i].bank, ps[i].program,
                       ps[i].name, st.zones, st.samples, st.rateHz, st.dataLen, st.truncated ? " cut" : "",
                       st.tailsDropped ? " no-tails" : "", st.unlooped ? " unlooped" : "");
            if (outDir && shown) {
                std::vector<float> mix(44100 * 7, 0.0f);
                const int scale[8] = {48, 50, 52, 53, 55, 57, 59, 60};
                for (int k = 0; k < 8; k++) mixNote(mix, img.data(), scale[k] + 12, k * 0.4, 0.35, 0.8f);
                for (int c : {60, 64, 67, 72}) mixNote(mix, img.data(), c, 3.4, 2.4, 0.4f);
                char p[512];
                snprintf(p, sizeof p, "%s/%03d_%s.wav", outDir, i, ps[i].name);
                for (char* q = p + strlen(outDir) + 1; *q; q++) if (*q == ' ' || *q == '/') *q = '_';
                writeWav(p, mix);
            }
        } else {
            bad++;
            printf("  %3d %-20s FAILED: %s %s\n", i, ps[i].name, good ? "invalid slot" : st.err, why);
        }
    }
    printf("  %d converted, %d failed, %d cut short; %.1f ms average, %.1f ms worst (Mac)\n",
           ok, bad, cut, n ? sumMs / n : 0, worstMs);
    check(bad == 0, "every preset converts to a valid slot");
    fclose(f);
}

int main(int argc, char** argv) {
    const char* outDir = nullptr;
    std::vector<const char*> files;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) outDir = argv[++i];
        else files.push_back(argv[i]);
    }
    testPitchAndLoop();
    testLayersAndStereo();
    testManyZones();
    testFitting();
    for (const char* f : files) testFile(f, outDir);
    printf("\n%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
#endif
