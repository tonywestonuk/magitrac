// The SQ-80 engine's data on the card, for the FM-1 (see sq80_serve.h).
//
// At boot the three files go into PSRAM (~350 KB), so the link answers from memory: the MIDI task never waits on
// the card, and a sound's waves reach the FM-1 at the link's pace.  Frames (fm1_link.cpp):
//   12 SQREQ from the FM-1: an op, then 1 INFO / 2 GET file (0 waverom.bin, 1 banks.bin, 2 names.txt),
//      offset (3 groups), length (2 groups).
//   13 SQINFO from us: status (0 ready, 2 no SQ-80 files on the card), the programs (2 groups), the ROM's
//      length (3 groups), names.txt's length (2 groups).
//   14 SQDATA from us: file, offset (3 groups), then the bytes from there, packed 7 to 8 as SFDATA (a byte of
//      top bits, then the 7 bytes' low 7 bits), up to 96 a frame.
// Groups are 7-bit, low first.
#ifdef ARDUINO
#include <Arduino.h>
#include <SD.h>
#include "sq80_serve.h"
#include "sd_mutex.h"
#include "debug_log.h"

namespace {
const uint32_t SQ_ROM_LEN   = 0x40000;
const uint32_t SQ_PROG_LEN  = 540;
const uint32_t SQ_MAX_PROGS = 512;
const uint32_t SQ_NAMES_MAX = 16384;
const uint32_t SQ_CHUNK     = 96;
const char*    SQ_PATH[3]   = { "/sq80/waverom.bin", "/sq80/banks.bin", "/sq80/names.txt" };

uint8_t* sData[3];                                // in PSRAM, read-only once loaded
uint32_t sLen[3];
bool     sReady = false;

// the MIDI task's
struct Get { uint8_t file; uint32_t at, end; };
const int SQ_GETS = 8;
Get     sGet[SQ_GETS];
uint8_t sGetR = 0, sGetN = 0;
bool    sInfoDue = false;

uint32_t g7(const uint8_t* p, int k) {
    uint32_t v = 0;
    for (int i = 0; i < k; i++) v |= (uint32_t)(p[i] & 0x7F) << (7 * i);
    return v;
}
void put7(uint8_t* p, uint32_t v, int k) {
    for (int i = 0; i < k; i++) p[i] = (uint8_t)((v >> (7 * i)) & 0x7F);
}

// a whole file into PSRAM: 0 if it's missing, too long, or not read in full
uint8_t* loadFile(const char* path, uint32_t maxLen, uint32_t* len) {
    SdLock _;
    File f = SD.open(path, FILE_READ);
    if (!f) return nullptr;
    uint32_t n = f.size();
    uint8_t* b = n && n <= maxLen ? (uint8_t*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
    uint32_t got = 0;
    while (b && got < n) {
        int r = f.read(b + got, n - got > 4096 ? 4096 : n - got);
        if (r <= 0) break;
        got += (uint32_t)r;
    }
    f.close();
    if (b && got != n) { heap_caps_free(b); b = nullptr; }
    *len = b ? n : 0;
    return b;
}
}  // namespace

void sq80Init() {
    const uint32_t maxLen[3] = { SQ_ROM_LEN, SQ_PROG_LEN * SQ_MAX_PROGS, SQ_NAMES_MAX };
    uint32_t t0 = millis();
    for (int i = 0; i < 3; i++) sData[i] = loadFile(SQ_PATH[i], maxLen[i], &sLen[i]);
    sReady = sData[0] && sLen[0] == SQ_ROM_LEN && sData[1] && sLen[1] && sLen[1] % SQ_PROG_LEN == 0 && sData[2];
    if (sReady)
        debugPrintf("[SQ80] %u programs, wave ROM and names in PSRAM (%u ms)\n",
                    (unsigned)(sLen[1] / SQ_PROG_LEN), (unsigned)(millis() - t0));
    else
        debugPrintf("[SQ80] no SQ-80 files in /sq80 (rom %u, banks %u, names %u bytes): the FM-1's SQ-80 is silent\n",
                    (unsigned)sLen[0], (unsigned)sLen[1], (unsigned)sLen[2]);
}

void sq80LinkRequest(const uint8_t* p, int n) {
    if (n < 1) return;
    if (p[0] == 1) { sInfoDue = true; return; }
    if (p[0] != 2 || n < 7 || !sReady) return;      // GET file, offset, length
    uint32_t file = p[1], off = g7(p + 2, 3), len = g7(p + 5, 2);
    if (file > 2 || !len || off >= sLen[file]) return;
    uint32_t end = off + len > sLen[file] ? sLen[file] : off + len;
    for (int i = 0; i < sGetN; i++) {
        const Get& g = sGet[(sGetR + i) % SQ_GETS];
        if (g.file == file && g.end == end && g.at <= off) return;   // (asked again while still going)
    }
    if (sGetN == SQ_GETS) return;                     // (the FM-1 asks again)
    sGet[(sGetR + sGetN) % SQ_GETS] = { (uint8_t)file, off, end };
    sGetN++;
}

bool sq80LinkReply(uint8_t* f, int* n) {
    if (!sInfoDue) return false;
    sInfoDue = false;
    f[0] = 13;
    f[1] = sReady ? 0 : 2;
    put7(f + 2, sReady ? sLen[1] / SQ_PROG_LEN : 0, 2);
    put7(f + 4, sLen[0], 3);
    put7(f + 7, sLen[2], 2);
    *n = 9;
    return true;
}

bool sq80LinkData(uint8_t* f, int* n) {
    if (!sGetN) return false;
    Get& g = sGet[sGetR];
    uint32_t k = g.end - g.at;
    if (k > SQ_CHUNK) k = SQ_CHUNK;
    f[0] = 14;
    f[1] = g.file;
    put7(f + 2, g.at, 3);
    int m = 5;
    const uint8_t* s = sData[g.file] + g.at;
    for (uint32_t i = 0; i < k; i += 7) {             // 7 bytes → their top bits, then their low 7 bits
        uint32_t c = k - i < 7 ? k - i : 7;
        uint8_t hi = 0;
        for (uint32_t j = 0; j < c; j++) hi |= (uint8_t)((s[i + j] >> 7) << j);
        f[m++] = hi;
        for (uint32_t j = 0; j < c; j++) f[m++] = s[i + j] & 0x7F;
    }
    g.at += k;
    if (g.at >= g.end) {
        sGetR = (uint8_t)((sGetR + 1) % SQ_GETS);
        sGetN--;
    }
    *n = m;
    return true;
}

void sq80LinkUp(bool up) {
    (void)up;
    sGetN = 0;
    sInfoDue = false;
}
#endif
