// SoundFont 2 → the FM-1's user sample slot (SPAMPY: ~/spampy firmware/src/eng_sample.c).
//
// A slot is 80 KB of flash: a 512-byte header (magic "FSMP", up to 16 zones),
// then IMA ADPCM, 4 bits a sample.  One SF2 preset becomes one slot: one
// velocity layer (the one a velocity of 100 plays), stereo pairs mixed to
// mono, at most 16 key ranges (neighbours merged, the one with the nearer
// root kept), resampled (windowed sinc) so the whole preset fits — up to
// 32 kHz, down to 12 kHz, then long one-shots cut short with a fade.
// Loops stay seamless: a loop's length becomes a whole number of output
// samples and the samples inside it are worked out as a periodic signal.
//
// Pure C++: the server reads the file through Sf2Io (SD), the host test
// through stdio (test_sf2_convert.cpp).
#pragma once
#include <stddef.h>
#include <stdint.h>

static const uint32_t SF_SLOT_SIZE  = 0x14000;      // SMP_USER_SIZE
static const uint32_t SF_SLOT_DATA  = 512;          // SMP_USER_DATA: the ADPCM starts here
static const uint32_t SF_SLOT_ZONES = 16;
static const uint32_t SF_SLOT_MAGIC = 0x504D5346;   // "FSMP"

// Ours, in the header's last 32 bytes (after the 16 zones, which the FM-1's
// own code never reads): which soundfont preset the slot holds.
static const uint32_t SF_EXT_OFF   = 480;
static const uint32_t SF_EXT_MAGIC = 0x544E4653;    // "SFNT"
struct SfSlotExt {
    uint32_t magic;          // SF_EXT_MAGIC
    uint32_t id;             // the preset's id (soundfonts.cpp: file name, size, bank, program)
    uint16_t entry;          // its place in the server's list when converted
    uint16_t rsv;
    char     name[20];       // the preset's name, NUL-padded (not terminated when 20 long)
};
static_assert(sizeof(SfSlotExt) == 32, "SfSlotExt fills the header's last 32 bytes");

struct Sf2Io {
    bool (*read)(void* ctx, uint32_t off, void* dst, uint32_t n);   // false = failed
    void*    ctx;
    uint32_t size;           // the file's length
};

struct Sf2PresetInfo {
    char     name[21];
    uint16_t bank, program;
    uint16_t index;          // its phdr record: what sf2ConvertPreset takes
};

// The file's presets in phdr order (not the terminal record, nor presets with
// no zones — headings some files list between sections): up to max into out;
// returns how many, -1 = not a SoundFont.  *total = how many records it has;
// *phdrOff = where its preset records start (SF2_PHDR bytes each, in order).
int sf2ListPresets(const Sf2Io& io, Sf2PresetInfo* out, int max, int* total,
                   uint32_t* phdrOff = nullptr);

// One of those records (read from phdrOff + index * SF2_PHDR) as the list gives it.
static const uint32_t SF2_PHDR = 38;
void sf2DecodePreset(const uint8_t* rec, uint16_t index, Sf2PresetInfo* out);

struct Sf2ConvertStats {
    int      zones;          // key ranges in the slot
    int      samples;        // distinct samples behind them
    uint32_t dataLen;        // ADPCM bytes
    uint32_t rateHz;         // the highest output rate used
    bool     truncated;      // a one-shot was cut short to fit
    bool     tailsDropped;   // loop-then-release samples lost their release tail
    bool     unlooped;       // loops too long to fit: played as one-shots, cut short
    char     err[48];        // why it failed
};

// Preset `index` (an Sf2PresetInfo::index) → a whole slot image, header and
// data, in image[SF_SLOT_SIZE]; *len = the bytes used (header + data).
// `ext` goes into the header as it is (its magic is set here).  Allocates
// working memory (PSRAM on the server, < 0.5 MB) and frees it before return.
bool sf2ConvertPreset(const Sf2Io& io, uint16_t index, const SfSlotExt& ext,
                      uint8_t* image, uint32_t* len, Sf2ConvertStats* st);

// A slot image of `len` bytes the FM-1 will take (magic, version, zone count,
// data length, data CRC) and whose extension names preset `id` — the check
// on an image read back from the card's cache.
bool sf2ImageValid(const uint8_t* image, uint32_t len, uint32_t id);
