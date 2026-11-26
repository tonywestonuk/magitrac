#pragma once
#include <Arduino.h>

// ── Constants ────────────────────────────────────────────────────────────────

#define MAX_PATTERNS      50
#define MAX_ROWS          64
#define MAX_COLUMNS       21   // 1 input (col 0) + 20 outputs (cols 1..20)
#define MAX_SONG_NOTES  4000   // sparse pool shared across all patterns
#define MAX_INSTRUMENTS  256
#define INSTRUMENT_NAME_LEN 12  // 11 chars + null

// ── Sparse note node ──────────────────────────────────────────────────────────
// Stored in Song::notePool[MAX_SONG_NOTES]. Each pattern holds a circular linked
// list through this pool (last node's next == noteHead). Free nodes form a
// separate singly-linked chain via noteFreeHead (tail sentinel: 0xFFFF).
#define NOTE_NULL 0xFFFF

struct NoteNode {
    uint8_t  row;
    uint8_t  col;
    uint8_t  note;
    uint8_t  velocity;   // 0–127 = explicit, 0x80+ = use default (100)
    uint8_t  effect;
    uint8_t  param;
    uint16_t next;   // next node index in pool (circular within pattern, or free list chain)
};

// note values: 0 = empty, 1 = C-0, 2 = C#0, ..., 12 = B-0, 13 = C-1, ...
// octave = (note-1)/12,  semitone = (note-1)%12
#define NOTE_EMPTY  0
#define NOTE_OFF    0xFF // silence: sends note-off on the column, no note-on
#define NOTE_ANY    0xFE // col-0: WAIT/SYNC triggers on any performed note
#define NOTE_MAX    96   // B-7
#define EFFECT_AVRG 0x0D // column-0 effect: at row-fire, set BPM to mean of last 4 WAIT-derived BPMs
#define EFFECT_SYNC 0x0E // column-0 effect: snap to this row when performer plays matching note
#define EFFECT_WAIT 0x0F // column-0 effect: snap AND halt until performer plays matching note (500 ms timeout)
#define EFFECT_WAT1 0x10 // column-0 effect: WAIT variant with 1 s timeout
#define EFFECT_WAT2 0x11 // column-0 effect: WAIT variant with 2 s timeout
#define IS_WAIT_EFFECT(e) ((e) == EFFECT_WAIT || (e) == EFFECT_WAT1 || (e) == EFFECT_WAT2)
#define EFFECT_PASA 0x12 // column-0 effect: PASS-All — absorbs every matching note until playhead passes
#define EFFECT_PAN  0x0A // MIDI output-col effect: pan — param is the MIDI pan position (CC 10):
                         //   00 = hard left, 40 = centre, 7F = hard right (above 7F is sent as 7F).
#define EFFECT_RTRG 0x1B // MIDI output-col effect: retrigger — replay the note within its own row.
                         // param = total hit count (0/1 → 2 = "play twice"); clamped to 2..8.
                         // SFX / pixel_post columns ignore it.

// How many times a retrigger note fires across its row (default 2 = play twice).
inline uint8_t retrigHits(uint8_t param) {
    uint8_t h = (param < 2) ? 2 : param;
    return (h > 8) ? 8 : h;
}

// Block-end navigation — stored in Pattern::blockEndNav as xxyyyyyy
//   xx = mode:  00=loop, 01=forward, 10=backward, 11=absolute
//   yyyyyy = target (0–63), meaning depends on mode
// Special whole-byte sentinel NAV_RNT means "return to whichever block last
// passed control to this one" (subroutine-style).  Encoded as 0x3F so it
// occupies an otherwise unused combination (LOOP ignores its target field,
// so a non-zero target with mode==LOOP can only happen via NAV_RNT).
#define NAV_MODE_MASK   0xC0
#define NAV_TARGET_MASK 0x3F
#define NAV_LOOP        0x00  // 00: loop current pattern
#define NAV_FWD         0x40  // 01: jump forward by y patterns
#define NAV_BACK        0x80  // 10: jump backward by y patterns
#define NAV_ABS         0xC0  // 11: absolute jump to pattern y
#define NAV_RNT         0x3F  // sentinel: return to the calling block

// ── Structs ──────────────────────────────────────────────────────────────────

// Velocity: 0x80 (high bit set) = use default (100).  0–127 = explicit.
#define VEL_DEFAULT 0x80

struct Note {
    uint8_t note;        // 0 = empty, 1–96
    uint8_t velocity;    // 0–127 = explicit, 0x80+ = use default (100)
    uint8_t effect;      // 0 = none, 0x00–0xFF (2 hex digits)
    uint8_t param;       // effect parameter byte (0x00–0xFF)
};

