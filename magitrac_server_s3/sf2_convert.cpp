// SoundFont 2 → an FM-1 user sample slot.  See sf2_convert.h.
#include "sf2_convert.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef ARDUINO
#include <esp_heap_caps.h>
static void* sfAlloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
#else
static void* sfAlloc(size_t n) { return malloc(n); }
#endif

namespace {

const uint32_t PHDR = 38, BAG = 4, GEN = 4, INST = 22, SHDR = 46;
const uint32_t DATA_MAX   = SF_SLOT_SIZE - SF_SLOT_DATA;   // 81408 bytes of ADPCM
const float    RATE_TOP   = 32000.0f;
const float    RATE_MID   = 16000.0f;    // release tails go before the rate drops below this
const float    RATE_FLOOR = 12000.0f;
const float    PEAK       = 30000.0f;    // as the FM-1's own sample tools (sampleio.py to_int16)
const uint32_t LOOP_CAP   = 192 * 1024;  // longest loop kept (source samples; it sits whole in memory)
const int      MAX_ZONES  = 256;
const int      VEL        = 100;         // the velocity layer kept
const int      TAB_RES    = 64;          // kernel table points per source sample

// Generators (SF2 2.04 §8.1.2)
enum {
    G_START = 0, G_END = 1, G_LSTART = 2, G_LEND = 3, G_STARTC = 4, G_ENDC = 12, G_INST = 41,
    G_KEYS = 43, G_VELS = 44, G_LSTARTC = 45, G_ATTEN = 48, G_LENDC = 50, G_COARSE = 51,
    G_FINE = 52, G_SAMPLE = 53, G_MODES = 54, G_SCALE = 56, G_ROOT = 58, G_N = 61
};

struct Chunk { uint32_t off, size; };
struct Map { Chunk smpl, phdr, pbag, pgen, inst, ibag, igen, shdr; };

uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t u32(const uint8_t* p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

bool rd(const Sf2Io& io, uint32_t off, void* d, uint32_t n) {
    if (!n) return true;
    if (off > io.size || n > io.size - off) return false;
    return io.read(io.ctx, off, d, n);
}

bool mapFile(const Sf2Io& io, Map* m) {
    memset(m, 0, sizeof *m);
    uint8_t h[12];
    if (io.size < 12 || !rd(io, 0, h, 12) || memcmp(h, "RIFF", 4) || memcmp(h + 8, "sfbk", 4)) return false;
    uint32_t end = u32(h + 4);
    end = end > io.size - 8 ? io.size : end + 8;
    for (uint32_t off = 12; off + 8 <= end;) {
        uint8_t c[12];
        if (!rd(io, off, c, 8)) return false;
        uint32_t sz = u32(c + 4);
        if (sz > end - off - 8) sz = end - off - 8;
        if (!memcmp(c, "LIST", 4) && sz >= 4 && rd(io, off + 8, c + 8, 4)) {
            uint32_t lend = off + 8 + sz;
            for (uint32_t o = off + 12; o + 8 <= lend;) {
                uint8_t s[8];
                if (!rd(io, o, s, 8)) return false;
                uint32_t ssz = u32(s + 4);
                if (ssz > lend - o - 8) ssz = lend - o - 8;
                Chunk ch = { o + 8, ssz };
                if (!memcmp(c + 8, "sdta", 4)) {
                    if (!memcmp(s, "smpl", 4)) m->smpl = ch;
                } else if (!memcmp(c + 8, "pdta", 4)) {
                    if      (!memcmp(s, "phdr", 4)) m->phdr = ch;
                    else if (!memcmp(s, "pbag", 4)) m->pbag = ch;
                    else if (!memcmp(s, "pgen", 4)) m->pgen = ch;
                    else if (!memcmp(s, "inst", 4)) m->inst = ch;
                    else if (!memcmp(s, "ibag", 4)) m->ibag = ch;
                    else if (!memcmp(s, "igen", 4)) m->igen = ch;
                    else if (!memcmp(s, "shdr", 4)) m->shdr = ch;
                }
                o += 8 + ssz + (ssz & 1);
            }
        }
        off += 8 + sz + (sz & 1);
    }
    return m->phdr.size >= 2 * PHDR && m->pbag.size >= 2 * BAG && m->inst.size >= 2 * INST &&
           m->ibag.size >= 2 * BAG && m->shdr.size >= 2 * SHDR && m->smpl.size >= 2;
}

void cleanName(char* out, const uint8_t* in, int n) {
    int k = 0;
    for (int i = 0; i < n && in[i]; i++) out[k++] = (in[i] >= 32 && in[i] < 127) ? (char)in[i] : '?';
    while (k && out[k - 1] == ' ') k--;
    if (!k) out[k++] = '?';
    out[k] = 0;
}

struct Gens { int16_t v[G_N]; uint64_t set; };

void gensPreset(Gens& g) {                    // preset generators add to the instrument's: 0 by default
    memset(&g, 0, sizeof g);
    g.v[G_KEYS] = g.v[G_VELS] = 0x7F00;       // 0..127
}
void gensInst(Gens& g) {
    gensPreset(g);
    g.v[G_SCALE] = 100;
    g.v[G_ROOT]  = -1;
}
void overlay(Gens& d, const Gens& s) {
    for (int i = 0; i < G_N; i++)
        if (s.set >> i & 1) { d.v[i] = s.v[i]; d.set |= 1ull << i; }
}
bool readGens(const Sf2Io& io, const Chunk& c, uint32_t g0, uint32_t g1, Gens& g) {
    if (g0 > g1 || g1 > c.size / GEN) return false;
    uint8_t b[64 * GEN];
    while (g0 < g1) {
        uint32_t k = g1 - g0 > 64 ? 64 : g1 - g0;
        if (!rd(io, c.off + g0 * GEN, b, k * GEN)) return false;
        for (uint32_t i = 0; i < k; i++) {
            uint16_t op = u16(b + i * GEN);
            if (op < G_N) { g.v[op] = (int16_t)u16(b + i * GEN + 2); g.set |= 1ull << op; }
        }
        g0 += k;
    }
    return true;
}
int rlo(int16_t v) { return (uint16_t)v & 0xFF; }
int rhi(int16_t v) { return (uint16_t)v >> 8; }

struct Zone {
    uint32_t start, end, ls, le, rate;        // sample points in smpl; rate in Hz
    uint32_t shStart;                         // the sample's own start (the partner lines up from it)
    uint16_t type, link;
    uint8_t  klo, khi, vlo, vhi, mode, root;
    int16_t  atten, scale;
    float    tune;                            // semitones added to every key (coarse, fine, correction)
};

int64_t clampPos(int64_t v, int64_t n) { return v < 0 ? 0 : v > n ? n : v; }

// Every instrument zone the preset plays, with the preset's own generators applied.
int collectZones(const Sf2Io& io, const Map& m, uint32_t p, Zone* zs, int max) {
    uint32_t nPh = m.phdr.size / PHDR, nPb = m.pbag.size / BAG, nIn = m.inst.size / INST,
             nIb = m.ibag.size / BAG, nSh = m.shdr.size / SHDR, smplN = m.smpl.size / 2;
    if (p + 1 >= nPh) return -1;
    uint8_t r[2 * PHDR];
    if (!rd(io, m.phdr.off + p * PHDR, r, sizeof r)) return -1;
    uint32_t b0 = u16(r + 24), b1 = u16(r + PHDR + 24);
    if (b0 > b1 || b1 >= nPb) return -1;
    int nz = 0;
    Gens pg; gensPreset(pg);
    for (uint32_t b = b0; b < b1; b++) {
        uint8_t bb[2 * BAG];
        if (!rd(io, m.pbag.off + b * BAG, bb, sizeof bb)) return -1;
        Gens loc; gensPreset(loc); loc.set = 0;
        if (!readGens(io, m.pgen, u16(bb), u16(bb + BAG), loc)) return -1;
        if (!(loc.set >> G_INST & 1)) {
            if (b == b0) overlay(pg, loc);    // the preset's global zone
            continue;
        }
        Gens pz = pg; overlay(pz, loc);
        uint32_t ii = (uint16_t)pz.v[G_INST];
        if (ii + 1 >= nIn) continue;
        uint8_t ir[2 * INST];
        if (!rd(io, m.inst.off + ii * INST, ir, sizeof ir)) return -1;
        uint32_t i0 = u16(ir + 20), i1 = u16(ir + INST + 20);
        if (i0 > i1 || i1 >= nIb) continue;
        Gens ig; gensInst(ig);
        for (uint32_t ib = i0; ib < i1; ib++) {
            uint8_t ibb[2 * BAG];
            if (!rd(io, m.ibag.off + ib * BAG, ibb, sizeof ibb)) return -1;
            Gens il; gensPreset(il); il.set = 0;
            if (!readGens(io, m.igen, u16(ibb), u16(ibb + BAG), il)) return -1;
            if (!(il.set >> G_SAMPLE & 1)) {
                if (ib == i0) overlay(ig, il);   // the instrument's global zone
                continue;
            }
            Gens iz = ig; overlay(iz, il);
            uint32_t s = (uint16_t)iz.v[G_SAMPLE];
            if (s + 1 >= nSh) continue;
            uint8_t sh[SHDR];
            if (!rd(io, m.shdr.off + s * SHDR, sh, SHDR)) return -1;
            Zone z;
            z.type = u16(sh + 44);
            z.link = u16(sh + 42);
            z.rate = u32(sh + 36);
            if (z.rate < 4000 || z.rate > 192000) continue;                        // junk
            if ((z.type & 0x8000) && u32(sh + 24) > smplN) continue;   // a ROM sample: not in the file (rips
                                                                       // flag ones that are: those play)
            int klo = rlo(pz.v[G_KEYS]) > rlo(iz.v[G_KEYS]) ? rlo(pz.v[G_KEYS]) : rlo(iz.v[G_KEYS]);
            int khi = rhi(pz.v[G_KEYS]) < rhi(iz.v[G_KEYS]) ? rhi(pz.v[G_KEYS]) : rhi(iz.v[G_KEYS]);
            int vlo = rlo(pz.v[G_VELS]) > rlo(iz.v[G_VELS]) ? rlo(pz.v[G_VELS]) : rlo(iz.v[G_VELS]);
            int vhi = rhi(pz.v[G_VELS]) < rhi(iz.v[G_VELS]) ? rhi(pz.v[G_VELS]) : rhi(iz.v[G_VELS]);
            if (khi > 127) khi = 127;
            if (vhi > 127) vhi = 127;
            if (klo > khi || vlo > vhi) continue;
            const int16_t* v = iz.v;
            int64_t st = clampPos((int64_t)u32(sh + 20) + v[G_START] + 32768LL * v[G_STARTC], smplN);
            int64_t en = clampPos((int64_t)u32(sh + 24) + v[G_END] + 32768LL * v[G_ENDC], smplN);
            int64_t ls = clampPos((int64_t)u32(sh + 28) + v[G_LSTART] + 32768LL * v[G_LSTARTC], smplN);
            int64_t le = clampPos((int64_t)u32(sh + 32) + v[G_LEND] + 32768LL * v[G_LENDC], smplN);
            if (en < st + 8) continue;
            z.start = (uint32_t)st; z.end = (uint32_t)en; z.ls = (uint32_t)ls; z.le = (uint32_t)le;
            z.shStart = u32(sh + 20);
            z.mode = (uint8_t)(v[G_MODES] & 3);
            if (z.mode == 2) z.mode = 0;
            if (z.mode && !(ls >= st && ls + 4 <= le && le <= en)) z.mode = 0;
            z.klo = (uint8_t)klo; z.khi = (uint8_t)khi; z.vlo = (uint8_t)vlo; z.vhi = (uint8_t)vhi;
            z.root = v[G_ROOT] >= 0 && v[G_ROOT] <= 127 ? (uint8_t)v[G_ROOT] : sh[40] <= 127 ? sh[40] : 60;
            z.tune = (float)(v[G_COARSE] + pz.v[G_COARSE]) +
                     (float)(v[G_FINE] + pz.v[G_FINE] + (int8_t)sh[41]) / 100.0f;
            z.scale = (int16_t)(v[G_SCALE] + pz.v[G_SCALE]);
            int a = v[G_ATTEN] + pz.v[G_ATTEN];
            z.atten = (int16_t)(a < 0 ? 0 : a > 1440 ? 1440 : a);
            if (nz < max) zs[nz++] = z;
        }
    }
    return nz;
}

// The pitch the FM-1 must treat as the zone's root for keys around `centre`
// (exact for every key when the zone tracks the keyboard normally).
float rootFor(const Zone& z, float centre) {
    if (z.scale == 100) return (float)z.root - z.tune;
    float shift = (centre - (float)z.root) * (float)z.scale / 100.0f + z.tune;
    return centre - shift;
}

struct Run { uint8_t lo, hi; int16_t zone; };

int buildRuns(const Zone* zs, int nz, Run* runs) {
    int nr = 0;
    for (int k = 0; k < 128; k++) {
        int best = -1;
        long bestS = 0;
        for (int i = 0; i < nz; i++) {
            const Zone& z = zs[i];
            if (k < z.klo || k > z.khi) continue;
            int vm = (VEL >= z.vlo && VEL <= z.vhi) ? 0 : abs(z.vlo - VEL) < abs(z.vhi - VEL) ? abs(z.vlo - VEL) : abs(z.vhi - VEL);
            long s = vm * 100000L + ((z.type & 2) ? 50000L : 0) + z.atten;   // the loudest layer, left before right
            if (best < 0 || s < bestS) { best = i; bestS = s; }
        }
        if (best < 0) continue;
        if (nr && runs[nr - 1].zone == best && runs[nr - 1].hi == k - 1) runs[nr - 1].hi = (uint8_t)k;
        else runs[nr++] = { (uint8_t)k, (uint8_t)k, (int16_t)best };
    }
    return nr;
}

float spanCost(const Zone& z, int lo, int hi) {
    float r = rootFor(z, (lo + hi) * 0.5f), a = fabsf(lo - r), b = fabsf(hi - r);
    return a > b ? a : b;
}

int mergeRuns(const Zone* zs, Run* runs, int nr, int max) {
    while (nr > max) {
        int bi = 0, bz = runs[0].zone;
        float bc = 1e9f;
        for (int i = 0; i + 1 < nr; i++) {
            for (int s = 0; s < 2; s++) {
                int z = runs[i + s].zone;
                float c = spanCost(zs[z], runs[i].lo, runs[i + 1].hi);
                if (c < bc) { bc = c; bi = i; bz = z; }
            }
        }
        runs[bi].hi = runs[bi + 1].hi;
        runs[bi].zone = (int16_t)bz;
        memmove(&runs[bi + 1], &runs[bi + 2], (nr - bi - 2) * sizeof(Run));
        nr--;
        if (bi + 1 < nr && runs[bi + 1].zone == runs[bi].zone) {   // a neighbour now the same sample
            runs[bi].hi = runs[bi + 1].hi;
            memmove(&runs[bi + 1], &runs[bi + 2], (nr - bi - 2) * sizeof(Run));
            nr--;
        }
        if (bi > 0 && runs[bi - 1].zone == runs[bi].zone) {
            runs[bi - 1].hi = runs[bi].hi;
            memmove(&runs[bi], &runs[bi + 1], (nr - bi - 1) * sizeof(Run));
            nr--;
        }
    }
    return nr;
}

// One distinct sample to resample and encode.
struct Job {
    int      zone;
    int64_t  partner;       // the linked channel's offset from ours, or INT64_MIN: none (mono)
    bool     looped, tail;  // tail: the part after the loop plays on release (SF2 mode 3)
    // fitted:
    double   r;             // output / source rate
    uint32_t n, pre, len2;  // output samples; the loop's start and length in them
    bool     cut;           // a one-shot cut short (faded out)
    uint32_t off;           // byte offset in the data
    int16_t  pred;          // ADPCM state at the loop start
    uint8_t  idx;
    float    gain;
};

// Output samples of a job at rate scale q (out rate = min(src, RATE_TOP * q)),
// one-shots no longer than `cap`, release tails only when `tails`.
uint32_t fitJob(const Zone& z, Job& j, float q, bool tails, uint32_t cap) {
    float out = RATE_TOP * q;
    double r = out >= (float)z.rate ? 1.0 : (double)out / z.rate;
    j.cut = false;
    if (j.looped) {
        uint32_t L = z.le - z.ls;
        uint32_t L2 = (uint32_t)lround(L * r);
        if (L2 < 2) L2 = 2;
        r = (double)L2 / L;
        j.r = r;
        j.len2 = L2;
        j.pre = (uint32_t)lround((z.ls - z.start) * r);
        j.n = j.pre + L2;
        if (tails && j.tail) j.n += (uint32_t)lround((z.end - z.le) * r);
    } else {
        j.r = r;
        j.pre = j.len2 = 0;
        j.n = (uint32_t)lround((z.end - z.start) * r);
        if (j.n > cap) { j.n = cap; j.cut = true; }
        if (j.n < 2) j.n = 2;
    }
    return j.n + (j.n & 1);
}

uint32_t fitAll(const Zone* zs, Job* js, int nj, float q, bool tails, uint32_t cap) {
    uint32_t t = 0;
    for (int i = 0; i < nj; i++) t += fitJob(zs[js[i].zone], js[i], q, tails, cap);
    return t;
}

// Largest q in [lo, 1] that fits, or -1.
float searchQ(const Zone* zs, Job* js, int nj, float lo, bool tails, uint32_t budget) {
    if (fitAll(zs, js, nj, 1.0f, tails, UINT32_MAX) <= budget) return 1.0f;
    if (fitAll(zs, js, nj, lo, tails, UINT32_MAX) > budget) return -1.0f;
    float a = lo, b = 1.0f;
    for (int it = 0; it < 20; it++) {
        float m = (a + b) * 0.5f;
        if (fitAll(zs, js, nj, m, tails, UINT32_MAX) <= budget) a = m; else b = m;
    }
    return a;
}

const int16_t IMA_STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
    4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767};
const int8_t IMA_IDX[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

struct Adpcm {
    int pred = 0, idx = 0;
    uint8_t code(int x) {                     // as tools/sampleio.py ima_encode, the FM-1's decoder's inverse
        int step = IMA_STEP[idx], diff = x - pred, c = 0;
        if (diff < 0) { c = 8; diff = -diff; }
        int vd = step >> 3;
        if (diff >= step) { c |= 4; diff -= step; vd += step; }
        if (diff >= step >> 1) { c |= 2; diff -= step >> 1; vd += step >> 1; }
        if (diff >= step >> 2) { c |= 1; vd += step >> 2; }
        pred += (c & 8) ? -vd : vd;
        if (pred > 32767) pred = 32767; else if (pred < -32768) pred = -32768;
        idx += IMA_IDX[c & 7];
        if (idx < 0) idx = 0; else if (idx > 88) idx = 88;
        return (uint8_t)c;
    }
};

// A window onto the source (both channels mixed), moving forward only: a
// one-shot streams through it; a loop's whole span sits in it while the loop
// is worked out.
struct SrcWin {
    int16_t* buf = nullptr;
    uint32_t cap = 0;
    int64_t  start = 0, lo = 0, hi = 0;       // [lo, hi): what the sample may read
    uint32_t len = 0;
    int64_t  partner = INT64_MIN;
    ~SrcWin() { free(buf); }

    bool reserve(uint32_t n) {
        if (n <= cap) return true;
        free(buf);
        buf = (int16_t*)sfAlloc(n * sizeof(int16_t));
        cap = buf ? n : 0;
        return buf != nullptr;
    }
    // [a, b) in the window (clamped to [lo, hi)); 0 done, 2 the read failed
    int ensure(const Sf2Io& io, const Map& m, int64_t a, int64_t b) {
        if (a < lo) a = lo;
        if (b > hi) b = hi;
        if (a >= start && b <= start + (int64_t)len) return 0;
        if (a >= start && a < start + (int64_t)len) {
            uint32_t keep = (uint32_t)(start + len - a);
            memmove(buf, buf + (a - start), keep * sizeof(int16_t));
            len = keep;
        } else {
            len = 0;
        }
        start = a;
        int64_t to = start + cap < hi ? start + cap : hi;
        if (to > start + (int64_t)len) {
            uint32_t n = (uint32_t)(to - start - len);
            if (!readMono(io, m, (uint32_t)(start + len), n, buf + len)) return 2;
            len += n;
        }
        return 0;
    }
    bool readMono(const Sf2Io& io, const Map& m, uint32_t from, uint32_t n, int16_t* dst) {
        uint32_t smplN = m.smpl.size / 2;
        int16_t tmp[512];
        if (!rd(io, m.smpl.off + from * 2, dst, n * 2)) return false;
        if (partner == INT64_MIN) return true;
        for (uint32_t k = 0; k < n;) {
            uint32_t c = n - k > 512 ? 512 : n - k;
            int64_t p = (int64_t)from + k + partner;
            if (p >= 0 && p + c <= smplN) {
                if (!rd(io, m.smpl.off + (uint32_t)p * 2, tmp, c * 2)) return false;
                for (uint32_t i = 0; i < c; i++) dst[k + i] = (int16_t)(((int)dst[k + i] + tmp[i]) >> 1);
            }
            k += c;
        }
        return true;
    }
};

const uint32_t WIN = 64 * 1024;               // a one-shot's window (128 KB)

struct Work {
    SrcWin src;
    float*   tab = nullptr;   // the kernel, one side, TAB_RES points a source sample
    uint32_t tabCap = 0;
    ~Work() { free(tab); }
};

// Resample one job into the slot's data (ADPCM at `out`), gain applied.  *peak
// = the largest output before clipping.  0 done, 1 no memory, 2 the read failed.
int encodeJob(const Sf2Io& io, const Map& m, const Zone& z, Job& j, Work& w, uint8_t* out, float* peak) {
    double fc = 0.5 * (j.r < 1.0 ? j.r : 1.0) * 0.9;
    int W = (int)ceil(4.0 / fc);
    uint32_t tabN = (uint32_t)W * TAB_RES + 2;
    if (tabN > w.tabCap) {
        free(w.tab);
        w.tab = (float*)sfAlloc(tabN * sizeof(float));
        w.tabCap = w.tab ? tabN : 0;
        if (!w.tab) return 1;
    }
    for (uint32_t i = 0; i < tabN; i++) {
        double t = (double)i / TAB_RES, u = t / W;
        double sinc = t < 1e-9 ? 1.0 : sin(M_PI * 2 * fc * t) / (M_PI * 2 * fc * t);
        double win = u >= 1.0 ? 0.0 : 0.42 + 0.5 * cos(M_PI * u) + 0.08 * cos(2 * M_PI * u);
        w.tab[i] = (float)(2 * fc * sinc * win);
    }
    SrcWin& s = w.src;
    const uint32_t L = z.le - z.ls;
    uint32_t need = WIN > (uint32_t)(4 * W + 64) ? WIN : (uint32_t)(4 * W + 64);
    if (j.looped && L + 2 * W + 8 > need) need = L + 2 * W + 8;
    if (!s.reserve(need)) return 1;
    s.start = 0; s.len = 0;
    s.lo = 0;
    s.hi = m.smpl.size / 2;
    s.partner = j.partner;

    const uint64_t step = (uint64_t)llround(4294967296.0 / j.r);   // one-shots: 32.32 source steps
    const uint32_t fade = j.cut ? (j.n / 8 > 64 ? j.n / 8 : 64) : 0;
    Adpcm a;
    float pk = 0;
    for (uint32_t i = 0; i < j.n; i++) {
        int64_t ip;
        float fr;
        bool inLoop = false;
        if (j.looped) {                       // x = ls + (i - pre) * L / len2, exactly
            int64_t num = ((int64_t)i - j.pre) * L;
            int64_t q = num >= 0 ? num / j.len2 : -((-num + j.len2 - 1) / j.len2);
            ip = (int64_t)z.ls + q;
            fr = (float)(num - q * (int64_t)j.len2) / (float)j.len2;
            inLoop = i >= j.pre && i < j.pre + j.len2;
        } else {
            uint64_t pos = (uint64_t)i * step;
            ip = (int64_t)z.start + (int64_t)(pos >> 32);
            fr = (float)(uint32_t)pos * (1.0f / 4294967296.0f);
        }
        int64_t t0 = ip - W + 1, t1 = ip + W;
        int rc = inLoop ? s.ensure(io, m, (int64_t)z.ls - W - 2, (int64_t)z.le + W + 2)
                        : s.ensure(io, m, t0 - 2, t1 + 2 + (int64_t)need / 2);
        if (rc) return rc;
        bool flat = t0 >= s.start && t1 < s.start + (int64_t)s.len && (!inLoop || (t0 >= z.ls && t1 < z.le));
        float acc = 0;
        if (flat) {
            const int16_t* p = s.buf + (t0 - s.start);
            for (int k = -W + 1; k <= W; k++) {
                float d = fabsf((float)k - fr) * TAB_RES;
                int di = (int)d;
                acc += (w.tab[di] + (d - di) * (w.tab[di + 1] - w.tab[di])) * *p++;
            }
        } else {
            for (int k = -W + 1; k <= W; k++) {
                int64_t t = ip + k;
                if (inLoop) {
                    int64_t o = (t - (int64_t)z.ls) % (int64_t)L;
                    if (o < 0) o += L;
                    t = z.ls + o;
                }
                if (t < s.start || t >= s.start + (int64_t)s.len) continue;
                float d = fabsf((float)k - fr) * TAB_RES;
                int di = (int)d;
                acc += (w.tab[di] + (d - di) * (w.tab[di + 1] - w.tab[di])) * s.buf[t - s.start];
            }
        }
        acc *= j.gain;
        if (fade && i + fade >= j.n) acc *= (float)(j.n - i) / fade;
        float aa = fabsf(acc);
        if (aa > pk) pk = aa;
        int x = (int)lrintf(acc);
        if (x > 32767) x = 32767; else if (x < -32768) x = -32768;
        if (i == j.pre) { j.pred = (int16_t)a.pred; j.idx = (uint8_t)a.idx; }
        uint8_t c = a.code(x);
        if (i & 1) out[i >> 1] |= (uint8_t)(c << 4); else out[i >> 1] = c;
    }
    if (!j.looped) { j.pred = 0; j.idx = 0; }
    *peak = pk;
    return 0;
}

uint32_t crc32(const uint8_t* p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

void fail(Sf2ConvertStats* st, const char* why) { strncpy(st->err, why, sizeof st->err - 1); }

}  // namespace

bool sf2ImageValid(const uint8_t* image, uint32_t len, uint32_t id) {
    if (len <= SF_SLOT_DATA || len > SF_SLOT_SIZE) return false;
    if (u32(image) != SF_SLOT_MAGIC || (image[4] | image[5] << 8) != 1) return false;
    if (!image[6] || image[6] > SF_SLOT_ZONES) return false;
    uint32_t dl = u32(image + 16);
    if (dl != len - SF_SLOT_DATA || crc32(image + SF_SLOT_DATA, dl) != u32(image + 20)) return false;
    return u32(image + SF_EXT_OFF) == SF_EXT_MAGIC && u32(image + SF_EXT_OFF + 4) == id;
}

void sf2DecodePreset(const uint8_t* p, uint16_t index, Sf2PresetInfo* o) {
    cleanName(o->name, p, 20);
    o->program = u16(p + 20);
    o->bank    = u16(p + 22);
    o->index   = index;
}

int sf2ListPresets(const Sf2Io& io, Sf2PresetInfo* out, int max, int* total, uint32_t* phdrOff) {
    Map m;
    if (!mapFile(io, &m)) return -1;
    int n = (int)(m.phdr.size / PHDR) - 1;
    if (n < 0) n = 0;
    if (total) *total = n;
    if (phdrOff) *phdrOff = m.phdr.off;
    uint8_t r[17 * PHDR];
    int k = 0;
    for (int i = 0; i < n && k < max; i += 16) {
        int c = n - i < 16 ? n - i : 16;
        if (!rd(io, m.phdr.off + i * PHDR, r, (c + 1) * PHDR)) return -1;   // (+ the next: the terminal record last)
        for (int e = 0; e < c && k < max; e++) {
            const uint8_t* p = r + e * PHDR;
            if (u16(p + PHDR + 24) <= u16(p + 24)) continue;   // no zones: a heading ("--Percussion Sets--")
            sf2DecodePreset(p, (uint16_t)(i + e), &out[k++]);
        }
    }
    return k;
}

bool sf2ConvertPreset(const Sf2Io& io, uint16_t index, const SfSlotExt& ext,
                      uint8_t* image, uint32_t* len, Sf2ConvertStats* st) {
    Sf2ConvertStats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    Map m;
    if (!mapFile(io, &m)) { fail(st, "not a SoundFont"); return false; }
    Zone* zs = (Zone*)sfAlloc(MAX_ZONES * sizeof(Zone));
    if (!zs) { fail(st, "no memory"); return false; }
    struct Free { void* p; ~Free() { free(p); } } freeZs{zs};
    int nz = collectZones(io, m, index, zs, MAX_ZONES);
    if (nz < 0) { fail(st, "bad preset"); return false; }
    if (nz == 0) { fail(st, "no samples"); return false; }

    Run runs[128];
    int nr = buildRuns(zs, nz, runs);
    if (!nr) { fail(st, "no keys"); return false; }
    int maxRuns = SF_SLOT_ZONES;
    bool unlooped = false;      // loops too long to keep even in 4 zones: one-shots instead, cut to fit
    const uint32_t budget = DATA_MAX * 2 - 64;    // nibbles, a little kept back
    Job js[SF_SLOT_ZONES];
    int nj = 0;
    for (;;) {
        nr = mergeRuns(zs, runs, nr, maxRuns);
        nj = 0;
        for (int i = 0; i < nr; i++) {
            int z = runs[i].zone, k = 0;
            while (k < nj && js[k].zone != z) k++;
            if (k < nj) continue;
            Job& j = js[nj++];
            memset(&j, 0, sizeof j);
            j.zone = z;
            j.looped = !unlooped && zs[z].mode != 0;
            j.tail = j.looped && zs[z].mode == 3 && zs[z].end > zs[z].le;
            j.partner = INT64_MIN;
            if ((zs[z].type & 6) && zs[z].link && zs[z].start >= zs[z].shStart) {   // a stereo pair: mix in
                uint8_t sh[SHDR];                                                     // the other channel
                uint32_t nSh = m.shdr.size / SHDR;
                if (zs[z].link + 1u < nSh && rd(io, m.shdr.off + zs[z].link * SHDR, sh, SHDR)) {
                    uint32_t ps = u32(sh + 20), pe = u32(sh + 24);
                    if (pe > ps && pe - ps >= zs[z].end - zs[z].shStart && pe <= m.smpl.size / 2)
                        j.partner = (int64_t)ps - zs[z].shStart;
                }
            }
            if (j.looped && zs[z].le - zs[z].ls > LOOP_CAP) { j.looped = false; j.tail = false; }
        }
        bool tails = true;
        float q = searchQ(zs, js, nj, RATE_MID / RATE_TOP, true, budget);
        if (q < 0) {
            tails = false;
            q = searchQ(zs, js, nj, RATE_FLOOR / RATE_TOP, false, budget);
        }
        if (q >= 0) {
            fitAll(zs, js, nj, q, tails, UINT32_MAX);
            for (int i = 0; i < nj && !tails; i++) if (js[i].tail) st->tailsDropped = true;
            break;
        }
        q = RATE_FLOOR / RATE_TOP;
        uint32_t lo = 64, hi = 1u << 20;
        if (fitAll(zs, js, nj, q, false, lo) <= budget) {  // cut the one-shots
            while (hi - lo > 1) {
                uint32_t c = (lo + hi) / 2;
                if (fitAll(zs, js, nj, q, false, c) <= budget) lo = c; else hi = c;
            }
            fitAll(zs, js, nj, q, false, lo);
            st->truncated = true;
            st->tailsDropped = true;
            break;
        }
        if (maxRuns > 4) { maxRuns--; continue; }         // fewer samples, then
        if (unlooped) { fail(st, "does not fit"); return false; }
        unlooped = true;                                   // (a piano: 30 s notes, looped at the end) its notes
        maxRuns  = 8;                                      // cut short, in 8 zones: longer notes than 16 would get
        nr = buildRuns(zs, nz, runs);                      // (merged down to 4 by now: from the start)
        st->unlooped = true;
    }
    for (int i = 1; i < nj; i++)                           // the data in file order: the card is read forward
        for (int k = i; k > 0 && zs[js[k].zone].start < zs[js[k - 1].zone].start; k--) {
            Job t = js[k]; js[k] = js[k - 1]; js[k - 1] = t;
        }
    for (int i = 0; i < nj; i++) if (js[i].cut) st->truncated = true;

    // byte offsets, then encode (a second pass when the first came out quiet)
    uint8_t* data = image + SF_SLOT_DATA;
    uint32_t off = 0;
    float maxAtt = 0;
    for (int i = 0; i < nj; i++) {
        js[i].off = off;
        off += (js[i].n + 1) / 2;
        float g = powf(10.0f, -zs[js[i].zone].atten / 200.0f);
        if (g > maxAtt) maxAtt = g;
    }
    if (off > DATA_MAX) { fail(st, "does not fit"); return false; }
    Work w;
    float gain = PEAK / (32767.0f * maxAtt);
    for (int pass = 0; pass < 2; pass++) {
        float peak = 0;
        for (int i = 0; i < nj; i++) {
            js[i].gain = gain * powf(10.0f, -zs[js[i].zone].atten / 200.0f);
            float pk = 0;
            int rc = encodeJob(io, m, zs[js[i].zone], js[i], w, data + js[i].off, &pk);
            if (rc) { fail(st, rc == 1 ? "no memory" : "read failed"); return false; }
            if (pk > peak) peak = pk;
        }
        if (peak <= 0 || peak > PEAK * 0.7f) break;
        gain *= PEAK / peak;                               // most of it unused headroom: once more, louder
    }

    // the header
    memset(image, 0, SF_SLOT_DATA);
    put32(image, SF_SLOT_MAGIC);
    put16(image + 4, 1);
    image[6] = (uint8_t)nr;
    for (int i = 0, k = 0; k < 20 && i < 8 && ext.name[k]; k++) {
        char c = ext.name[k];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c < 32 || c > 126) continue;
        image[8 + i++] = (uint8_t)c;
    }
    put32(image + 16, off);
    put32(image + 20, crc32(data, off));
    uint32_t topRate = 0;
    for (int i = 0; i < nr; i++) {
        int lo = runs[i].lo, hi = runs[i].hi;
        float centre = (lo + hi) * 0.5f;
        if (i == 0) lo = 0;
        else lo = (runs[i - 1].hi + runs[i].lo) / 2 + 1;   // gaps split between neighbours
        if (i == nr - 1) hi = 127;
        else hi = (runs[i].hi + runs[i + 1].lo) / 2;
        if (hi < lo) hi = lo;
        int k = 0;
        while (js[k].zone != runs[i].zone) k++;
        const Job& j = js[k];
        const Zone& z = zs[j.zone];
        uint8_t* e = image + 32 + i * 28;
        put32(e, j.off);
        put32(e + 4, j.n);
        put32(e + 8, j.looped ? j.pre : 0);
        put32(e + 12, j.looped ? j.pre + j.len2 - 1 : j.n - 1);
        // the root goes in 1/16 semitones; what that rounds off goes into the rate
        // (the FM-1 multiplies them at full precision since FM-1_1013)
        double outHz = z.rate * j.r;
        if (outHz > topRate) topRate = (uint32_t)lround(outHz);
        float rootF = rootFor(z, centre);
        long r16 = lroundf(rootF * 16.0f);
        if (r16 < -32768) r16 = -32768; else if (r16 > 32767) r16 = 32767;
        double rate16 = outHz / 44100.0 * 65536.0 * pow(2.0, (r16 / 16.0 - rootF) / 12.0);
        if (rate16 > 4 * 65536.0) rate16 = 4 * 65536.0;
        put32(e + 16, rate16 >= 1 ? (uint32_t)lround(rate16) : 1);
        put16(e + 20, (uint16_t)(int16_t)r16);
        put16(e + 22, (uint16_t)j.pred);
        e[24] = j.idx;
        e[25] = (uint8_t)lo;
        e[26] = (uint8_t)hi;
        e[27] = !j.looped ? 0 : (j.tail && j.n > j.pre + j.len2) ? 2 : 1;
    }
    SfSlotExt x = ext;
    x.magic = SF_EXT_MAGIC;
    memcpy(image + SF_EXT_OFF, &x, sizeof x);
    *len = SF_SLOT_DATA + off;
    st->zones = nr;
    st->samples = nj;
    st->dataLen = off;
    st->rateHz = topRate;
    return true;
}
