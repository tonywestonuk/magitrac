// The SoundFonts on the card, for the FM-1 (its side: ~/spampy firmware/src/sfont.c).
//
// Every preset of every /soundfonts/*.sf2 is one entry, files by name, then
// bank / program (presets with no zones — headings some files list — left
// out).  The FM-1 asks for entries by number (NAME) or for a file's first one
// (FIRST: its file knob), then for the one the performer rests on (PREP): we
// make its SAMPLE user slot image (sf2_convert.cpp), keep a copy at
// /soundfonts/.cache/<id>.fsm so the next time is only a read, and the FM-1
// pulls the image a sector at a time (GET).
//
// The list is small: the files, and for each entry its preset's record number
// in its file (2 bytes).  A name is read from its file's preset records when
// asked (one file's records are kept: browsing stays in a file).  The list is
// saved in /soundfonts/.cache/catalog.bin with a signature of the folder (its
// files' names and sizes), so a link-up re-reads only the folder.
//
// An entry's id hashes its file's name and size, its preset and the
// converter's version: the FM-1 keeps it in the slot, and skips the transfer
// when the slot already holds that id.
//
// The card's FAT has no fast seek: a seek backwards walks the file's cluster
// chain from its start (a second for a 1 GB file).  A file is read through up
// to three handles, each only ever moved forward where it can be (the preset
// records at the end, a sample, its stereo partner).
//
// The card work runs on its own task (core 0, priority 1, stack in PSRAM).
// The MIDI task, which owns the link, hands it NAME, FIRST and PREP through a
// queue, sends its answers, and streams GETs itself, one SFDATA frame a pass,
// out of the image the worker published.
#ifdef ARDUINO
#include <Arduino.h>
#include <SD.h>
#include "soundfonts.h"
#include "sf2_convert.h"
#include "sd_mutex.h"
#include "debug_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"