// ── Instrument (library preset — no MIDI channel) ────────────────────────────

struct Instrument {
    char    name[INSTRUMENT_NAME_LEN]; // display name (11 chars + null)
    uint8_t bankMSB;      // CC0, 0–127
    uint8_t program;      // 0–127
    uint8_t volume;       // CC7, 0–127
    int8_t  transpose;    // semitones, –24 to +24
    uint8_t _pad[2];      // reserved (sizeof stays 18 for SD compat)
};

// ── Performer sync — note matching table ──────────────────────────────────────
//
// Each pattern defines which pitch classes the performer may play at its input
// note rows, and what happens when each is played.
// Indexed by semitone (0=C, 1=C#, ... 11=B) — octave is ignored for matching.

// What happens to block position when this note is played
enum class BlockSwitch : uint8_t {
    STAY      = 0,  // remain in current block, continue from current row
    SAME_POS  = 1,  // jump to switchTarget block, keep current row position
    TOP       = 2,  // jump to switchTarget block, restart from row 0
};

// What happens to the transposition state when this note is played
enum class TransposeAction : uint8_t {
    KEEP   = 0,  // leave current transposition unchanged
    NOTE   = 1,  // derive transpose from performed note's pitch class (C=0,D=2,E=4…)
    CUSTOM = 2,  // apply transposeValue semitones to all output notes
};

// What happens to the row position when the performer plays a different pitch class
enum class KeyChangeMode : uint8_t {
    SAME_POS = 0,  // keep current row position unchanged
    TOP      = 1,  // scan to end of block observing BLK+/BLK-, jump to row 0 of result
};

struct InputNoteEntry {
    BlockSwitch     switchMode;      // what to do with block position (default: STAY)
    uint8_t         switchTarget;    // target pattern index (used when switchMode != STAY)
    TransposeAction transposeAction; // whether to change transposition (default: KEEP)
    int8_t          transposeValue;  // semitone offset to apply (used when action == CUSTOM)
};

// ── Performance pad config ──────────────────────────────────────────────────
#define PERF_PAD_COUNT    8
#define PERF_PAD_NAME_LEN 12   // 11 chars + null

struct PerfPadConfig {
    char    name[PERF_PAD_NAME_LEN];  // custom name; empty string = use block number
    uint8_t mode;                      // 0 = IMMEDIATE, 1 = QUEUED
};

// Column 0 is always the input (MIDI-in) track. Columns 1..N-1 are MIDI output.
#define INPUT_COLUMN 0

// Special "channel" used by ColumnSettings::midiChannel to route a column's
// output to the server's onboard sample player instead of UART MIDI.  Sample
// is selected by ColumnSettings::program (id into /samples/samples.txt).
#define SFX_CHANNEL  17

// Special "channel" routing a column to the server's onboard organ synth
// (drawbar_organ.cpp) instead of UART MIDI.  The organ's full patch (voice,
// drawbars, sliders, effects) lives ONCE per song in Song::organ — one organ
// per song; ORGAN columns just play it.  The organ owns the codec while a
// song with an unmuted organ column plays, so SFX columns are silent then.
#define ORGAN_CHANNEL  19

// Special "channel" routing a column to pixel_post broadcasts (no MIDI).
//   note.note      → MSG_SELECT_EFFECT effect index = note - 1 (C-0=0, C#0=1, …)
//                    Deduped per column; only sent when it changes.  NOTE_OFF
//                    does NOT reset the last-sent record.
//   note            → also sets the per-column "pressed" state to ON
//   NOTE_OFF        → sets per-column "pressed" state to OFF
//   note.velocity   → MSG_SLIDER value (mapped 0-127 → 0-254), rides pressed
//   note.effect/param → MSG_MOVE X/Y, rides pressed
#define PIXELPOST_CHANNEL  18

// ── Per-column MIDI output settings ──────────────────────────────────────────
// One per column PER SONG (Song::columns) — shared by every pattern.

struct ColumnSettings {
    uint8_t midiChannel;               // 1–16 (0 = muted/unset), or one of the
                                       // special routes SFX_CHANNEL /
                                       // PIXELPOST_CHANNEL / ORGAN_CHANNEL
    uint8_t bankMSB;                   // CC0, 0–127
    uint8_t program;                   // 0–127
    uint8_t volume;                    // CC7, 0–127
    int8_t  transpose;                 // semitones, –24 to +24
    uint8_t mute;                      // 0 = unmuted, 1 = muted
    int16_t sfxTuneCents;              // SFX: pitch offset from native, cents
                                       // (±4800).  C-4 plays the file at native
                                       // rate + this; other notes relative in
                                       // semitones.  0 (and all pre-existing
                                       // songs — this was _pad) = native.
    char    name[INSTRUMENT_NAME_LEN]; // display name (11 chars + null)
};
// sizeof(ColumnSettings) = 20

// The song's organ patch — the full state of the organ page, stored once per
// song (one organ per song; every ORGAN column plays this patch).  For the
// SYNTH voice, bars + sliders hold its 14 settings instead (OrganSynth.h,
// which also maps `voice` numbers).  flags bit0
// set = patch present; songs saved before v20 read as absent and the synth
// keeps its current settings.  Slider meaning depends on the voice (they map
// to the synth's s_param in order).
#define ORGAN_PATCH_BARS    9
#define ORGAN_PATCH_SLIDERS 5
#define ORGAN_PATCH_DRUMS   8   // v21: more drum-machine settings (OrganSynth.h)
struct OrganPatch {
    uint8_t flags;                        // bit0 = present
    uint8_t voice;                        // 0..3 = synth types, 4+k = procedural sound k
    uint8_t bars[ORGAN_PATCH_BARS];       // drawbar registration 0..8
    uint8_t sliders[ORGAN_PATCH_SLIDERS]; // voice/sound sliders 0..8
    uint8_t vibChorus;                    // 0=off, 1-3 V1-3, 4-6 C1-3
    uint8_t leslie;                       // 0=stop, 1=slow, 2=fast
    uint8_t drive;                        // 0=off, 1=on
    uint8_t reverb;                       // 0=off, 1=room, 2=hall (was _pad, so
                                          // pre-reverb v20 songs read as OFF)
    uint8_t drums[ORGAN_PATCH_DRUMS];     // a drum machine's 15th.. settings, 4 = as built
};
// sizeof(OrganPatch) = 28

struct Pattern {
    uint16_t       noteHead;       // index into Song::notePool of first note (NOTE_NULL = empty)
    uint8_t        length;         // active row count: 16, 24, 32, 48, or 64
    uint8_t        referenceNote;  // semitone (0–11) that maps to zero transposition
    InputNoteEntry inputNotes[12]; // one entry per pitch class
    char           name[16];       // display name shown on tracker main page
    uint8_t        keyChangeMode;  // KeyChangeMode: 0=SAME_POS, 1=TOP
    uint8_t        blockEndNav;    // xxyyyyyy: 00=loop, 01=fwd y, 10=back y, 11=abs y
    uint8_t        _padOld[2];     // reserved, write as 0
};

struct Song {
    NoteNode   notePool[MAX_SONG_NOTES]; // sparse note storage shared across all patterns
    uint16_t   noteFreeHead;             // head of free list (NOTE_NULL = pool exhausted)
    Pattern    patterns[MAX_PATTERNS];
    ColumnSettings columns[MAX_COLUMNS]; // per-song column MIDI output config (shared by all patterns)
    uint8_t    numPatterns;
    uint8_t    startPattern;       // which block the engine begins on (performer navigates from here)
    uint16_t   bpm;                // starting BPM (updated live by performer sync)
    uint16_t   minBPM;             // derived tempo clamped to this floor (fumble protection)
    uint16_t   maxBPM;             // derived tempo clamped to this ceiling
    uint8_t    speed;              // ticks per row (classic: 6)
    char       name[32];
    uint8_t    midiInChannel;      // 0=ANY, 1–16
    uint8_t    midiInNoteMin;      // lowest accepted MIDI note, 0–127
    uint8_t    midiInNoteMax;      // highest accepted MIDI note, 0–127
    uint8_t    performerMask;      // bits 0-3: MIDI channels 1-4 driven by performer keyboard
    uint16_t   transposeChMask;    // bit n = MIDI channel (n+1) follows performer transpose; default 0xFDFF (all except ch 10)
    PerfPadConfig perfPads[PERF_PAD_COUNT];  // performance mode pad config
    OrganPatch organ;              // one-organ-per-song patch (v20+; flags=0 in older songs)
    uint8_t    flags;              // SONG_FLAG_* bits + the forward channel (was
                                   // _songPad, always 0 in older songs → reads as
                                   // all-off; no format bump).  LAST tail byte: a
                                   // new field needs a real SONG_FILE_VERSION bump.
};