namespace {

const char*    SF_DIR          = "/soundfonts";
const char*    SF_CACHE_DIR    = "/soundfonts/.cache";
const char*    SF_CATALOG      = "/soundfonts/.cache/catalog.bin";
const int      SF_MAX_FILES    = 256;
const int      SF_MAX_ENTRIES  = 16000;    // (the link's entry numbers are 14 bits)
const int      SF_LIST_MAX     = 1024;     // presets listed from one file
const uint32_t SF_REC_MAX      = 2048;     // preset records kept for one file (77 KB)
const uint32_t SF_BLK          = 4096;     // card reads, each under its own SdLock
const uint8_t  SF_CONV_VERSION = 2;        // in every id: a converter change makes fresh images
const uint32_t SF_CHUNK        = 96;       // image bytes an SFDATA frame carries (sfont.c SF_CHUNK)
const uint32_t SF_CAT_MAGIC    = 0x54434653;   // "SFCT"
const int      SF_HANDLES      = 3;

struct SfFile  { char name[64]; uint32_t size, phdrOff; uint16_t first, count, nrec, rsv; };
struct Req     { uint8_t op, k; uint16_t n; uint32_t id; };
const int SF_REP_MAX = 111;                     // type + payload: a frame of at most 116 bytes (the FM-1 takes 128)
struct Rep     { uint8_t n; uint8_t f[SF_REP_MAX + 1]; };
struct CatHdr  { uint32_t magic, sig; uint16_t files, rsv; uint32_t entries; };

// the worker's
SfFile*   sFiles = nullptr;
int       sFileN = 0;
uint16_t* sIdx   = nullptr;                // entry → its preset's record number in its file
int       sCatN  = 0;
bool      sListed = false;
uint8_t*  sRec   = nullptr;                // one file's preset records
int       sRecFile = -1;

QueueHandle_t sReqQ = nullptr, sRepQ = nullptr;
volatile bool sStale = true;               // list the card again before the next answer

// the image: written by the worker, read by the MIDI task while ready
uint8_t*          sImg = nullptr;
volatile bool     sImgReady  = false;
volatile uint32_t sImgLen    = 0, sImgId = 0;
volatile bool     sStreaming = false;      // the MIDI task is reading it

// the MIDI task's
struct Get { uint32_t at, end; };
Get     sGet[4];
uint8_t sGetR = 0, sGetN = 0;

void* psram(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

uint32_t g7(const uint8_t* p, int k) {
    uint32_t v = 0;
    for (int i = 0; i < k; i++) v |= (uint32_t)(p[i] & 0x7F) << (7 * i);
    return v;
}
void put7(uint8_t* p, uint32_t v, int k) {
    for (int i = 0; i < k; i++) p[i] = (uint8_t)((v >> (7 * i)) & 0x7F);
}
uint32_t fnv(uint32_t h, const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

// ---- the card: a file through forward-moving handles, small reads a block at a time --
struct Hnd    { File f; uint32_t pos, used; };
struct FileIo { char path[96]; Hnd h[SF_HANDLES]; int nh; uint8_t* blk; uint32_t blkOff, blkLen, reads, tick; };

Hnd* pickHandle(FileIo* io, uint32_t off) {
    Hnd* best = nullptr;
    for (int i = 0; i < io->nh; i++)                   // the nearest behind: a forward seek
        if (io->h[i].pos <= off && (!best || io->h[i].pos > best->pos)) best = &io->h[i];
    if (best && (off - best->pos <= 4 * 1024 * 1024 || io->nh == SF_HANDLES)) return best;
    if (io->nh < SF_HANDLES) {                         // far ahead or none behind: a fresh handle
        Hnd* h = &io->h[io->nh];
        { SdLock _; h->f = SD.open(io->path, FILE_READ); }
        if (h->f) { h->pos = 0; io->nh++; return h; }
        if (best) return best;
    }
    Hnd* lru = &io->h[0];                              // a seek back (from the file's start)
    for (int i = 1; i < io->nh; i++) if (io->h[i].used < lru->used) lru = &io->h[i];
    return io->nh ? lru : nullptr;
}

bool hRead(FileIo* io, uint32_t off, uint8_t* d, uint32_t n, size_t* got) {
    Hnd* h = pickHandle(io, off);
    if (!h) return false;
    h->used = ++io->tick;
    if ((++io->reads & 7) == 0) vTaskDelay(1);         // a breath for core 0's idle task
    SdLock _;
    if (h->pos != off && !h->f.seek(off)) { h->pos = UINT32_MAX; return false; }
    *got = h->f.read(d, n);
    h->pos = off + (uint32_t)*got;
    return true;
}

bool ioRead(void* ctx, uint32_t off, void* dst, uint32_t n) {
    FileIo* io = (FileIo*)ctx;
    uint8_t* d = (uint8_t*)dst;
    while (n) {
        if (io->blkLen && off >= io->blkOff && off < io->blkOff + io->blkLen) {
            uint32_t k = io->blkOff + io->blkLen - off;
            if (k > n) k = n;
            memcpy(d, io->blk + (off - io->blkOff), k);
            d += k; off += k; n -= k;
            continue;
        }
        size_t got;
        if (n >= SF_BLK) {                             // a long read straight in, a block per lock
            if (!hRead(io, off, d, SF_BLK, &got) || got != SF_BLK) return false;
            d += SF_BLK; off += SF_BLK; n -= SF_BLK;
            continue;
        }
        uint32_t b = off & ~(SF_BLK - 1);
        if (!hRead(io, b, io->blk, SF_BLK, &got) || !got || off >= b + got) return false;
        io->blkOff = b;
        io->blkLen = (uint32_t)got;
    }
    return true;
}

bool ioOpen(FileIo& io, const SfFile& sf, Sf2Io& sio) {
    snprintf(io.path, sizeof io.path, "%s/%s", SF_DIR, sf.name);
    io.nh = 0;
    io.blkLen = io.reads = io.tick = 0;
    io.blk = (uint8_t*)psram(SF_BLK);
    if (!io.blk) return false;
    Hnd* h = pickHandle(&io, 0);
    if (!h) { heap_caps_free(io.blk); io.blk = nullptr; return false; }
    sio.read = ioRead;
    sio.ctx  = &io;
    sio.size = sf.size;
    return true;
}
void ioClose(FileIo& io) {
    { SdLock _; for (int i = 0; i < io.nh; i++) io.h[i].f.close(); }
    io.nh = 0;
    heap_caps_free(io.blk);
    io.blk = nullptr;
}

// ---- the list -----------------------------------------------------------------------
int byName(const void* a, const void* b) {
    return strcasecmp(((const SfFile*)a)->name, ((const SfFile*)b)->name);
}
int byBankProg(const void* a, const void* b) {
    const Sf2PresetInfo* x = (const Sf2PresetInfo*)a;
    const Sf2PresetInfo* y = (const Sf2PresetInfo*)b;
    if (x->bank != y->bank) return x->bank < y->bank ? -1 : 1;
    if (x->program != y->program) return x->program < y->program ? -1 : 1;
    return x->index < y->index ? -1 : x->index > y->index;
}

// the folder's .sf2 files (name, size) into sFiles, sorted; its signature
uint32_t listFolder() {
    int nf = 0;
    {
        SdLock _;
        File dir = SD.open(SF_DIR);
        if (dir && dir.isDirectory()) {
            for (File e = dir.openNextFile(); e && nf < SF_MAX_FILES; e = dir.openNextFile()) {
                const char* nm = e.name();
                size_t L = strlen(nm);
                if (!e.isDirectory() && nm[0] != '.' && L > 4 && L < sizeof sFiles[0].name &&
                    strcasecmp(nm + L - 4, ".sf2") == 0) {
                    memset(&sFiles[nf], 0, sizeof sFiles[nf]);
                    memcpy(sFiles[nf].name, nm, L + 1);
                    sFiles[nf].size = (uint32_t)e.size();
                    nf++;
                }
                e.close();
            }
        }
        if (dir) dir.close();
    }
    qsort(sFiles, nf, sizeof(SfFile), byName);
    sFileN = nf;
    uint32_t h = 2166136261u;
    h = fnv(h, &SF_CONV_VERSION, 1);
    h = fnv(h, &SF_LIST_MAX, sizeof SF_LIST_MAX);
    h = fnv(h, &SF_REC_MAX, sizeof SF_REC_MAX);
    for (int i = 0; i < nf; i++) {
        h = fnv(h, sFiles[i].name, strlen(sFiles[i].name) + 1);
        h = fnv(h, &sFiles[i].size, 4);
    }
    return h;
}

bool loadCatalog(uint32_t sig) {
    File f;
    {
        SdLock _;
        if (!SD.exists(SF_CATALOG)) return false;
        f = SD.open(SF_CATALOG, FILE_READ);
    }
    if (!f) return false;
    CatHdr h = {};
    bool ok;
    { SdLock _; ok = f.read((uint8_t*)&h, sizeof h) == sizeof h; }
    ok = ok && h.magic == SF_CAT_MAGIC && h.sig == sig && h.files <= SF_MAX_FILES && h.entries <= SF_MAX_ENTRIES;
    uint32_t fb = h.files * sizeof(SfFile), eb = h.entries * 2;
    for (uint32_t at = 0; ok && at < fb; at += SF_BLK) {
        uint32_t k = fb - at < SF_BLK ? fb - at : SF_BLK;
        SdLock _;
        ok = f.read((uint8_t*)sFiles + at, k) == k;
    }
    for (uint32_t at = 0; ok && at < eb; at += SF_BLK) {
        uint32_t k = eb - at < SF_BLK ? eb - at : SF_BLK;
        SdLock _;
        ok = f.read((uint8_t*)sIdx + at, k) == k;
    }
    { SdLock _; f.close(); }
    if (!ok) return false;
    sFileN = h.files;
    sCatN  = (int)h.entries;
    return true;
}

void saveCatalog(uint32_t sig) {
    char t[48];
    snprintf(t, sizeof t, "%s/catalog.tmp", SF_CACHE_DIR);
    File f;
    {
        SdLock _;
        if (!SD.exists(SF_CACHE_DIR)) SD.mkdir(SF_CACHE_DIR);
        f = SD.open(t, FILE_WRITE);
    }
    if (!f) return;
    CatHdr h = { SF_CAT_MAGIC, sig, (uint16_t)sFileN, 0, (uint32_t)sCatN };
    bool ok;
    { SdLock _; ok = f.write((const uint8_t*)&h, sizeof h) == sizeof h; }
    uint32_t fb = sFileN * sizeof(SfFile), eb = sCatN * 2;
    for (uint32_t at = 0; ok && at < fb; at += SF_BLK) {
        uint32_t k = fb - at < SF_BLK ? fb - at : SF_BLK;
        SdLock _;
        ok = f.write((const uint8_t*)sFiles + at, k) == k;
    }
    for (uint32_t at = 0; ok && at < eb; at += SF_BLK) {
        uint32_t k = eb - at < SF_BLK ? eb - at : SF_BLK;
        SdLock _;
        ok = f.write((const uint8_t*)sIdx + at, k) == k;
    }
    SdLock _;
    f.close();
    if (ok) {
        if (SD.exists(SF_CATALOG)) SD.remove(SF_CATALOG);
        ok = SD.rename(t, SF_CATALOG);
    }
    if (!ok) SD.remove(t);
}

void postListing();

void scan() {
    uint32_t t0 = millis();
    sStale   = false;
    sListed  = true;
    sCatN    = 0;
    sRecFile = -1;
    if (!sFiles || !sIdx) return;
    uint32_t sig = listFolder();
    int found = sFileN;
    if (loadCatalog(sig)) {
        debugPrintf("[SF] %d presets in %d files, from the saved list (%u ms)\n", sCatN, sFileN,
                    (unsigned)(millis() - t0));
        return;
    }
    postListing();                                     // (the FM-1 waits: this takes seconds)
    Sf2PresetInfo* tmp = (Sf2PresetInfo*)psram(SF_LIST_MAX * sizeof(Sf2PresetInfo));
    if (!tmp) { sFileN = 0; return; }
    int keep = 0;
    for (int fi = 0; fi < found && sCatN < SF_MAX_ENTRIES; fi++) {
        SfFile sf = sFiles[fi];
        FileIo io;
        Sf2Io sio;
        int total = 0, k = -1;
        uint32_t phdrOff = 0;
        if (ioOpen(io, sf, sio)) {
            k = sf2ListPresets(sio, tmp, SF_LIST_MAX, &total, &phdrOff);
            ioClose(io);
        }
        int m = 0;
        for (int i = 0; i < k; i++) if (tmp[i].index < SF_REC_MAX) tmp[m++] = tmp[i];
        if (m <= 0) {
            debugPrintf("[SF] %s: %s\n", sf.name, k < 0 ? "not a SoundFont we can read" : "no presets");
            continue;
        }
        qsort(tmp, m, sizeof *tmp, byBankProg);
        if (m > SF_MAX_ENTRIES - sCatN) m = SF_MAX_ENTRIES - sCatN;
        sf.phdrOff = phdrOff;
        sf.nrec    = (uint16_t)((uint32_t)total < SF_REC_MAX ? (uint32_t)total : SF_REC_MAX);
        sf.first   = (uint16_t)sCatN;
        sf.count   = (uint16_t)m;
        for (int i = 0; i < m; i++) sIdx[sCatN++] = tmp[i].index;
        sFiles[keep++] = sf;                           // (files with nothing playable leave the list)
    }
    heap_caps_free(tmp);
    sFileN = keep;
    saveCatalog(sig);
    debugPrintf("[SF] %d presets in %d files, listed (%u ms)\n", sCatN, sFileN, (unsigned)(millis() - t0));
}

int fileOf(int n) {                                    // the file holding entry n
    int lo = 0, hi = sFileN - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (sFiles[mid].first <= n) lo = mid; else hi = mid - 1;
    }
    return lo;
}

// entry n's preset: name, bank, program and id (its file's records read once)
bool entryInfo(int n, Sf2PresetInfo* pi, uint32_t* id, int* file) {
    if (n < 0 || n >= sCatN) return false;
    int f = fileOf(n);
    const SfFile& sf = sFiles[f];
    if (sRecFile != f) {
        heap_caps_free(sRec);
        sRec = (uint8_t*)psram(sf.nrec * SF2_PHDR);
        sRecFile = -1;
        if (!sRec) return false;
        FileIo io;
        Sf2Io sio;
        if (!ioOpen(io, sf, sio)) return false;
        bool ok = sio.read(&io, sf.phdrOff, sRec, sf.nrec * SF2_PHDR);
        ioClose(io);
        if (!ok) return false;
        sRecFile = f;
    }
    uint16_t idx = sIdx[n];
    if (idx >= sf.nrec) return false;
    sf2DecodePreset(sRec + idx * SF2_PHDR, idx, pi);
    uint32_t h = 2166136261u;
    h = fnv(h, &SF_CONV_VERSION, 1);
    h = fnv(h, sf.name, strlen(sf.name));
    h = fnv(h, &sf.size, 4);
    h = fnv(h, &pi->index, 2);
    h = fnv(h, &pi->bank, 2);
    h = fnv(h, &pi->program, 2);
    *id = h;
    *file = f;
    return true;
}

// ---- answers ------------------------------------------------------------------------
void post(const Rep& r) { xQueueSend(sRepQ, &r, pdMS_TO_TICKS(20)); }

void postListing() {
    Rep r = {};
    r.f[0] = 10;
    r.f[1] = 1;                                        // still listing: ask again
    r.n = 2;
    post(r);
}

char upperAscii(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : (c >= 32 && c < 127) ? c : '?'; }

// SFFILES: status (0 ok, 2 none), f, the files, the presets (2 groups each),
// then from file f as many as fit: its first preset, its presets (2 groups
// each), its name (no .sf2, upper case, up to 16), 0.  All from memory: the
// FM-1 takes the whole list at link-up, so its files never wait on the card.
void replyFiles(int f) {
    Rep r = {};
    r.f[0] = 10;
    if (!sFileN) {
        r.f[1] = 2;
        r.n = 2;
        post(r);
        return;
    }
    put7(r.f + 2, (uint32_t)f, 2);
    put7(r.f + 4, (uint32_t)sFileN, 2);
    put7(r.f + 6, (uint32_t)sCatN, 2);
    int k = 8;
    for (; f < sFileN; f++) {
        const char* fn = sFiles[f].name;
        int fl = (int)strlen(fn) - 4;                  // (no ".sf2")
        if (fl < 0) fl = 0;
        if (fl > 16) fl = 16;
        if (k + 4 + fl + 1 > SF_REP_MAX) break;
        put7(r.f + k, sFiles[f].first, 2);
        put7(r.f + k + 2, sFiles[f].count, 2);
        k += 4;
        for (int i = 0; i < fl; i++) r.f[k++] = (uint8_t)upperAscii(fn[i]);
        r.f[k++] = 0;
    }
    r.n = (uint8_t)k;
    post(r);
}

// SFNAMES: n, the presets (2 groups each), how many follow, then each: its id
// (5 groups), its name (upper case, up to 20), 0.  Up to k (<= 4) of n's file
// only, so one read of its preset headers (entryInfo keeps them) names them all.
void replyNames(int n, int k) {
    Rep r = {};
    r.f[0] = 11;
    put7(r.f + 1, (uint32_t)n, 2);
    put7(r.f + 3, (uint32_t)sCatN, 2);
    int at = 6, got = 0, file = -1;
    for (int j = n; j < sCatN && got < k && got < 4; j++) {
        Sf2PresetInfo pi;
        uint32_t id = 0;
        int f = 0;
        if (!entryInfo(j, &pi, &id, &f) || (file >= 0 && f != file)) break;
        file = f;
        int nl = 0;
        while (nl < 20 && pi.name[nl]) nl++;
        if (at + 5 + nl + 1 > SF_REP_MAX) break;
        put7(r.f + at, id, 5);
        at += 5;
        for (int i = 0; i < nl; i++) r.f[at++] = (uint8_t)upperAscii(pi.name[i]);
        r.f[at++] = 0;
        got++;
    }
    r.f[5] = (uint8_t)got;
    r.n = (uint8_t)at;
    post(r);
}

void replyStat(int status, int n, uint32_t len) {
    Rep r = {};
    r.f[0] = 8;
    r.f[1] = (uint8_t)status;
    put7(r.f + 2, (uint32_t)n, 2);
    put7(r.f + 4, len, 3);
    r.n = 7;
    post(r);
}

void cachePath(char* p, size_t n, uint32_t id) {
    snprintf(p, n, "%s/%08lX.fsm", SF_CACHE_DIR, (unsigned long)id);
}

bool cacheRead(uint32_t id, uint32_t* len) {
    char p[48];
    cachePath(p, sizeof p, id);
    File f;
    {
        SdLock _;
        if (!SD.exists(p)) return false;
        f = SD.open(p, FILE_READ);
    }
    if (!f) return false;
    uint32_t n = (uint32_t)f.size();
    bool ok = n > SF_SLOT_DATA && n <= SF_SLOT_SIZE;
    for (uint32_t at = 0; ok && at < n; at += SF_BLK) {
        uint32_t k = n - at < SF_BLK ? n - at : SF_BLK;
        SdLock _;
        ok = f.read(sImg + at, k) == k;
    }
    { SdLock _; f.close(); }
    if (!ok || !sf2ImageValid(sImg, n, id)) return false;
    *len = n;
    return true;
}

void cacheWrite(uint32_t id, uint32_t len) {
    char p[48], t[48];
    cachePath(p, sizeof p, id);
    snprintf(t, sizeof t, "%s/new.tmp", SF_CACHE_DIR);
    File f;
    {
        SdLock _;
        if (!SD.exists(SF_CACHE_DIR)) SD.mkdir(SF_CACHE_DIR);
        f = SD.open(t, FILE_WRITE);
    }
    if (!f) return;
    bool ok = true;
    for (uint32_t at = 0; ok && at < len; at += SF_BLK) {
        uint32_t k = len - at < SF_BLK ? len - at : SF_BLK;
        SdLock _;
        ok = f.write(sImg + at, k) == k;
    }
    SdLock _;
    f.close();
    if (ok) {
        if (SD.exists(p)) SD.remove(p);
        ok = SD.rename(t, p);
    }
    if (!ok) SD.remove(t);
}

void prep(int n, uint32_t id) {
    Sf2PresetInfo pi;
    uint32_t eid = 0;
    int f = 0;
    if (!entryInfo(n, &pi, &eid, &f) || eid != id) { replyStat(3, n, 0); return; }
    if (sImgReady && sImgId == id) { replyStat(0, n, sImgLen); return; }
    if (!sImg && !(sImg = (uint8_t*)psram(SF_SLOT_SIZE))) { replyStat(2, n, 0); return; }

    sImgReady = false;                                 // the MIDI task off the image first
    __sync_synchronize();
    for (int i = 0; i < 50 && sStreaming; i++) vTaskDelay(2);

    uint32_t len = 0, t0 = millis();
    if (cacheRead(id, &len)) {
        debugPrintf("[SF] %s: from the cache, %u B (%u ms)\n", pi.name, (unsigned)len, (unsigned)(millis() - t0));
    } else {
        replyStat(1, n, 0);                            // converting
        FileIo io;
        Sf2Io sio;
        Sf2ConvertStats st = {};
        SfSlotExt x = {};
        x.id    = id;
        x.entry = (uint16_t)n;
        for (int i = 0; i < 20 && pi.name[i]; i++)
            x.name[i] = (pi.name[i] >= 'a' && pi.name[i] <= 'z') ? (char)(pi.name[i] - 32) : pi.name[i];
        bool ok = ioOpen(io, sFiles[f], sio);
        if (ok) {
            ok = sf2ConvertPreset(sio, sIdx[n], x, sImg, &len, &st);
            ioClose(io);
        } else {
            snprintf(st.err, sizeof st.err, "can't open %s", sFiles[f].name);
        }
        if (!ok) {
            debugPrintf("[SF] %s: conversion failed: %s\n", pi.name, st.err);
            replyStat(2, n, 0);
            return;
        }
        debugPrintf("[SF] %s (%s): %d zones of %d samples, %u Hz, %u B%s%s%s (%u ms)\n", pi.name, sFiles[f].name,
                    st.zones, st.samples, (unsigned)st.rateHz, (unsigned)len, st.truncated ? ", cut short" : "",
                    st.tailsDropped ? ", no release tails" : "", st.unlooped ? ", loops dropped" : "",
                    (unsigned)(millis() - t0));
        cacheWrite(id, len);
    }
    sImgLen = len;
    sImgId  = id;
    __sync_synchronize();
    sImgReady = true;
    replyStat(0, n, len);
}

void sfTask(void*) {
    for (;;) {
        Req r;
        if (xQueueReceive(sReqQ, &r, portMAX_DELAY) != pdTRUE) continue;
        if (sStale || !sListed) scan();
        if (r.op == 4)      replyFiles(r.n);
        else if (r.op == 5) replyNames(r.n, r.k);
        else                prep(r.n, r.id);
    }
}

}  // namespace

void soundfontsInit() {
    sFiles = (SfFile*)psram(SF_MAX_FILES * sizeof(SfFile));
    sIdx   = (uint16_t*)psram(SF_MAX_ENTRIES * sizeof(uint16_t));
    sReqQ  = xQueueCreateWithCaps(8, sizeof(Req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    sRepQ  = xQueueCreateWithCaps(8, sizeof(Rep), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!sFiles || !sIdx || !sReqQ || !sRepQ ||
        xTaskCreatePinnedToCoreWithCaps(sfTask, "sfont", 8192, nullptr, 1, nullptr, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        debugPrintf("[SF] no memory: the FM-1 gets no soundfonts\n");
        sReqQ = nullptr;
    }
}

// ---- the MIDI task's side -----------------------------------------------------------
void sfLinkRequest(const uint8_t* p, int n) {
    if (!sReqQ || n < 1) return;
    if (p[0] == 2) {                                   // GET offset, length: streamed from here
        if (n < 6 || !sImgReady) return;
        uint32_t off = g7(p + 1, 3), len = g7(p + 4, 2), L = sImgLen;
        if (!len || off >= L) return;
        uint32_t end = off + len > L ? L : off + len;
        for (int i = 0; i < sGetN; i++) {
            const Get& g = sGet[(sGetR + i) & 3];
            if (g.end == end && g.at <= off) return;   // (asked again while still going)
        }
        if (sGetN == 4) return;
        sGet[(sGetR + sGetN) & 3] = { off, end };
        sGetN++;
        return;
    }
    Req r = {};
    if (p[0] == 4 && n >= 3)      { r.op = 4; r.n = (uint16_t)g7(p + 1, 2); }
    else if (p[0] == 5 && n >= 4) { r.op = 5; r.n = (uint16_t)g7(p + 1, 2); r.k = p[3]; }
    else if (p[0] == 1 && n >= 8) { r.op = 1; r.n = (uint16_t)g7(p + 1, 2); r.id = g7(p + 3, 5); }
    else return;
    xQueueSend(sReqQ, &r, 0);                          // (full: the FM-1 asks again)
}

bool sfLinkReply(uint8_t* f, int* n) {
    Rep r;
    if (!sRepQ || xQueueReceive(sRepQ, &r, 0) != pdTRUE) return false;
    memcpy(f, r.f, r.n);
    *n = r.n;
    return true;
}

bool sfLinkData(uint8_t* f, int* n) {
    if (!sGetN) { sStreaming = false; return false; }
    sStreaming = true;
    __sync_synchronize();
    if (!sImgReady) { sGetN = 0; sStreaming = false; return false; }
    Get& g = sGet[sGetR];
    uint32_t k = g.end - g.at;
    if (k > SF_CHUNK) k = SF_CHUNK;
    f[0] = 9;
    put7(f + 1, g.at, 3);
    int m = 4;
    const uint8_t* s = sImg + g.at;
    for (uint32_t i = 0; i < k; i += 7) {              // 7 bytes → their top bits, then their low 7 bits
        uint32_t c = k - i < 7 ? k - i : 7;
        uint8_t hi = 0;
        for (uint32_t j = 0; j < c; j++) hi |= (uint8_t)((s[i + j] >> 7) << j);
        f[m++] = hi;
        for (uint32_t j = 0; j < c; j++) f[m++] = s[i + j] & 0x7F;
    }
    g.at += k;
    if (g.at >= g.end) {
        sGetR = (sGetR + 1) & 3;
        if (!--sGetN) sStreaming = false;
    }
    *n = m;
    return true;
}

void sfLinkUp(bool up) {
    if (up) sStale = true;
    sGetN = 0;
    sStreaming = false;
    if (!up && sRepQ) xQueueReset(sRepQ);
}
#endif