// Song::flags bits.
#define SONG_FLAG_MIDI_CLOCK 0x01  // emit 24-PPQN MIDI clock (+ Start/Stop) while playing
// Bits 1-5: MIDI-in notes outside midiInNoteMin..Max are forwarded to MIDI out
// on this channel (1-16; 0 = OFF), e.g. to play another synth from the keys
// the sequencer doesn't use.  Bits 6-7 are free.
#define SONG_FWD_CH_SHIFT    1
#define SONG_FWD_CH_MASK     0x3E
static inline uint8_t songFwdChannel(const Song& s) {
    uint8_t ch = (uint8_t)((s.flags & SONG_FWD_CH_MASK) >> SONG_FWD_CH_SHIFT);
    return ch <= 16 ? ch : 0;
}
static inline void songSetFwdChannel(Song& s, uint8_t ch) {
    if (ch > 16) ch = 0;
    s.flags = (uint8_t)((s.flags & ~SONG_FWD_CH_MASK) | (ch << SONG_FWD_CH_SHIFT));
}

// ── Helper functions ──────────────────────────────────────────────────────────

// Writes 3-char note string + null terminator into buf (needs 4 bytes).
// e.g. "C-4", "C#3", "---"
void noteToString(uint8_t note, char* buf);

// Writes 2-char velocity string + null terminator (needs 3 bytes).
// 0x80+ → "--", 0–127 → hex e.g. "5F"
void velToString(uint8_t velocity, char* buf);

// Writes 4-char effect string + null terminator (needs 5 bytes).
// e.g. "0D02", "----"
void effectToString5(uint8_t effect, uint8_t param, char* buf);

// Writes 4-char col-0 metadata string + null terminator (needs 5 bytes).
// Shows the col-0 cue effect: "WAIT", "WAT1", "WAT2", "SYNC" or "AVRG".  Any
// other cell holding a real note reads "PASA" (EFFECT_PASA) or "PASS"; an
// empty or NOTE_OFF cell reads "    ".
void col0MetaToString(const Note& n, char* buf);

// Pack semitone (0=C … 11=B) and octave (0–7) into a note value.
inline uint8_t makeNote(uint8_t semitone, uint8_t octave) {
    return (octave * 12) + semitone + 1;
}

// ── Undo buffer ───────────────────────────────────────────────────────────────

// Stores the state of one cell before the last committed edit.
struct UndoEntry {
    bool    valid;
    uint8_t patternIdx;
    uint8_t row;
    uint8_t column;
    Note    before;   // note value that was there before the edit
};

// ── Compact file note (7 bytes) ──────────────────────────────────────────
// Used for on-disk storage only. Notes are serialized in pattern order,
// then (row,col) order within each pattern.

struct SerializedNote {
    uint8_t pattern;
    uint8_t row;
    uint8_t col;
    uint8_t note;
    uint8_t velocity;    // 0x80 = default, 0–127 = explicit
    uint8_t effect;
    uint8_t param;
};

// .mgt file layout (v21 compact — the current SONG_FILE_VERSION):
//   [ SongFileHeader              ]  (8 bytes)
//   [ Pattern x MAX_PATTERNS      ]  (72 x 50 = 3600 bytes; noteHead ignored on load)
//   [ ColumnSettings x MAX_COLUMNS ] (20 x 21 = 420 bytes; per-song column config)
//   [ Song tail                   ]  (182 bytes: numPatterns ... flags, plus the struct's
//                                     trailing alignment byte — written as
//                                     sizeof(Song) - offsetof(Song, numPatterns))
//   [ uint16_t noteCount          ]  (2 bytes)
//   [ SerializedNote x noteCount  ]  (7 bytes each)
//
// Small songs = small files.  MAX_SONG_NOTES can change without a format bump.
// Wire transfer (the MagiLink song push / save streams) uses the raw Song
// struct, not this layout.  Only the current version loads: the readers for
// older versions were removed (see SongMigration.h).  After a bump, existing
// files are refused until re-saved — ask the owner whether a one-off
// conversion is wanted.
// Bump SONG_FILE_VERSION whenever Pattern or Song tail layout changes,
// or when MAX_COLUMNS changes (it sizes Song::columns).

#define SONG_FILE_MAGIC   0x4D414754UL   // "MAGT" as uint32
#define SONG_FILE_VERSION 21   // v20: OrganPatch added to the Song tail; v21: OrganPatch.drums

struct SongFileHeader {
    uint32_t magic;    // must equal SONG_FILE_MAGIC
    uint8_t  version;  // SONG_FILE_VERSION when written; any other value is
                       // refused on load (songReadAnyVersion)
    uint8_t  _pad[3];  // reserved, write as 0
};

// ── Default song factory ──────────────────────────────────────────────────────

// Fills *song with safe defaults: an empty note pool and one empty 16-row
// pattern (no demo notes).
void initSong(Song* song);
// The name NEW gives a song.  It has no file until SAVE AS names one.
#define SONG_UNTITLED_NAME "Untitled"
