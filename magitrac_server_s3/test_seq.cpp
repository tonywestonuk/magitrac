// Unit tests for the sequencer: WAIT/SYNC performer-snap logic, live note
// edits (sequencerApplyNoteSet) against the play cursor, and MIDI-out checks
// via the mock UART capture.
//
// Run from Terminal — NOT through the Arduino IDE:
//   cd /Users/tonyweston/magitrac/magitrac_server_s3
//   g++ -std=c++11 -Wno-format -DUNIT_TEST -I test_mocks -I . \
//       -I ../magitrac_lib/src test_seq.cpp -o test_seq && ./test_seq
//
// The #ifndef ARDUINO guard below makes this file a no-op when the Arduino IDE
// accidentally tries to compile it as part of the sketch.
#ifndef ARDUINO

// ── Mock runtime (must come before any Arduino header) ────────────────────────
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <assert.h>

static uint32_t _mockMs = 0;

#include "test_mocks/Arduino.h"
HardwareSerial Serial;
HardwareSerial midi;

// Sketch-side functions that midi_player.cpp references but the test doesn't
// exercise — stub them out so the link succeeds.
static bool gDebugLog = false;   // a test can turn the server's log on
void debugPrintf(const char* fmt, ...) {
    if (!gDebugLog) return;
    va_list ap; va_start(ap, fmt); printf("      "); vprintf(fmt, ap); va_end(ap);
}
// Sample player stub.  By default nothing is cached and the manifest is empty
// (as before: SFX plays go nowhere).  A test sets _mockRamCached to make RAM
// plays succeed and be recorded, _mockHaveFiles to make every sample id
// resolve to a file (so uncached plays reach the stream), and _mockTrim to
// give one sample metadata.
static int  _mockStreamPlays = 0, _mockStreamStops = 0, _mockStopAlls = 0;
static bool _mockHaveFiles   = false;
static float _mockStreamPitch = 0;
void samplePlayerPlay(const char* /*path*/, float pitch, uint8_t /*vol*/,
                      uint32_t /*startFrame*/, uint32_t /*endFrame*/, bool /*loop*/, float /*level*/) {
    _mockStreamPlays++; _mockStreamPitch = pitch;
}
void samplePlayerStop()       { _mockStopAlls++; }
void samplePlayerStopStream() { _mockStreamStops++; }
static bool    _mockRamCached   = false;
static int     _mockRamPlays    = 0;
static int     _mockVoiceStops  = 0;
static uint8_t _mockRamId       = 0;
static uint8_t _mockRamVol      = 0;
static float   _mockRamPitch    = 0;
int  samplePlayRam(uint8_t id, float pitch, uint8_t vol) {
    if (!_mockRamCached) return -1;
    _mockRamId = id; _mockRamPitch = pitch; _mockRamVol = vol;
    return ++_mockRamPlays;                  // a distinct voice handle each time
}
void sampleStopVoice(int /*voice*/) { _mockVoiceStops++; }
static bool    _mockSamplesBusy = false;   // the sample player still sounding
bool samplePlayerIsPlaying()  { return false; }
bool sampleRamVoicesActive()  { return _mockSamplesBusy; }
bool sampleRecKeysNote(uint8_t, uint8_t) { return false; }   // no ADD SAMPLE review up
const char* sampleManifestNameFor(uint8_t /*id*/) { return _mockHaveFiles ? "x.wav" : nullptr; }
#include "SampleManifest.h"   // SampleTrim type for the stub below
static SampleTrim _mockTrim = {};            // id 0 = no metadata for anything
const SampleTrim* sampleTrimFor(uint8_t id) {
    return (_mockTrim.id && _mockTrim.id == id) ? &_mockTrim : nullptr;
}
float sampleLevelFor(uint8_t) { return 1.0f; }
void pixelpostSetTouchpad(uint8_t, uint8_t, bool) {}
void pixelpostSetSlider(uint8_t) {}
void pixelpostSetEffect(uint8_t) {}
bool pixelpostManualActive() { return false; }

// Organ synth stubs (drawbar_organ.cpp is hardware-bound).  Only the active
// flag is modelled — it starts "inactive" and follows organSetActive(), so the
// sequencer's grab / release of the organ can be observed.
static bool _mockOrganActive   = false;
static int  _mockOrganOffCalls = 0;     // active → inactive transitions
bool organActive() { return _mockOrganActive; }
void organSetActive(bool on) {
    if (!on && _mockOrganActive) _mockOrganOffCalls++;
    _mockOrganActive = on;
}
static int     _mockOrganOnCount = 0;     // organ note-ons, and the pan of the last
static uint8_t _mockOrganLastPan = 0;
void organNoteOn(uint8_t, uint8_t, uint8_t pan) { _mockOrganOnCount++; _mockOrganLastPan = pan; }
void organNoteOff(uint8_t) {}
void organSetSustain(bool) {}
int  organGetType() { return 0; }
void organSetType(int) {}
int  organGetProcSound() { return 0; }
void organSetProcSound(int) {}
int  organGetDrawbar(int) { return 0; }
void organSetDrawbar(int, int) {}
int  organGetParam(int) { return 0; }
void organSetParam(int, int) {}
int  organGetVibChorus() { return 0; }
void organSetVibChorus(int) {}
int  organGetLeslie() { return 0; }
void organSetLeslie(int) {}
int  organGetDrive() { return 0; }
void organSetDrive(int) {}
int  organGetReverb() { return 0; }
void organSetReverb(int) {}
int  organGetSynthParam(int) { return 0; }
int  organGetDrumParam(int) { return 0; }
void organSetDrumParam(int, int) {}
void organSetSynthParam(int, int) {}

// ── External state required by midi_player.cpp ───────────────────────────────
#include "TrackerData.h"

static uint8_t _srvBufStore[sizeof(SongFileHeader) + sizeof(Song)];
uint8_t*  srvActiveBuf    = _srvBufStore;   // firmware: PSRAM pointer
bool      srvHasActive    = true;

// ── Pull in the implementation under test ────────────────────────────────────
// The server has no TrackerData.cpp — midi_player.cpp only needs the .h types.
#include "NoteGrid.cpp"
#include "midi_player.cpp"
#include "SongMigration.h"

// Time.  With gMidiUsPerByte set, every MIDI byte sent takes that long, as on
// the DIN cable (31250 baud: 320 us a byte).
static uint32_t gMidiUsPerByte = 0;
static uint64_t gMidiCostFrom  = 0;
uint32_t millis() {
    return _mockMs + (gMidiUsPerByte ? (uint32_t)((_mockUartTxTotal - gMidiCostFrom) * gMidiUsPerByte / 1000) : 0);
}
static void midiCost(uint32_t usPerByte) {
    _mockMs = millis();                      // fold the time spent so far into the clock
    gMidiUsPerByte = usPerByte;
    gMidiCostFrom  = _mockUartTxTotal;
}

// ── Test infrastructure ───────────────────────────────────────────────────────
static int gPassed = 0, gFailed = 0;
static uint8_t gLastCallbackRow = 0xFF;

static void rowCallback(uint8_t /*pattern*/, uint8_t row) { gLastCallbackRow = row; }

#define CHECK(cond, msg) \
    do { if (cond) { printf("  PASS  %s\n", msg); gPassed++; } \
         else      { printf("  FAIL  %s  (line %d)\n", msg, __LINE__); gFailed++; } \
    } while(0)

// Rows-per-ms at bpm=120, speed=6:  6 * 2500 / 120 = 125 ms/row
static const uint32_t ROW_MS = 125;

// ── Song builder helpers ──────────────────────────────────────────────────────
static void initPool(Song* song) {
    for (uint16_t i = 0; i < MAX_SONG_NOTES - 1; i++)
        song->notePool[i].next = (uint16_t)(i + 1);
    song->notePool[MAX_SONG_NOTES - 1].next = NOTE_NULL;
    song->noteFreeHead = 0;
    for (int i = 0; i < MAX_PATTERNS; i++)
        song->patterns[i].noteHead = NOTE_NULL;
}

// 8-row pattern with C-4 WAIT on even rows (0,2,4,6).
// setTranspose=false → KEEP (only exact pitch resolves WAIT — good for isolation tests)
// setTranspose=true  → SET  (each pitch sets transpose to its own index — demo style)
static void buildWaitPattern(bool setTranspose) {
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));

    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic   = SONG_FILE_MAGIC;
    hdr->version = SONG_FILE_VERSION;

    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm          = 120;
    song->minBPM       = 60;
    song->maxBPM       = 240;
    song->speed        = 6;
    song->numPatterns  = 1;
    song->startPattern = 0;

    initPool(song);

    Pattern& p = song->patterns[0];
    p.length = 8;

    // C-4 WAIT on rows 0, 2, 4, 6
    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    for (int r = 0; r < 8; r += 2) {
        Note n = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
        grid.set((uint8_t)r, INPUT_COLUMN, n);
    }

    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode = BlockSwitch::STAY;
        if (setTranspose) {
            p.inputNotes[i].transposeAction = TransposeAction::CUSTOM;
            p.inputNotes[i].transposeValue  = (int8_t)i;
        } else {
            p.inputNotes[i].transposeAction = TransposeAction::KEEP;
            p.inputNotes[i].transposeValue  = 0;
        }
    }
}

// Tick the sequencer forward one row-period from the current mock time.
static void tickNextRow() { _mockMs += ROW_MS + 1; sequencerTick(); }

// ── Tests ─────────────────────────────────────────────────────────────────────

// Waiting at row 0 — C resolves only row 0, advances to row 1 (not row 2/4/6)
static void test_wait_resolves_current_row_only() {
    printf("\ntest_wait_resolves_current_row_only\n");
    buildWaitPattern(false);
    _mockMs = 0; gLastCallbackRow = 0xFF;
    seqSetRowCallback(rowCallback);
    sequencerStart();

    sequencerTick();                                // row 0 has WAIT → halt
    CHECK(_test_isWaiting(),      "halts at row 0 WAIT");
    CHECK(_test_getRow() == 0,    "halted row is 0");

    _mockMs += 100;
    _test_onPerformerNote(60);                      // C4, pitch class 0
    CHECK(!_test_isWaiting(),     "WAIT resolved");
    CHECK(_test_getRow() == 1,    "advanced to row 1 (NOT 2, 4, or 6)");
    CHECK(gLastCallbackRow == 1,  "row callback fired for row 1");
}

// After resolving row 0, sequencer naturally hits row 2 WAIT.
// Performer resolves row 2 → advances to row 3 (NOT row 4 or 6).
static void test_sequential_waits_not_skipped() {
    printf("\ntest_sequential_waits_not_skipped\n");
    buildWaitPattern(false);
    _mockMs = 0;
    sequencerStart();

    // Resolve row 0 WAIT
    sequencerTick();
    _mockMs += 100;
    _test_onPerformerNote(60);                      // → seqRow=1
    CHECK(_test_getRow() == 1, "at row 1 after resolving row 0");

    // Advance through row 1 (no WAIT)
    tickNextRow();
    CHECK(!_test_isWaiting(),  "row 1 plays normally");

    // Row 2 has WAIT — sequencer halts
    tickNextRow();
    CHECK(_test_isWaiting(),   "halts at row 2 WAIT");
    CHECK(_test_getRow() == 2, "halted at row 2 (not skipped to 4 or 6)");

    // Resolve row 2 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);
    CHECK(!_test_isWaiting(),  "row 2 WAIT resolved");
    CHECK(_test_getRow() == 3, "advanced to row 3 (NOT 4 or 6)");
}

// Key change in a TOP block right after a cue at row 0 (seen live
// 2026-11-20): F jumped to the top, then snapped on to the WAIT at row 2
// instead of playing row 0.
static void test_key_change_after_row0_cue_plays_row0() {
    printf("\ntest_key_change_after_row0_cue_plays_row0\n");
    buildWaitPattern(true);                        // transpose follows the key
    ((Song*)(srvActiveBuf + sizeof(SongFileHeader)))->patterns[0].keyChangeMode = (uint8_t)KeyChangeMode::TOP;
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                               // halt at row 0
    _mockMs += 100;
    _test_onPerformerNote(60);                     // C plays row 0 → row 1
    tickNextRow();                                 // row 1
    tickNextRow();                                 // halt at row 2
    CHECK(_test_isWaiting() && _test_getRow() == 2, "waiting at row 2");
    _mockMs += 100;
    _test_onPerformerNote(65);                     // F: key change → top
    CHECK(_test_getRow() == 1,                     "F played row 0 (now at row 1), not row 2");
}

// Wrong pitch (D) does not resolve a C-4 WAIT when transpose is KEEP.
static void test_wrong_pitch_does_not_resolve_wait() {
    printf("\ntest_wrong_pitch_does_not_resolve_wait\n");
    buildWaitPattern(false);    // KEEP transpose — D cannot match C-4 WAIT
    _mockMs = 0;
    sequencerStart();
    sequencerTick();            // halt at row 0

    _mockMs += 100;
    _test_onPerformerNote(62);  // D4, pitch class 2
    CHECK(_test_isWaiting(),   "WAIT still active after wrong pitch");
    CHECK(_test_getRow() == 0, "row unchanged");
}

// SYNC semantics (Option C, 2026-06-04):
//   Rule 1 (on-row late): playhead is currently on the SYNC row (the tick has
//     just played it; nn.row + 1 == seqRow).  A matching performer note resets
//     the row-timer to (now + rowMs), extending the row by however long was
//     left of it.  No snap, no BPM update.
//   Rule 2 (one row before): playhead is on the row right before the SYNC
//     (nn.row == seqRow).  A matching performer note snaps forward to the SYNC
//     row immediately.  No BPM update.
//   Out of proximity: SYNC is ignored.  The walk continues so a later WAIT or
//   PASS can still match.
// WAIT semantics are unchanged.
static void buildSyncAtRow2Pattern() {
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic   = SONG_FILE_MAGIC;
    hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 1;

    initPool(song);

    Pattern& p = song->patterns[0];
    p.length = 8;

    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    // Row 0: C-4 WAIT (must resolve via seqWaiting path only)
    Note waitNote = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
    grid.set(0, INPUT_COLUMN, waitNote);
    // Row 2: C-4 SYNC (forward-snappable while running)
    Note syncNote = { makeNote(0, 4), 0, EFFECT_SYNC, 0 };
    grid.set(2, INPUT_COLUMN, syncNote);

    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode      = BlockSwitch::STAY;
        p.inputNotes[i].transposeAction = TransposeAction::KEEP;
    }
}

// Rule 2: playhead is on the row right before a SYNC (seqRow == SYNC row),
// performer plays a matching note → snap forward to the SYNC row.  BPM does
// not get updated by this snap (tempo stays where it was).
static void test_sync_rule2_snap_one_row_before() {
    printf("\ntest_sync_rule2_snap_one_row_before\n");
    buildSyncAtRow2Pattern();
    _mockMs = 0;
    sequencerStart();

    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve row 0 → seqRow=1
    CHECK(_test_getRow() == 1, "row 1 after WAIT-0 resolve");

    tickNextRow();                         // play row 1 → seqRow=2 (one before SYNC)
    CHECK(_test_getRow() == 2, "seqRow=2 (playhead on the row before SYNC)");

    _mockMs += 10;
    _test_onPerformerNote(60);             // Rule 2 — snap forward to SYNC row 2
    CHECK(!_test_isWaiting(),  "not waiting after Rule 2 snap");
    CHECK(_test_getRow() == 3, "snapped to row 2, advanced to row 3");
}

// Rule 1: tick has just played a SYNC row (playhead is "on" the SYNC row;
// seqRow == SYNC row + 1).  A matching performer note resets the row timer
// to now + rowMs, extending the current row.  Position, abs row, and BPM
// must all stay where they were.
static void test_sync_rule1_extends_row() {
    printf("\ntest_sync_rule1_extends_row\n");
    buildSyncAtRow2Pattern();
    _mockMs = 0;
    sequencerStart();

    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve → seqRow=1
    tickNextRow();                         // play row 1 → seqRow=2
    tickNextRow();                         // play SYNC row 2 → seqRow=3
    CHECK(_test_getRow() == 3, "tick walked past SYNC to seqRow=3");

    uint32_t nextRowBefore = _test_getNextRowMs();
    uint32_t absBefore     = _test_getAbsRow();
    uint16_t bpmBefore     = _test_getBPM();

    _mockMs += 10;
    _test_onPerformerNote(60);             // late hit on the SYNC row → Rule 1

    CHECK(_test_getRow()      == 3,                "playhead unchanged (no snap)");
    CHECK(_test_getAbsRow()   == absBefore,        "absRow unchanged (no row played)");
    CHECK(_test_getBPM()      == bpmBefore,        "BPM unchanged");
    CHECK(_test_getNextRowMs() == _mockMs + ROW_MS, "next row tick reset to now + rowMs");
    CHECK(_test_getNextRowMs() > nextRowBefore,    "row extended (next tick pushed forward)");
}

// Rule 2 must NOT update BPM.  Without the skip, a snap arriving 10 ms after
// the SYNC row was tick-played would derive a very different BPM.
static void test_sync_rule2_does_not_update_bpm() {
    printf("\ntest_sync_rule2_does_not_update_bpm\n");
    buildSyncAtRow2Pattern();
    _mockMs = 0;
    sequencerStart();

    sequencerTick();
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve WAIT-0 (seqHaveLastSnap=true now)
    uint16_t bpmBefore = _test_getBPM();
    CHECK(bpmBefore == 120, "BPM at song default after first snap");

    tickNextRow();                         // play row 1 → seqRow=2
    _mockMs += 10;
    _test_onPerformerNote(60);             // Rule 2 snap
    CHECK(_test_getRow()  == 3,           "Rule 2 snap advanced to row 3");
    CHECK(_test_getBPM()  == bpmBefore,   "BPM unchanged by SYNC snap (Option C)");
}

// Performer plays while playhead is 2+ rows before the SYNC — outside the
// proximity window.  Under Option C the SYNC is ignored, the note doesn't
// cause a snap, and the playhead is unaffected.
static void test_sync_far_ahead_ignored() {
    printf("\ntest_sync_far_ahead_ignored\n");
    buildSyncAtRow2Pattern();
    _mockMs = 0;
    sequencerStart();

    sequencerTick();
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve WAIT-0 → seqRow=1
    CHECK(_test_getRow() == 1, "row 1 after WAIT-0 resolve");

    // Playhead on row 0 (seqRow=1), SYNC at row 2 — 2 rows away.  Ignored.
    uint32_t absBefore = _test_getAbsRow();
    _mockMs += ROW_MS;                     // past cooldown but still seqRow=1
    _test_onPerformerNote(60);
    CHECK(_test_getRow()    == 1,          "playhead unchanged (far SYNC ignored)");
    CHECK(_test_getAbsRow() == absBefore,  "no snap fired");
}

// Key pressed during row 1 (while running), next col-0 is a WAIT at row 2.
// Expected: snap to row 2 immediately, play it, advance to row 3 WITHOUT halting.
// The WAIT is pre-resolved — the performer answered before the clock arrived.
static void test_preresolve_wait_while_running() {
    printf("\ntest_preresolve_wait_while_running\n");
    buildWaitPattern(false);   // WAITs on rows 0,2,4,6
    _mockMs = 0;
    sequencerStart();

    // Resolve row 0 WAIT → seqRow=1, running
    sequencerTick();
    _mockMs += 100;
    _test_onPerformerNote(60);
    CHECK(_test_getRow() == 1,  "at row 1 after resolving row 0 WAIT");

    // Tick fires for row 1 (past cooldown)
    tickNextRow();
    CHECK(!_test_isWaiting(),   "row 1 plays normally, not waiting");
    CHECK(_test_getRow() == 2,  "tick advanced to row 2");

    // Before the clock fires again, performer plays C — row 2 is a WAIT, pre-resolve it
    _mockMs += 10;
    _test_onPerformerNote(60);
    CHECK(!_test_isWaiting(),   "WAIT at row 2 pre-resolved, not halting");
    CHECK(_test_getRow() == 3,  "snapped to row 2 and advanced to row 3");

    // Clock continues — row 3 should play normally (no WAIT), no halt
    tickNextRow();
    CHECK(!_test_isWaiting(),   "row 3 plays normally after pre-resolve");
}

// Fumble / chord: any number of notes within one row-duration of a snap must not
// trigger further snaps. Simulates the performer landing on several keys at once.
static void test_fumble_double_note_ignored() {
    printf("\ntest_fumble_double_note_ignored\n");
    buildWaitPattern(false);
    _mockMs = 0;
    sequencerStart();
    sequencerTick();            // halt at row 0

    _mockMs += 100;
    _test_onPerformerNote(60);  // C → resolves WAIT, seqRow=1, cooldown active
    CHECK(_test_getRow() == 1, "first note snaps to row 1");

    // Simulate several more notes arriving within cooldown (chord / fumble)
    _mockMs += 5;  _test_onPerformerNote(64);  // E
    _mockMs += 5;  _test_onPerformerNote(67);  // G
    _mockMs += 5;  _test_onPerformerNote(60);  // C again
    _mockMs += 5;  _test_onPerformerNote(62);  // D
    CHECK(_test_getRow() == 1, "all chord notes ignored during cooldown");

    _mockMs += 200;             // cooldown expired (ROW_MS = 125ms)
    sequencerTick();            // let sequencer naturally advance through row 1
    // Row 1 has no WAIT, so tick advances to row 2, which has WAIT → halt
    tickNextRow();
    CHECK(_test_isWaiting(),   "sequencer halts at row 2 WAIT after cooldown expires");
    CHECK(_test_getRow() == 2, "at row 2, not skipped by the fumbled note");
}

// Pattern for the "passed SYNC" cases:
//   row 0: WAIT C-4   (so we can start by resolving it)
//   row 2: SYNC <pitch>   (will be naturally walked past — no performer match)
//   row 5: WAIT C-4   (the cue a later C should still be able to reach)
// 8-row pattern, KEEP transpose.
static void buildPassedSyncPattern(uint8_t syncPitchTracker) {
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic   = SONG_FILE_MAGIC;
    hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 1;

    initPool(song);

    Pattern& p = song->patterns[0];
    p.length = 8;

    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    Note wait0  = { makeNote(0, 4),              0, EFFECT_WAIT, 0 };
    Note sync2  = { syncPitchTracker,            0, EFFECT_SYNC, 0 };
    Note wait5  = { makeNote(0, 4),              0, EFFECT_WAIT, 0 };
    grid.set(0, INPUT_COLUMN, wait0);
    grid.set(2, INPUT_COLUMN, sync2);
    grid.set(5, INPUT_COLUMN, wait5);

    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode      = BlockSwitch::STAY;
        p.inputNotes[i].transposeAction = TransposeAction::KEEP;
    }
}

// After the playhead naturally walks past a SYNC (performer didn't play in time),
// a later performer note must NOT pull the playhead backwards to that SYNC.
// SYNC is forward-only — cannot slow the track down.
static void test_passed_sync_does_not_snap_backward() {
    printf("\ntest_passed_sync_does_not_snap_backward\n");
    // Only row 0 WAIT + row 2 SYNC, both C-4.  No later cue.
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic = SONG_FILE_MAGIC; hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 1;
    initPool(song);
    Pattern& p = song->patterns[0];
    p.length = 8;
    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    Note wait0 = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
    Note sync2 = { makeNote(0, 4), 0, EFFECT_SYNC, 0 };
    grid.set(0, INPUT_COLUMN, wait0);
    grid.set(2, INPUT_COLUMN, sync2);
    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode      = BlockSwitch::STAY;
        p.inputNotes[i].transposeAction = TransposeAction::KEEP;
    }

    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve → seqRow=1
    CHECK(_test_getRow() == 1, "row 1 after resolving row 0 WAIT");

    tickNextRow();                         // row 1 plays → seqRow=2
    CHECK(_test_getRow() == 2, "tick advanced to row 2 (SYNC)");
    tickNextRow();                         // row 2 SYNC plays (no perf note) → seqRow=3
    CHECK(_test_getRow() == 3, "tick walked past SYNC to row 3");

    // Snapshot — a snap (correct or buggy) would increment absRow and set
    // seqLastSnapRow.  Performer now plays C: with the guard in place this
    // must do nothing (no later cue exists).
    uint32_t absBefore = _test_getAbsRow();
    _mockMs += ROW_MS;                     // past cooldown
    _test_onPerformerNote(60);
    CHECK(_test_getAbsRow() == absBefore,         "no snap occurred (absRow unchanged)");
    CHECK(_test_getLastSnapRow() != 2,            "did not record a backward snap to row 2");
    CHECK(_test_getRow() == 3,                    "playhead still at row 3");
}

// After the playhead naturally walks past a SYNC whose pitch the performer
// never matched, a later matching note must still be able to reach a WAIT
// further down the pattern (the passed SYNC must not block forward search).
static void test_passed_sync_does_not_block_later_wait() {
    printf("\ntest_passed_sync_does_not_block_later_wait\n");
    // Row 0 WAIT C-4, row 2 SYNC E-4 (different pitch class), row 5 WAIT C-4.
    buildPassedSyncPattern(makeNote(4, 4));   // E-4 SYNC

    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // C → resolve row 0 → seqRow=1
    CHECK(_test_getRow() == 1, "row 1 after resolving row 0 WAIT");

    // Tick through rows 1, 2 (SYNC E-4 — no E played, so just plays through), 3
    tickNextRow();                         // → row 2
    tickNextRow();                         // SYNC row plays → row 3
    CHECK(_test_getRow() == 3, "tick walked past E-4 SYNC to row 3");

    // Performer plays C: the SYNC at row 2 (now passed) must not break the walk.
    // The walk should reach the WAIT C-4 at row 5 and snap there.
    _mockMs += ROW_MS;                     // past cooldown
    _test_onPerformerNote(60);
    CHECK(_test_getLastSnapRow() == 5,    "snapped forward to the WAIT at row 5");
    CHECK(_test_getRow() == 6,            "advanced to row 6 after snapping to row 5");
}

// ── PASS (noise-marker) tests ────────────────────────────────────────────────
//
// A PASS marker is a col-0 note with no effect (neither WAIT nor SYNC).  It
// absorbs a matching performer note while the playhead is at or before the
// PASS row, so that note doesn't snap forward to a later WAIT.  Once consumed,
// the marker is skipped by subsequent walks (a second matching note can still
// reach the WAIT).  And once the playhead has walked past the marker, it no
// longer absorbs anything.

// Pattern: row 0 WAIT C-4, row 3 PASS C-4, row 5 WAIT C-4.  Used by tests where
// the PASS sits AHEAD of the playhead.
static void buildPassAheadPattern() {
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic = SONG_FILE_MAGIC; hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 1;
    initPool(song);
    Pattern& p = song->patterns[0];
    p.length = 8;
    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    Note wait0 = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
    Note pass3 = { makeNote(0, 4), 0, /*effect=*/0, 0 };  // PASS = no effect
    Note wait5 = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
    grid.set(0, INPUT_COLUMN, wait0);
    grid.set(3, INPUT_COLUMN, pass3);
    grid.set(5, INPUT_COLUMN, wait5);
    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode      = BlockSwitch::STAY;
        p.inputNotes[i].transposeAction = TransposeAction::KEEP;
    }
}

// PASS ahead of playhead absorbs the performer note — no snap to the later WAIT.
static void test_pass_swallows_matching_note() {
    printf("\ntest_pass_swallows_matching_note\n");
    buildPassAheadPattern();
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve row 0 → seqRow=1
    CHECK(_test_getRow() == 1, "row 1 after resolving row 0 WAIT");

    // Performer plays C again while playhead is at row 1.  PASS at row 3 (>= 1)
    // must absorb the note — no snap to the WAIT at row 5.
    uint32_t absBefore = _test_getAbsRow();
    _mockMs += ROW_MS;                     // past cooldown
    _test_onPerformerNote(60);
    CHECK(_test_getAbsRow() == absBefore,         "no snap occurred (absRow unchanged)");
    CHECK(_test_getLastSnapRow() == 0,            "still anchored to the row-0 snap");
    CHECK(_test_getRow() == 1,                    "playhead still at row 1");
}

// After the PASS has consumed one matching note, a second matching note must
// still be able to reach the WAIT past it — the consumed marker is skipped on
// subsequent walks.
static void test_consumed_pass_lets_next_note_reach_wait() {
    printf("\ntest_consumed_pass_lets_next_note_reach_wait\n");
    buildPassAheadPattern();
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve row 0 → seqRow=1

    _mockMs += ROW_MS;                     // past cooldown
    _test_onPerformerNote(60);             // C consumed by PASS at row 3
    CHECK(_test_getRow() == 1,            "first C swallowed by PASS — playhead unchanged");

    _mockMs += ROW_MS;                     // past cooldown again
    _test_onPerformerNote(60);             // second C should reach WAIT at row 5
    CHECK(_test_getLastSnapRow() == 5,    "second C snapped forward to WAIT at row 5");
    CHECK(_test_getRow() == 6,            "advanced to row 6 after snapping to row 5");
}

// A PASS the playhead has walked past must not absorb later performer notes —
// the (nn.row >= seqRow) guard.  Without it, a passed-by PASS would silently
// eat notes meant for the later WAIT.
static void test_passed_pass_does_not_consume() {
    printf("\ntest_passed_pass_does_not_consume\n");
    // Pattern: row 0 WAIT C-4, row 2 PASS C-4, row 5 WAIT C-4
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic = SONG_FILE_MAGIC; hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 1;
    initPool(song);
    Pattern& p = song->patterns[0];
    p.length = 8;
    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    Note wait0 = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
    Note pass2 = { makeNote(0, 4), 0, /*effect=*/0, 0 };
    Note wait5 = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
    grid.set(0, INPUT_COLUMN, wait0);
    grid.set(2, INPUT_COLUMN, pass2);
    grid.set(5, INPUT_COLUMN, wait5);
    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode      = BlockSwitch::STAY;
        p.inputNotes[i].transposeAction = TransposeAction::KEEP;
    }

    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve → seqRow=1

    // Tick through row 1 → row 2 (PASS plays through naturally) → row 3
    tickNextRow();
    CHECK(_test_getRow() == 2, "tick advanced to row 2 (PASS row)");
    tickNextRow();
    CHECK(_test_getRow() == 3, "tick walked past PASS to row 3");

    // Performer plays C: the passed PASS at row 2 must NOT absorb it — the
    // walk should reach the WAIT at row 5 and snap.
    _mockMs += ROW_MS;                     // past cooldown
    _test_onPerformerNote(60);
    CHECK(_test_getLastSnapRow() == 5, "snapped forward to WAIT at row 5 (passed PASS did not consume)");
    CHECK(_test_getRow() == 6,         "advanced to row 6");
}

// ── AVRG (running-mean tempo) tests ──────────────────────────────────────────
// AVRG is a col-0 effect that, when the tick plays its row, overrides
// seqCurrentBPM with the mean of the last 4 WAIT-derived BPMs.  Lets a new
// block enter at the same tempo the performer was already at.

static void buildAvrgAtRow0Pattern() {
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic = SONG_FILE_MAGIC; hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 1;
    initPool(song);
    Pattern& p = song->patterns[0];
    p.length = 8;
    NoteGrid grid(song->notePool, &song->noteFreeHead, &p.noteHead);
    Note avrg0 = { NOTE_ANY, 0, EFFECT_AVRG, 0 };
    grid.set(0, INPUT_COLUMN, avrg0);
    for (int i = 0; i < 12; i++) {
        p.inputNotes[i].switchMode      = BlockSwitch::STAY;
        p.inputNotes[i].transposeAction = TransposeAction::KEEP;
    }
}

static void test_avrg_sets_bpm_to_mean_of_recent_4() {
    printf("\ntest_avrg_sets_bpm_to_mean_of_recent_4\n");
    buildAvrgAtRow0Pattern();
    _mockMs = 0;
    sequencerStart();

    _test_pushBpmHistory(150);
    _test_pushBpmHistory(160);
    _test_pushBpmHistory(170);
    _test_pushBpmHistory(180);
    // (150 + 160 + 170 + 180) / 4 = 165

    CHECK(_test_getBPM() == 120, "BPM at song default before AVRG fires");

    sequencerTick();                  // plays row 0 (AVRG)
    CHECK(_test_getBPM() == 165, "AVRG set BPM to mean of last 4 entries");
}

static void test_avrg_handles_partial_history() {
    printf("\ntest_avrg_handles_partial_history\n");
    buildAvrgAtRow0Pattern();
    _mockMs = 0;
    sequencerStart();

    _test_pushBpmHistory(140);
    _test_pushBpmHistory(160);
    // Only 2 entries — mean = 150

    sequencerTick();
    CHECK(_test_getBPM() == 150, "AVRG averages whatever entries are present");
}

static void test_avrg_no_op_when_history_empty() {
    printf("\ntest_avrg_no_op_when_history_empty\n");
    buildAvrgAtRow0Pattern();
    _mockMs = 0;
    sequencerStart();
    // No history entries.

    uint16_t bpmBefore = _test_getBPM();
    sequencerTick();
    CHECK(_test_getBPM() == bpmBefore, "AVRG with empty history is a no-op");
}

static void test_avrg_keeps_only_last_4() {
    printf("\ntest_avrg_keeps_only_last_4\n");
    buildAvrgAtRow0Pattern();
    _mockMs = 0;
    sequencerStart();

    _test_pushBpmHistory(80);           // pushed out of the ring
    _test_pushBpmHistory(100);
    _test_pushBpmHistory(120);
    _test_pushBpmHistory(140);
    _test_pushBpmHistory(160);
    // Ring holds the last 4: {100, 120, 140, 160}; mean = 130

    sequencerTick();
    CHECK(_test_getBPM() == 130, "AVRG uses only the last 4 entries");
}

// With SET transpose, playing D sets seqTranspose=2, which makes C-4 resolve
// (semi 0 + transpose 2 = 2 = D's pitch class). Verifies transpose is always applied.
static void test_transpose_applied_unconditionally() {
    printf("\ntest_transpose_applied_unconditionally\n");
    buildWaitPattern(true);     // SET transpose: each pitch sets seqTranspose=pitchClass
    _mockMs = 0;
    sequencerStart();
    sequencerTick();            // halt at row 0 C-4 WAIT

    _mockMs += 100;
    _test_onPerformerNote(62);  // D4, pitch class 2
                                // → sets seqTranspose=2; WAIT check: (0+2)%12=2 = pitchClass → match
    CHECK(!_test_isWaiting(),  "D resolves C-4 WAIT via transpose SET");
    CHECK(_test_getRow() == 1, "advanced to row 1");
}

// WAIT timeout resets to row 0 and row callback fires.
static void test_wait_timeout_resets_to_top() {
    printf("\ntest_wait_timeout_resets_to_top\n");
    buildWaitPattern(false);
    _mockMs = 0;
    gLastCallbackRow = 0xFF;
    seqSetRowCallback(rowCallback);
    sequencerStart();
    sequencerTick();            // halt at row 0

    _mockMs += 501;             // > 500ms timeout
    sequencerTick();            // timeout fires → seqRow=0, seqWaiting=false, callback
    CHECK(!_test_isWaiting(),      "not waiting after timeout");
    CHECK(_test_getRow() == 0,     "reset to row 0");
    CHECK(gLastCallbackRow == 0,   "row callback fired for row 0");
}

// ── Main ──────────────────────────────────────────────────────────────────────
// The row deadline is compared wrap-safely: a row scheduled just past the
// millis() rollover must neither fire early nor stall.
static void test_row_clock_survives_millis_wrap() {
    printf("\ntest_row_clock_survives_millis_wrap\n");
    buildWaitPattern(false);
    _mockMs = 0xFFFFFFFFu - 150;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // resolve → row 1 due ROW_MS later, past the wrap
    CHECK(_test_getRow() == 1,            "at row 1 after resolving row 0");
    CHECK(_test_getNextRowMs() < _mockMs, "row deadline has wrapped below 'now'");

    sequencerTick();
    CHECK(_test_getRow() == 1,            "row 1 not played early before its wrapped deadline");

    _mockMs += ROW_MS + 1;                 // crosses the rollover
    sequencerTick();
    CHECK(_test_getRow() == 2,            "row 1 played once the wrapped deadline passed");
    sequencerStop();
    _mockMs = 0;
}

// The snap cooldown deadline is compared wrap-safely too: a cooldown whose
// deadline lands just past the millis() rollover must still suppress a fumble.
static void test_snap_cooldown_survives_millis_wrap() {
    printf("\ntest_snap_cooldown_survives_millis_wrap\n");
    buildWaitPattern(false);               // WAITs on rows 0,2,4,6
    _mockMs = 0xFFFFFFFFu - 130;
    sequencerStart();
    sequencerTick();                       // halt at row 0 WAIT
    _mockMs += 100;
    _test_onPerformerNote(60);             // snap; cooldown ends ~62 ms later, past the wrap
    CHECK(_test_getRow() == 1,            "at row 1 after resolving row 0");

    _mockMs += 5;                          // still before the rollover, inside the cooldown
    _test_onPerformerNote(60);             // fumble — would pre-resolve the row 2 WAIT
    CHECK(_test_getRow() == 1,            "fumble inside a wrapped cooldown is ignored");

    _mockMs += 80;                         // across the rollover, cooldown over
    CHECK(_mockMs < 1000,                 "clock has wrapped");
    _test_onPerformerNote(60);
    CHECK(_test_getRow() == 3,            "snap to row 2 allowed once the wrapped cooldown expired");
    sequencerStop();
    _mockMs = 0;
}

// ── MIDI-out capture ─────────────────────────────────────────────────────────
// The mock UART records every byte the sequencer writes.  txReset() must be
// called where the running-status cache is clear (straight after
// sequencerStart()), so the capture begins on a status byte.
static void txReset() { _mockUartTxLen = 0; }

// Count captured channel messages with this status byte and first data byte,
// following running status the way a synth would.
static int txCount(uint8_t status, uint8_t d1) {
    int     count = 0;
    uint8_t rs = 0, have = 0, first = 0;
    for (size_t i = 0; i < _mockUartTxLen; i++) {
        uint8_t b = _mockUartTx[i];
        if (b >= 0xF8) continue;                       // real-time
        if (b & 0x80) { rs = b; have = 0; continue; }
        if (rs < 0x80 || rs >= 0xF0) continue;         // no status / SysEx payload
        int need = ((rs & 0xF0) == 0xC0 || (rs & 0xF0) == 0xD0) ? 1 : 2;
        if (have == 0) first = b;
        if (++have < need) continue;
        have = 0;
        if (rs == status && first == d1) count++;
    }
    return count;
}
static int noteOns(uint8_t ch0, uint8_t midiNote)  { return txCount((uint8_t)(0x90 | ch0), midiNote); }
static int noteOffs(uint8_t ch0, uint8_t midiNote) { return txCount((uint8_t)(0x80 | ch0), midiNote); }

// Two 8-row patterns, no cues.  Col 1 → MIDI ch 1, col 2 → MIDI ch 2.
static Song* buildPlainSong() {
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    hdr->magic = SONG_FILE_MAGIC; hdr->version = SONG_FILE_VERSION;
    Song* song = (Song*)(srvActiveBuf + sizeof(SongFileHeader));
    song->bpm = 120; song->minBPM = 60; song->maxBPM = 240;
    song->speed = 6; song->numPatterns = 2;
    initPool(song);
    for (int p = 0; p < 2; p++) {
        song->patterns[p].length = 8;
        for (int i = 0; i < 12; i++) {
            song->patterns[p].inputNotes[i].switchMode      = BlockSwitch::STAY;
            song->patterns[p].inputNotes[i].transposeAction = TransposeAction::KEEP;
        }
    }
    song->columns[1].midiChannel = 1; song->columns[1].volume = 100;
    song->columns[2].midiChannel = 2; song->columns[2].volume = 100;
    return song;
}

static void putNote(Song* song, uint8_t pat, uint8_t row, uint8_t col, uint8_t note,
                    uint8_t effect = 0, uint8_t param = 0) {
    NoteGrid grid(song->notePool, &song->noteFreeHead, &song->patterns[pat].noteHead);
    Note n = { note, VEL_DEFAULT, effect, param };
    grid.set(row, col, n);
}

// Tracker note → the MIDI note a column with no transpose sends.
static uint8_t midiOf(uint8_t trackerNote) { return (uint8_t)(trackerNote + 11); }

// Notes still sounding when a WAIT times out are let go with the reset, not
// left ringing until the song next plays an OFF or a note on that channel.
static void test_wait_timeout_silences_notes() {
    printf("\ntest_wait_timeout_silences_notes\n");
    Song* song = buildPlainSong();
    const uint8_t C = makeNote(0, 4), D = makeNote(2, 4);
    putNote(song, 0, 0, 1, C);
    putNote(song, 0, 1, 2, D);
    putNote(song, 0, 2, INPUT_COLUMN, makeNote(0, 4), EFFECT_WAIT);
    _mockMs = 0;
    sequencerStart();
    txReset();
    sequencerTick();                        // row 0: C on col 1
    tickNextRow();                          // row 1: D on col 2
    tickNextRow();                          // row 2: WAIT
    CHECK(_test_isWaiting(),                               "halted at the row-2 WAIT");

    _mockMs += 400; sequencerTick();
    CHECK(noteOffs(0, midiOf(C)) == 0 && noteOffs(1, midiOf(D)) == 0,
                                                           "notes ring while the WAIT waits");
    _mockMs += 101; sequencerTick();
    CHECK(!_test_isWaiting() && _test_getRow() == 0,       "timed out back to row 0");
    CHECK(noteOffs(0, midiOf(C)) == 1 && noteOffs(1, midiOf(D)) == 1,
                                                           "the timeout lets go of both notes");
    sequencerStop();
}

// ── Scrub (tracker grid scrolled while stopped / held) ───────────────────────

// Each scrubbed row sounds at once; a plain seek (a pad, before PLAY) doesn't;
// the notes stop 600 ms after the last scrub; STOP and tempo cells don't act.
// (The CoreS3 rewrite had left scrolling silent.)
static void test_scrub_sounds_each_row() {
    printf("\ntest_scrub_sounds_each_row\n");
    Song* song = buildPlainSong();
    const uint8_t C = makeNote(0, 4), D = makeNote(2, 4), E = makeNote(4, 4), G = makeNote(7, 4);
    putNote(song, 0, 1, 1, C);
    putNote(song, 0, 2, 1, D);             // two notes one after the other
    putNote(song, 0, 3, 1, E);
    putNote(song, 0, 5, 1, G);
    putNote(song, 0, 5, 2, 0, 0xFF, 0xFF); // STOP cell
    putNote(song, 0, 6, 2, 0, 0xA0, 200);  // tempo cell
    _mockMs = 0;
    sequencerStop();
    txReset();

    sequencerSeek(0, 1, false);
    CHECK(noteOns(0, midiOf(C)) == 0,                       "a plain seek (pad, before PLAY) is silent");
    sequencerSeek(0, 2, true);
    sequencerSeek(0, 3, true);
    CHECK(noteOns(0, midiOf(D)) == 1 && noteOns(0, midiOf(E)) == 1,
                                                            "stopped: both rows scrolled past sound");
    CHECK(noteOffs(0, midiOf(D)) == 1,                      "...the second cuts the first, as playback would");

    _mockMs += 300; sequencerTick();
    CHECK(noteOffs(0, midiOf(E)) == 0,                      "the last note rings while scrolling pauses");
    _mockMs += 400; sequencerTick();
    CHECK(noteOffs(0, midiOf(E)) == 1,                      "...and stops 600 ms after the last scrub");

    // Held while playing (paused): scrubbing over STOP / tempo cells.
    sequencerStart();
    sequencerTick();
    uint32_t bpmBefore = seqCurrentBPM;
    sequencerPause();
    txReset();
    sequencerSeek(0, 5, true);
    sequencerSeek(0, 6, true);
    CHECK(noteOns(0, midiOf(G)) == 1,                       "held: the scrubbed row sounds");
    CHECK(seqRunning && seqPaused,                          "a STOP cell scrubbed over doesn't stop the song");
    CHECK(seqCurrentBPM == bpmBefore,                       "a tempo cell scrubbed over doesn't change the tempo");
    txReset();
    sequencerUnpause();
    CHECK(noteOffs(0, midiOf(G)) == 1,                      "letting go silences the scrub, then playback resumes");
    CHECK(_test_getRow() == 6,                              "...from the row scrolled to");
    sequencerStop();
}

// ── sequencerApplyNoteSet ────────────────────────────────────────────────────

// A cell written ahead of the playhead sounds on this pass — including one at
// the very row about to play, and one after the last existing note (where the
// cursor had already run off the end of the list).  A cell written behind the
// playhead does not sound until the next pass.
static void test_noteset_unplayed_row_plays() {
    printf("\ntest_noteset_unplayed_row_plays\n");
    Song* song = buildPlainSong();
    const uint8_t C = makeNote(0, 4), D = makeNote(2, 4), E = makeNote(4, 4),
                  F = makeNote(5, 4), G = makeNote(7, 4);
    putNote(song, 0, 0, 1, C);
    putNote(song, 0, 1, 1, D);
    _mockMs = 0;
    sequencerStart();
    txReset();
    sequencerTick();                       // row 0
    tickNextRow();                         // row 1 — the last note in the pattern
    CHECK(_test_getRow() == 2,                    "playhead at row 2");
    CHECK(noteOns(0, midiOf(C)) == 1 && noteOns(0, midiOf(D)) == 1, "rows 0 and 1 sounded");
    CHECK(_test_getNextNoteIdx() == NOTE_NULL,    "cursor ran off the end of the list");

    sequencerApplyNoteSet(0, 2, 1, G, VEL_DEFAULT, 0, 0);   // the row about to play
    sequencerApplyNoteSet(0, 4, 1, E, VEL_DEFAULT, 0, 0);   // further ahead
    sequencerApplyNoteSet(0, 0, 1, F, VEL_DEFAULT, 0, 0);   // already played: C → F
    CHECK(_test_getNextNoteIdx() != NOTE_NULL &&
          song->notePool[_test_getNextNoteIdx()].row == 2,  "cursor re-seated on the row-2 node");

    tickNextRow();                         // row 2
    CHECK(noteOns(0, midiOf(G)) == 1,             "note written at the next row plays");
    tickNextRow();                         // row 3
    CHECK(noteOns(0, midiOf(E)) == 0,             "row-4 note not played early");
    tickNextRow();                         // row 4
    CHECK(noteOns(0, midiOf(E)) == 1,             "note written ahead of the playhead plays");
    CHECK(noteOns(0, midiOf(F)) == 0 && noteOns(0, midiOf(C)) == 1,
                                                  "edited row 0 not replayed on this pass");
    tickNextRow(); tickNextRow(); tickNextRow();   // rows 5, 6, 7 → wraps
    CHECK(_test_getRow() == 0,                    "wrapped to row 0");
    tickNextRow();                         // row 0, second pass
    CHECK(noteOns(0, midiOf(F)) == 1 && noteOns(0, midiOf(C)) == 1,
                                                  "edited row 0 plays its new note next pass");
    sequencerStop();
}

// Deleting the very node the cursor is parked on must not leave the cursor on
// the freed node: here the freed node is immediately reused by another
// pattern, so a stale cursor would play that pattern's note and walk off into
// its list.
static void test_noteset_delete_cursor_node() {
    printf("\ntest_noteset_delete_cursor_node\n");
    Song* song = buildPlainSong();
    const uint8_t C = makeNote(0, 4), D = makeNote(2, 4), E = makeNote(4, 4),
                  A = makeNote(9, 4);
    putNote(song, 0, 0, 1, C);
    putNote(song, 0, 3, 1, D);
    putNote(song, 0, 5, 1, E);
    _mockMs = 0;
    sequencerStart();
    txReset();
    sequencerTick();                       // row 0
    tickNextRow(); tickNextRow();          // rows 1, 2
    uint16_t parked = _test_getNextNoteIdx();
    CHECK(_test_getRow() == 3 && parked != NOTE_NULL && song->notePool[parked].row == 3,
                                                  "cursor parked on the row-3 node");

    sequencerApplyNoteSet(0, 3, 1, NOTE_EMPTY, VEL_DEFAULT, 0, 0);   // delete it
    uint16_t reseated = _test_getNextNoteIdx();
    CHECK(reseated != parked && reseated != NOTE_NULL && song->notePool[reseated].row == 5,
                                                  "cursor moved on to the row-5 node");
    sequencerApplyNoteSet(1, 3, 1, A, VEL_DEFAULT, 0, 0);            // reuses the freed node
    CHECK(song->patterns[1].noteHead == parked,   "freed node reused by the other pattern");
    CHECK(_test_getNextNoteIdx() == reseated,     "cursor unaffected by the other pattern's edit");

    tickNextRow();                         // row 3
    CHECK(noteOns(0, midiOf(D)) == 0,             "deleted note does not play");
    CHECK(noteOns(0, midiOf(A)) == 0,             "no stale read of the reused node");
    tickNextRow();                         // row 4
    tickNextRow();                         // row 5
    CHECK(noteOns(0, midiOf(E)) == 1,             "playback continues with the row-5 note");
    CHECK(_test_isRunning() && _test_getRow() == 6, "still running, playhead at row 6");
    sequencerStop();
}

// An edit to a pattern that isn't the one loaded on the playhead leaves the
// cursor alone; out-of-range or no-song edits change nothing at all.
static void test_noteset_other_pattern_and_bounds() {
    printf("\ntest_noteset_other_pattern_and_bounds\n");
    Song* song = buildPlainSong();
    const uint8_t C = makeNote(0, 4), D = makeNote(2, 4), A = makeNote(9, 4);
    putNote(song, 0, 0, 1, C);
    putNote(song, 0, 3, 1, D);
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // row 0
    uint16_t cursor = _test_getNextNoteIdx();
    CHECK(cursor != NOTE_NULL && song->notePool[cursor].row == 3, "cursor on the row-3 node");

    sequencerApplyNoteSet(1, 0, 1, A, VEL_DEFAULT, 0, 0);
    NoteGrid other(song->notePool, &song->noteFreeHead, &song->patterns[1].noteHead);
    CHECK(other.has(0, 1) && other.get(0, 1).note == A, "edit landed in pattern 1");
    CHECK(_test_getNextNoteIdx() == cursor,       "cursor untouched by an edit in another pattern");

    uint16_t freeBefore = song->noteFreeHead;
    sequencerApplyNoteSet(2, 0, 1, A, VEL_DEFAULT, 0, 0);            // pattern >= numPatterns
    sequencerApplyNoteSet(0, MAX_ROWS, 1, A, VEL_DEFAULT, 0, 0);     // row out of range
    sequencerApplyNoteSet(0, 0, MAX_COLUMNS, A, VEL_DEFAULT, 0, 0);  // col out of range
    srvHasActive = false;
    sequencerApplyNoteSet(0, 6, 1, A, VEL_DEFAULT, 0, 0);            // no active song
    srvHasActive = true;
    NoteGrid cur(song->notePool, &song->noteFreeHead, &song->patterns[0].noteHead);
    CHECK(song->noteFreeHead == freeBefore && !cur.has(6, 1), "rejected edits allocate nothing");
    CHECK(_test_getNextNoteIdx() == cursor,       "cursor untouched by rejected edits");
    sequencerStop();
}

// The cursor is also kept valid while stopped — PLAY resumes from it.
static void test_noteset_while_stopped_then_resume() {
    printf("\ntest_noteset_while_stopped_then_resume\n");
    Song* song = buildPlainSong();
    const uint8_t C = makeNote(0, 4), G = makeNote(7, 4);
    putNote(song, 0, 0, 1, C);
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // row 0
    tickNextRow();                         // row 1 → playhead at row 2
    sequencerStop();
    sequencerApplyNoteSet(0, 2, 1, G, VEL_DEFAULT, 0, 0);
    sequencerResume();
    txReset();                             // resume's forced column setup cleared running status
    sequencerTick();                       // row 2
    CHECK(noteOns(0, midiOf(G)) == 1,             "note entered while stopped plays on resume");
    sequencerStop();
}

// ── Note-off for MIDI note 0 ─────────────────────────────────────────────────
// C-0 with a -24 column transpose clamps to MIDI note 0.  It must still be
// tracked as sounding, so the OFF cell (and STOP) release it.
static void test_midi_note_zero_gets_note_off() {
    printf("\ntest_midi_note_zero_gets_note_off\n");
    Song* song = buildPlainSong();
    song->columns[1].transpose = -24;
    putNote(song, 0, 0, 1, makeNote(0, 0));
    putNote(song, 0, 2, 1, NOTE_OFF);
    putNote(song, 0, 4, 1, makeNote(0, 0));
    _mockMs = 0;
    sequencerStart();
    txReset();
    sequencerTick();                       // row 0
    CHECK(noteOns(0, 0) == 1,                     "note-on for MIDI note 0 sent");
    tickNextRow();                         // row 1
    CHECK(noteOffs(0, 0) == 0,                    "still sounding before the OFF row");
    tickNextRow();                         // row 2 — OFF
    CHECK(noteOffs(0, 0) == 1,                    "OFF cell releases MIDI note 0");
    tickNextRow(); tickNextRow();          // rows 3, 4
    CHECK(noteOns(0, 0) == 2,                     "note 0 retriggered at row 4");
    sequencerStop();
    CHECK(noteOffs(0, 0) == 2,                    "STOP releases a sounding MIDI note 0");
}

// ── FFFF row-stop and the organ ──────────────────────────────────────────────
// Col 1 (MIDI) carries FFFF at row 2; col 2 is an ORGAN column, so the
// sequencer grabs the organ at start.
static Song* buildOrganStopSong() {
    Song* song = buildPlainSong();
    song->columns[2].midiChannel = ORGAN_CHANNEL;
    putNote(song, 0, 0, 2, makeNote(0, 4));
    putNote(song, 0, 2, 1, NOTE_EMPTY, 0xFF, 0xFF);
    return song;
}

static void test_ffff_stop_defers_only_the_organ_release() {
    printf("\ntest_ffff_stop_defers_only_the_organ_release\n");
    gLastCallbackRow = 0xFF;
    static bool sawStopped;
    sawStopped = false;
    seqSetStateCallback([](bool playing) { if (!playing) sawStopped = true; });

    buildOrganStopSong();
    _mockMs = 0;
    sequencerStart();
    CHECK(organActive() && sequencerOrganOwned(), "start grabs the organ for the ORGAN column");
    sequencerTick();                       // row 0
    tickNextRow();                         // row 1
    int offBefore = _mockOrganOffCalls;
    tickNextRow();                         // row 2 — FFFF
    CHECK(!_test_isRunning() && sawStopped,       "FFFF stops the sequencer inline");
    CHECK(organActive() && _mockOrganOffCalls == offBefore,
                                                  "organ release not run inside the tick");
    sequencerRawAuditionTick();
    CHECK(!organActive() && !sequencerOrganOwned() && _mockOrganOffCalls == offBefore + 1,
                                                  "organ released by the MIDI-task loop");
    sequencerRawAuditionTick();
    CHECK(_mockOrganOffCalls == offBefore + 1,    "released exactly once");

    // A normal STOP still releases the organ immediately.
    _mockMs = 0;
    sequencerStart();
    CHECK(organActive(),                          "organ grabbed again on start");
    sequencerStop();
    CHECK(!organActive() && !sequencerOrganOwned(), "sequencerStop() releases the organ at once");

    // PLAY arriving before the parked release runs keeps the organ.
    _mockMs = 0;
    sequencerStart();
    sequencerTick(); tickNextRow(); tickNextRow();   // → FFFF
    CHECK(!_test_isRunning() && organActive(),    "stopped by FFFF, release parked");
    sequencerResume();
    sequencerRawAuditionTick();
    CHECK(organActive() && sequencerOrganOwned(), "resume cancels the parked release");
    sequencerStop();
    CHECK(!organActive(),                         "organ released on the final stop");
    seqSetStateCallback(nullptr);
}

// ── Samples in an organ song ─────────────────────────────────────────────────
// Col 2 ORGAN holds a note from row 0; col 3 SFX hits at row 1.  The organ
// steps aside (from the MIDI-task loop, not the tick) for the sample, and is
// taken back once the samples have been quiet a while.
static void test_organ_steps_aside_for_samples() {
    printf("\ntest_organ_steps_aside_for_samples\n");
    Song* song = buildPlainSong();
    song->columns[2].midiChannel = ORGAN_CHANNEL;
    song->columns[3].midiChannel = SFX_CHANNEL;
    song->columns[3].program     = 5;
    putNote(song, 0, 0, 2, makeNote(0, 4));
    putNote(song, 0, 1, 3, makeNote(0, 4));
    _mockRamCached = true;
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                       // row 0: the organ note
    CHECK(organActive() && sequencerOrganOwned(), "organ up for the ORGAN column");
    int plays = _mockRamPlays;
    tickNextRow();                         // row 1: the sample
    CHECK(organActive() && _mockRamPlays == plays, "sample parked, organ not swapped inside the tick");
    _mockSamplesBusy = true;
    sequencerRawAuditionTick();
    CHECK(!organActive() && _mockRamPlays == plays + 1, "organ off, then the sample plays");
    _mockMs += 1000;
    sequencerRawAuditionTick();
    CHECK(!organActive(),                  "organ stays off while the sample sounds");
    _mockSamplesBusy = false;
    sequencerRawAuditionTick();
    _mockMs += SEQ_ORGAN_BACK_MS - 10;
    sequencerRawAuditionTick();
    CHECK(!organActive(),                  "not back the moment the sample ends");
    _mockMs += 20;
    sequencerRawAuditionTick();
    CHECK(organActive() && sequencerOrganOwned(), "organ back once the samples are quiet");
    sequencerStop();
    CHECK(!organActive(),                  "STOP releases it as usual");
    _mockRamCached = false;
}

// A WAIT on the LAST row of a block: once the performer resolves it the block
// has ended, so the next row to play is row 0 of the following block — with
// its notes.  (The snap used to wrap the row number without re-seating the
// note cursor or running the block-end navigation, so the whole next pass was
// silent.)
static void test_wait_on_last_row_then_next_pass_plays() {
    printf("\ntest_wait_on_last_row_then_next_pass_plays\n");
    Song* song = buildPlainSong();
    uint8_t n = makeNote(0, 4);
    for (uint8_t p = 0; p < 2; p++) putNote(song, p, 0, 1, n);      // row 0 note in both blocks
    {
        NoteGrid grid(song->notePool, &song->noteFreeHead, &song->patterns[0].noteHead);
        Note w = { makeNote(0, 4), 0, EFFECT_WAIT, 0 };
        grid.set(7, INPUT_COLUMN, w);                               // WAIT on the last row
    }
    _mockMs = 0; txReset();
    sequencerStart();
    sequencerTick();                                 // row 0
    CHECK(noteOns(0, midiOf(n)) == 1, "row 0 note played on the first pass");
    for (int i = 0; i < 6; i++) tickNextRow();       // rows 1..6
    tickNextRow();                                   // row 7 → WAIT halts
    CHECK(_test_isWaiting(),        "halted at the last-row WAIT");
    CHECK(_test_getRow() == 7,      "halted row is 7");

    _mockMs += 100;
    _test_onPerformerNote(60);                       // performer resolves it
    CHECK(!_test_isWaiting(),       "WAIT resolved");
    CHECK(_test_getRow() == 0,      "next row to play is row 0");

    txReset();
    tickNextRow();                                   // plays row 0 of the next pass
    CHECK(noteOns(0, midiOf(n)) == 1, "row 0 note plays on the pass after a last-row WAIT");
    CHECK(_test_isRunning(),        "still running");
}

// ── PAN effect (EFFECT_PAN → MIDI CC 10) ─────────────────────────────────────

// Position of the first captured channel message {status, d1, d2} among all
// channel messages (running status followed), or -1 if it never went out.
static int txFind(uint8_t status, uint8_t d1, int d2 /* -1 = any */) {
    int     index = 0;
    uint8_t rs = 0, have = 0, first = 0;
    for (size_t i = 0; i < _mockUartTxLen; i++) {
        uint8_t b = _mockUartTx[i];
        if (b >= 0xF8) continue;
        if (b & 0x80) { rs = b; have = 0; continue; }
        if (rs < 0x80 || rs >= 0xF0) continue;
        int need = ((rs & 0xF0) == 0xC0 || (rs & 0xF0) == 0xD0) ? 1 : 2;
        if (have == 0) first = b;
        if (++have < need) continue;
        have = 0;
        if (rs == status && first == d1 && (d2 < 0 || b == (uint8_t)d2)) return index;
        index++;
    }
    return -1;
}

static void test_pan_effect_sends_cc10() {
    printf("\ntest_pan_effect_sends_cc10\n");
    Song* song = buildPlainSong();                    // col 1 = ch 1, col 2 = ch 2
    uint8_t n = makeNote(0, 4);
    putNote(song, 0, 0, 1, n, EFFECT_PAN, 0x10);          // note + pan left-ish on ch 1
    putNote(song, 0, 1, 2, NOTE_EMPTY, EFFECT_PAN, 0xC8); // pan only, over range, on ch 2
    putNote(song, 0, 2, 1, n, EFFECT_PAN, 0x40);          // back to centre on ch 1
    _mockMs = 0; txReset();
    sequencerStart();
    sequencerTick();                                   // row 0
    int pan  = txFind(0xB0, 10, 0x10);
    int note = txFind(0x90, midiOf(n), -1);
    CHECK(pan >= 0,                 "row 0: CC 10 = 0x10 sent on channel 1");
    CHECK(note >= 0 && pan < note,  "row 0: pan goes out before the note-on");
    CHECK(txCount(0xB1, 10) == 0,   "row 0: nothing on channel 2 yet");

    txReset(); tickNextRow();                          // row 1
    CHECK(txFind(0xB1, 10, 127) >= 0, "row 1: param C8 is sent as 127 on channel 2 (no note needed)");

    txReset(); tickNextRow();                          // row 2
    CHECK(txFind(0xB0, 10, 64) >= 0,  "row 2: CC 10 = 64 (centre) on channel 1");

    // The sequencer never sends a pan of its own accord: stopping and loading
    // a song (the forced patch flush) leave pan to the synth / its preset.
    sequencerStop();
    txReset();
    sequencerSendPatchesNow();
    sequencerRawAuditionTick();
    static const uint8_t fm1Setup[] = { 0xF0, 0x7D, 0x4D, 0x47, 0x01, 11, 12, 13, 14, 10, 1, 0, 0xF7 };
    CHECK(_mockUartTxLen > sizeof(fm1Setup) && memcmp(_mockUartTx, fm1Setup, sizeof(fm1Setup)) == 0 &&
          _mockUartTx[sizeof(fm1Setup)] >= 0x80,
                                      "song load sends the FM-1 setup SysEx first, then a fresh status byte");
    int cc10 = 0;
    for (uint8_t ch = 0; ch < 16; ch++) cc10 += txCount((uint8_t)(0xB0 | ch), 10);
    CHECK(cc10 == 0,                  "stop + song load send no CC 10");
    CHECK(txCount(0xC1, song->columns[2].program) >= 1,
                                      "song load does still send the column's program change");
}

static void test_pan_effect_ignored_where_it_does_not_apply() {
    printf("\ntest_pan_effect_ignored_where_it_does_not_apply\n");
    Song* song = buildPlainSong();
    song->columns[1].mute = 1;                         // muted MIDI column
    song->columns[3].midiChannel = SFX_CHANNEL;        // not a MIDI column
    putNote(song, 0, 0, 1, NOTE_EMPTY, EFFECT_PAN, 0x00);
    putNote(song, 0, 0, 3, NOTE_EMPTY, EFFECT_PAN, 0x00);
    _mockMs = 0; txReset();
    sequencerStart();
    sequencerTick();
    int cc10 = 0;
    for (uint8_t ch = 0; ch < 16; ch++) cc10 += txCount((uint8_t)(0xB0 | ch), 10);
    CHECK(cc10 == 0, "no CC 10 from a muted column or a non-MIDI column");
    sequencerStop();
}

// Organ columns keep their own pan (the drum machines place each hit by it):
// a PAN row sets it for that column only, a PAN with a note pans that note,
// it holds until the next PAN, and PLAY puts every column back to centre.
static bool txHasFm1Setup() {
    static const uint8_t m[] = { 0xF0, 0x7D, 0x4D, 0x47, 0x01, 11, 12, 13, 14, 10, 1, 0, 0xF7 };
    for (size_t i = 0; i + sizeof(m) <= _mockUartTxLen; i++)
        if (memcmp(_mockUartTx + i, m, sizeof(m)) == 0) return true;
    return false;
}

static void test_fm1_setup_waits_for_stop() {
    printf("\ntest_fm1_setup_waits_for_stop\n");
    buildPlainSong();
    _mockMs = 0; txReset();
    sequencerSendFm1SetupNow();
    sequencerRawAuditionTick();
    CHECK(txHasFm1Setup(),  "stopped: the FM-1 setup goes out on the next MIDI-task pass");
    txReset();
    sequencerRawAuditionTick();
    CHECK(!txHasFm1Setup(), "and only once");
    sequencerStart();
    sequencerTick();
    txReset();
    sequencerSendFm1SetupNow();
    sequencerRawAuditionTick();
    CHECK(!txHasFm1Setup(), "playing: not sent mid-song");
    sequencerStop();
    txReset();
    sequencerRawAuditionTick();
    CHECK(txHasFm1Setup(),  "sent once the sequencer stops");
}

static void test_pan_effect_on_organ_columns() {
    printf("\ntest_pan_effect_on_organ_columns\n");
    Song* song = buildPlainSong();
    song->columns[2].midiChannel = ORGAN_CHANNEL;
    song->columns[3].midiChannel = ORGAN_CHANNEL;
    uint8_t n = makeNote(0, 4);
    putNote(song, 0, 0, 2, n, EFFECT_PAN, 0x10);           // hit + pan left, col 2
    putNote(song, 0, 1, 3, n);                             // col 3: untouched → centre
    putNote(song, 0, 2, 2, n);                             // col 2 again: stays left
    putNote(song, 0, 3, 2, NOTE_EMPTY, EFFECT_PAN, 0xC8);  // pan only, over range
    putNote(song, 0, 4, 2, n);
    _mockMs = 0; txReset();
    sequencerStart();
    sequencerTick();                                        // row 0
    CHECK(_mockOrganOnCount > 0 && _mockOrganLastPan == 0x10, "row 0: the hit sounds at its own PAN");
    int cc10 = 0;
    for (uint8_t ch = 0; ch < 16; ch++) cc10 += txCount((uint8_t)(0xB0 | ch), 10);
    CHECK(cc10 == 0,                         "an organ PAN sends no MIDI CC 10");
    tickNextRow();                                          // row 1
    CHECK(_mockOrganLastPan == 64,           "row 1: another organ column is still centred");
    tickNextRow();                                          // row 2
    CHECK(_mockOrganLastPan == 0x10,         "row 2: the column keeps its pan for later hits");
    tickNextRow(); tickNextRow();                           // rows 3, 4
    CHECK(_mockOrganLastPan == 127,          "row 4: a PAN row with no note moves the column (C8 → 127)");
    sequencerStop();

    putNote(song, 0, 0, 2, n);                              // row 0 now has no PAN
    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    CHECK(_mockOrganLastPan == 64,           "PLAY puts organ columns back to centre");
    sequencerStop();
}

// ── Sample page: MIDI keys play a sample, pads, and the sample's own TUNE ────

// Queue raw MIDI-in bytes and run the parser over them.
static void midiIn(const uint8_t* b, size_t n) {
    memcpy(_mockUartRx, b, n);
    _mockUartRxLen = n; _mockUartRxPos = 0;
    sequencerPollMidiIn();
}
static void midiInNoteOn(uint8_t note, uint8_t vel)  { uint8_t m[3] = { 0x90, note, vel }; midiIn(m, 3); }
static void midiInNoteOff(uint8_t note)              { uint8_t m[3] = { 0x80, note, 0 };   midiIn(m, 3); }

static int     gStepInCalls = 0;
static uint8_t gStepInNote  = 0;
static void stepInCallback(uint8_t note, uint8_t /*vel*/) { gStepInCalls++; gStepInNote = note; }

static void sampleMockReset() {
    _mockHaveFiles = false; _mockStreamPlays = 0; _mockStreamStops = 0; _mockStopAlls = 0;
    _mockRamCached = true; _mockRamPlays = 0; _mockVoiceStops = 0;
    _mockRamId = 0; _mockRamPitch = 0;
    _mockTrim = SampleTrim{};
    gStepInCalls = 0;
    seqSetMidiNoteInCallback(stepInCallback);
}
static void sampleMockDone() {
    sequencerSampleKeys(0);
    seqSetMidiNoteInCallback(nullptr);
    _mockRamCached = false;
    _mockHaveFiles = false;
    _mockTrim = SampleTrim{};
}
static bool near(float a, float b) { return fabsf(a - b) < 0.001f; }

// While the client's sample editor holds the key lease, keys play its sample
// at the played pitch and are NOT step input; each key's release stops its
// own voice.
static void test_sample_keys_play_the_sample_not_step_input() {
    printf("\ntest_sample_keys_play_the_sample_not_step_input\n");
    buildPlainSong();
    sampleMockReset();
    _mockMs = 1000;

    midiInNoteOn(64, 90);
    CHECK(gStepInCalls == 1 && _mockRamPlays == 0, "no lease: the key is step input, no sample");

    sequencerSampleKeys(7);
    midiInNoteOn(60, 90);
    CHECK(_mockRamPlays == 1 && _mockRamId == 7, "lease: the key plays the sample");
    CHECK(near(_mockRamPitch, 0.0f),             "middle C = native pitch");
    CHECK(_mockRamVol == 114,                    "…at velocity 90, a little under the sample's own level");
    midiInNoteOff(60);
    midiInNoteOn(60, 100);
    CHECK(_mockRamVol == 127,                    "velocity 100 = the sample's own level exactly");
    midiInNoteOff(60);
    midiInNoteOn(60, 127);
    CHECK(_mockRamVol == 161,                    "velocity 127 = louder than that (boost)");
    midiInNoteOff(60);
    midiInNoteOn(67, 5);
    CHECK(_mockRamPlays == 4 && near(_mockRamPitch, 7.0f), "G above = +7 semitones, even played softly");
    CHECK(_mockRamVol == 6,                      "…and softly it is");
    CHECK(gStepInCalls == 1,                     "no key reached step input");
    int stopsBefore = _mockVoiceStops;
    midiInNoteOn(67, 0);                         // note-on velocity 0 = note-off
    CHECK(_mockVoiceStops == stopsBefore + 1 && _mockRamPlays == 4, "velocity-0 note-on is a release, not a play");

    sequencerSampleKeys(0);
    midiInNoteOn(62, 90);
    CHECK(gStepInCalls == 2 && _mockRamPlays == 4, "lease ended: keys are step input again");
    sampleMockDone();
}

// Keys outside the song's MIDI-in range go to the forward channel (Song::flags
// bits 1-5) instead of step input or cueing; the off follows its on.
static bool txHas(const uint8_t* m, size_t n) {
    for (size_t i = 0; i + n <= _mockUartTxLen; i++)
        if (!memcmp(_mockUartTx + i, m, n)) return true;
    return false;
}
// A "follow the performer" song: a MAJOR block (0) and a MINOR block (1), both
// 16 rows looping with a WAIT on any key at waitRow only; C keeps/brings in
// MAJOR, D brings in MINOR (keeping the row), both transposing to the key.
static Song* buildFollowSong(uint8_t waitRow = 0) {
    Song* song = buildPlainSong();
    song->bpm = 120; song->minBPM = 30; song->maxBPM = 300;
    song->midiInChannel = 0; song->midiInNoteMin = 0; song->midiInNoteMax = 127;
    for (int p = 0; p < 2; p++) {
        Pattern& pt = song->patterns[p];
        pt.length = 16; pt.blockEndNav = 0;
        pt.keyChangeMode = (uint8_t)KeyChangeMode::SAME_POS;
        putNote(song, p, waitRow, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
        putNote(song, p, 4, 1, makeNote(0, 4));
        pt.inputNotes[0].switchMode = p == 0 ? BlockSwitch::STAY : BlockSwitch::SAME_POS;
        pt.inputNotes[0].switchTarget = 0;
        pt.inputNotes[2].switchMode = p == 1 ? BlockSwitch::STAY : BlockSwitch::SAME_POS;
        pt.inputNotes[2].switchTarget = 1;
        pt.inputNotes[0].transposeAction = TransposeAction::NOTE;
        pt.inputNotes[2].transposeAction = TransposeAction::NOTE;
    }
    return song;
}
static void runUntil(uint32_t at) { while (_mockMs < at) { _mockMs += 5; sequencerTick(); } }
static void tap(uint8_t note) { midiInNoteOn(note, 100); midiInNoteOff(note); }

// Changing chord (= block) every bar must still let the bass notes set the
// tempo: the bar runs on through a switch that keeps the row.
static void test_tempo_follows_through_chord_changes() {
    printf("\ntest_tempo_follows_through_chord_changes\n");
    buildFollowSong();
    _mockMs = 1000; sequencerStart(); sequencerTick();
    const uint8_t keys[] = { 48, 50, 48, 50 };          // C D C D, a bar every 2.5 s = 96 BPM
    for (int k = 0; k < 4; k++) { runUntil(1000 + k * 2500); tap(keys[k]); }
    CHECK(sequencerCurrentBPM() == 96, "a chord change every bar: the tempo follows (96 BPM)");
    CHECK(_test_getPattern() == 1,     "…and D brought in the minor block");
    sequencerStop();
}

// Playing ahead of the band: a downbeat in the last beat of the bar is an early
// hit on the WAIT that starts the next pass — it goes there at once, and the
// tempo rises to the performer's.
static void test_early_downbeat_takes_the_next_pass() {
    printf("\ntest_early_downbeat_takes_the_next_pass\n");
    buildFollowSong();
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);                                            // starts the band, 120 BPM: a bar = 2 s
    runUntil(1000 + 1600);                              // 1.6 s later: row 12-13 of 16
    CHECK(_test_getRow() >= 12 && !_test_isWaiting(), "the band is in the last beat of the bar");
    tap(48);
    CHECK(_test_getRow() == 1 && _test_getPattern() == 0, "early downbeat: row 0 of the next pass played");
    CHECK(sequencerCurrentBPM() == 150,                   "…and the tempo is the performer's (150 BPM)");
    runUntil(1000 + 3200);
    tap(50);                                            // early again, with a chord change
    CHECK(_test_getRow() == 1 && _test_getPattern() == 1, "an early D: row 0 of the minor block");
    CHECK(sequencerCurrentBPM() == 150,                   "…tempo held at 150 across the switch");
    sequencerStop();
}

// With no WAIT left in the block, a key anywhere in the bar starts the next
// pass.  The bar it cut short counts in full (clamped to maxbpm), and the
// next bar sets the tempo again.
static void test_mid_bar_key_restarts_the_bar() {
    printf("\ntest_mid_bar_key_restarts_the_bar\n");
    buildFollowSong();
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);
    runUntil(1000 + 800);                               // row ~6
    tap(50);
    CHECK(_test_getPattern() == 1 && _test_getRow() == 1, "mid-bar D: row 0 of the minor block played");
    CHECK(sequencerCurrentBPM() == 300,                   "…the cut-short bar reads as fast, clamped to maxbpm");
    runUntil(1000 + 800 + 1000);                        // the band waits at row 0 for this one
    tap(48);
    CHECK(sequencerCurrentBPM() == 240, "the next bar sets the tempo again (a bar in 1 s = 240 BPM)");
    sequencerStop();
}

// The search carries on into the next pass to its first WAIT, wherever it is:
// with the WAIT on row 2, a key after it loops round and lands on row 2.
static void test_next_pass_wait_not_on_row_0() {
    printf("\ntest_next_pass_wait_not_on_row_0\n");
    buildFollowSong(2);
    _mockMs = 1000; sequencerStart(); sequencerTick();
    runUntil(1000 + 500);
    CHECK(_test_getRow() == 2 && _test_isWaiting(), "the band waits on the row-2 WAIT");
    tap(48);
    CHECK(_test_getRow() == 3, "released");
    runUntil(1000 + 500 + 1000);                        // row ~10
    CHECK(_test_getRow() > 3 && !_test_isWaiting(), "the band is past the WAIT");
    tap(48);
    CHECK(_test_getPattern() == 0 && _test_getRow() == 3, "looped round to the next pass's row-2 WAIT and played it");
    CHECK(sequencerCurrentBPM() == 240,                  "…a whole bar counted (16 rows in 1 s = 240 BPM)");
    runUntil(1000 + 500 + 1000 + 1000);
    tap(50);
    CHECK(_test_getPattern() == 1 && _test_getRow() == 3, "with a chord change: row-2 WAIT of the minor block");
    sequencerStop();
}

// A key jumping to a WAIT races there at infinite tempo: every row on the way
// plays, in order — the rest of the block, then the next pass up to the WAIT —
// and the WAIT row last.
static void test_rows_on_the_way_play_in_order() {
    printf("\ntest_rows_on_the_way_play_in_order\n");
    Song* song = buildFollowSong(2);
    song->columns[3].midiChannel = 3;  song->columns[3].volume = 100;
    const uint8_t T = makeNote(7, 3), A = makeNote(9, 3), B = makeNote(11, 3),
                  Cn = makeNote(0, 4), E = makeNote(4, 4);
    putNote(song, 0, 13, 2, T);                           // the rest of this block
    putNote(song, 0, 0, 2, A);                            // the next pass, row 0
    putNote(song, 0, 0, 3, B); putNote(song, 0, 1, 3, Cn); // two on one column: both, in order
    putNote(song, 0, 2, 1, E);                            // the WAIT row
    auto midi = [](uint8_t n) { return (uint8_t)(n + TRACKER_TO_MIDI_OFFSET); };
    auto at = [](const uint8_t* m, size_t n) -> int {
        for (size_t i = 0; i + n <= _mockUartTxLen; i++) if (!memcmp(_mockUartTx + i, m, n)) return (int)i;
        return -1; };
    _mockMs = 1000; sequencerStart(); sequencerTick();
    runUntil(1000 + 500);
    tap(48);
    runUntil(1000 + 500 + 1000);                        // row ~10
    _mockUartTxLen = 0;
    tap(48);
    CHECK(_test_getRow() == 3, "looped round to the row-2 WAIT");
    uint8_t t[] = { midi(T), 100 }, a[] = { midi(A), 100 }, b[] = { midi(B), 100 },
            c[] = { midi(Cn), 100 }, e[] = { midi(E), 100 };
    CHECK(at(t, 2) >= 0,                               "the rest of the block played");
    CHECK(at(a, 2) > at(t, 2),                          "…then row 0 of the next pass");
    CHECK(at(b, 2) > at(t, 2) && at(c, 2) > at(b, 2),   "…then row 1, each note in its turn");
    CHECK(at(e, 2) > at(c, 2) && at(e, 2) > at(a, 2),   "the WAIT row last");
    CHECK(sequencerCurrentBPM() == 240,                 "…and the tempo from the whole bar (240 BPM)");
    sequencerStop();
}

// A key that switches (keeping the row) into a shorter block can land past its
// end.  The race to the next pass's WAIT must still be a handful of rows.
static void test_race_from_past_the_end_of_a_shorter_block() {
    printf("\ntest_race_from_past_the_end_of_a_shorter_block\n");
    Song* song = buildFollowSong();
    song->patterns[0].length = 32;                      // block 1 stays 16 rows
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);
    runUntil(1000 + 2600);                              // row ~20 of 32
    CHECK(_test_getRow() >= 16 && _test_getPattern() == 0, "the band is past row 16 of the long block");
    uint32_t abs0 = _test_getAbsRow();
    _mockUartTxLen = 0;
    tap(50);                                            // D: the 16-row minor block, same row
    CHECK(_test_getPattern() == 1 && _test_getRow() == 1, "row 0 of the minor block's next pass played");
    CHECK(_test_getAbsRow() - abs0 <= 3,                  "…after one row, not thousands");
    sequencerStop();
}

// A WAIT left beyond a block's length (the block was shortened) is not a cue:
// the playhead never gets there.
static void test_cue_beyond_the_block_length_is_ignored() {
    printf("\ntest_cue_beyond_the_block_length_is_ignored\n");
    Song* song = buildFollowSong();
    putNote(song, 0, 20, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);   // block 0 is 16 rows
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);
    runUntil(1000 + 1250);                              // row ~10
    tap(48);
    CHECK(_test_getPattern() == 0 && _test_getRow() == 1, "went round to the row-0 WAIT, not to row 20");
    sequencerStop();
}

// Cells on the way act as they would at any tempo: a STOP stops the song.
static void test_stop_on_the_way_stops_the_song() {
    printf("\ntest_stop_on_the_way_stops_the_song\n");
    Song* song = buildFollowSong();
    putNote(song, 0, 13, 1, NOTE_EMPTY, 0xFF, 0xFF);
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);
    runUntil(1000 + 1250);                              // row ~10
    CHECK(_test_isRunning(), "playing");
    tap(48);                                            // races through row 13
    CHECK(!_test_isRunning(), "the STOP on the way stopped the song");
}

// ── A real song: Sweet Dreams (test_data/SWEETDR.mgt) ────────────────────────
// Block 0 waits on any key at rows 0/4/8/12, block 1 on G# and block 2 on G;
// G# and G switch to the top of blocks 1 and 2, C back to block 0.  The riff
// C C C C G# G# G G played dead evenly must come out evenly.
static bool loadSongFile(const char* path) {
    File f; f.fp = fopen(path, "rb");
    if (!f.fp) return false;
    memset(srvActiveBuf, 0, sizeof(_srvBufStore));
    SongFileHeader* hdr = (SongFileHeader*)srvActiveBuf;
    bool ok = f.read((uint8_t*)hdr, sizeof(*hdr)) == (int)sizeof(*hdr) &&
              songReadAnyVersion(f, hdr->version, (Song*)(srvActiveBuf + sizeof(SongFileHeader)), nullptr);
    fclose(f.fp);
    return ok;
}

struct OutNote { uint32_t t; uint8_t ch, note; };
static OutNote gOut[2048];
static int     gOutN = 0;
static size_t  gOutScan = 0;
static uint8_t gOutStatus = 0;
static void captureOut() {                      // note-ons sent since the last call, stamped now
    for (; gOutScan < _mockUartTxLen; gOutScan++) {
        uint8_t b = _mockUartTx[gOutScan];
        if (b >= 0xF8) continue;                // clock
        if (b & 0x80) { gOutStatus = b; continue; }
        if ((gOutStatus & 0xF0) == 0x90 && gOutScan + 1 < _mockUartTxLen) {
            uint8_t vel = _mockUartTx[gOutScan + 1];
            if (vel && gOutN < 2048) gOut[gOutN++] = { millis(), (uint8_t)(gOutStatus & 0x0F), b };
            gOutScan++;
        } else if ((gOutStatus & 0xE0) == 0x80 || (gOutStatus & 0xF0) == 0xB0) {
            gOutScan++;                         // 2-byte messages: skip the second byte
        }
    }
}

// Plays the riff 3 times at `bpm` with each key up to `jitter` ms early or late
// (a fixed pseudo-random pattern); returns how many SYNTH 1 gaps were off.
static int playSweetDreams(uint32_t bpm, int jitter, bool log, uint32_t usPerByte = 0, int tolPct = 30,
                           int skip = 0) {
    if (!loadSongFile("test_data/SWEETDR.mgt")) { CHECK(false, "test_data/SWEETDR.mgt loads"); return -1; }
    _mockUartTxLen = 0; gOutN = 0; gOutScan = 0; gOutStatus = 0;
    const uint32_t Q = 4 * 6 * 2500 / bpm;
    const uint8_t  riff[8] = { 36, 36, 36, 36, 44, 44, 43, 43 };
    _mockMs = 1000; midiCost(0); sequencerStart(); sequencerTick();
    midiCost(usPerByte);
    const uint32_t t0 = millis() + 200;
    gDebugLog = log;
    uint32_t seed = 12345;
    for (int k = 0; k < 24; k++) {
        seed = seed * 1103515245u + 12345u;
        int j = jitter ? (int)((seed >> 16) % (2 * jitter + 1)) - jitter : 0;
        uint32_t at = t0 + k * Q + j;
        while (millis() < at) { _mockMs++; sequencerTick(); captureOut(); }
        midiInNoteOn(riff[k % 8], 100); captureOut();
        midiInNoteOff(riff[k % 8]);
    }
    while (millis() < t0 + 24 * Q) { _mockMs++; sequencerTick(); captureOut(); }
    gDebugLog = false;
    sequencerStop();
    midiCost(0);

    // SYNTH 1 (MIDI channel 1) plays every other row: an eighth note apart.
    int bad = 0, n = 0; uint32_t prev = 0;
    printf("    %u BPM, +-%d ms, %u us/byte: SYNTH 1 gaps (an eighth = %u):", bpm, jitter, usPerByte, Q / 2);
    for (int i = 0; i < gOutN; i++) {
        if (gOut[i].ch != 0) continue;
        if (n++) {
            uint32_t gap = gOut[i].t - prev;
            bool off = gap < Q / 2 * (100 - tolPct) / 100 || gap > Q / 2 * (100 + tolPct) / 100;
            if (n <= skip + 1) off = false;   // the band hasn't heard the performer's tempo yet
            printf(off ? " [%u]" : " %u", gap);
            if (off) bad++;
        }
        prev = gOut[i].t;
    }
    printf("\n");
    if (n < 40) return 99;
    return bad;
}

static void test_sweet_dreams_riff_evenly_spaced() {
    printf("\ntest_sweet_dreams_riff_evenly_spaced\n");
    const uint32_t bpms[] = { 130, 120, 140 };
    const int      jit[]  = { 0, 10, 25 };
    for (uint32_t b : bpms) for (int j : jit) {
        int bad = playSweetDreams(b, j, false);
        char msg[80]; snprintf(msg, sizeof msg, "%u BPM, keys +-%d ms: SYNTH 1 evenly spaced (within 30%%)", b, j);
        CHECK(bad == 0, msg);
    }
    // MIDI takes real time to send (320 us a byte).  Keys dead on the beat at a
    // tempo that isn't a whole BPM: the band's eighths stay even.
    CHECK(playSweetDreams(127, 0, false, 320, 3, 2) == 0, "MIDI at cable speed: eighths even to 3% (after the first beat)");
}

// A PASA covering the bar keeps mid-bar keys from restarting it: a chord change
// keeps the groove's place, and only a key after the PASA starts the next pass.
static void test_pasa_keeps_mid_bar_keys_in_the_groove() {
    printf("\ntest_pasa_keeps_mid_bar_keys_in_the_groove\n");
    Song* song = buildFollowSong();
    putNote(song, 0, 11, INPUT_COLUMN, NOTE_ANY, EFFECT_PASA);
    putNote(song, 1, 11, INPUT_COLUMN, NOTE_ANY, EFFECT_PASA);
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);
    runUntil(1000 + 800);                               // row ~6
    uint8_t row = _test_getRow();
    tap(50);
    CHECK(_test_getPattern() == 1 && _test_getRow() == row, "mid-bar D under the PASA: minor block, same row");
    runUntil(1000 + 1600);                              // row 12-13, past the PASA
    tap(48);
    CHECK(_test_getPattern() == 0 && _test_getRow() == 1, "after the PASA: row 0 of the next pass");
    CHECK(sequencerCurrentBPM() == 150,                   "…and the early bar sets the tempo (150 BPM)");
    sequencerStop();
}

// Rows raced through on the way to a WAIT count in the tempo: a half-bar early
// hit on a mid-block WAIT sets the new tempo in one go.
static void test_forward_snap_counts_skipped_rows() {
    printf("\ntest_forward_snap_counts_skipped_rows\n");
    Song* song = buildFollowSong();
    putNote(song, 0, 8, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    _mockMs = 1000; sequencerStart(); sequencerTick();
    tap(48);
    runUntil(1000 + 800);                               // half a bar at 150 BPM; the band is at row ~6
    tap(48);
    CHECK(_test_getRow() == 9,          "snapped forward to the row-8 WAIT");
    CHECK(sequencerCurrentBPM() == 150, "tempo 150 straight away (skipped rows counted)");
    sequencerStop();
}

static void test_forward_notes_outside_the_range() {
    printf("\ntest_forward_notes_outside_the_range\n");
    Song* song = buildPlainSong();
    sampleMockReset();
    song->midiInChannel = 1;
    song->midiInNoteMin = 48; song->midiInNoteMax = 72;
    song->flags = SONG_FLAG_MIDI_CLOCK;
    CHECK(songFwdChannel(*song) == 0,            "older songs (flag bits 1-5 clear) forward nothing");

    _mockUartTxLen = 0;
    midiInNoteOn(30, 90);
    CHECK(_mockUartTxLen == 0 && gStepInCalls == 1, "OFF: an out-of-range key is step input as before");

    songSetFwdChannel(*song, 11);
    CHECK(songFwdChannel(*song) == 11 && (song->flags & SONG_FLAG_MIDI_CLOCK), "channel 11 stored beside the MIDI clock bit");
    _mockUartTxLen = 0;
    midiInNoteOn(30, 5);
    { uint8_t m[] = { 0x9A, 30, 5 }; CHECK(txHas(m, 3), "below the range: out on channel 11, even played softly"); }
    CHECK(gStepInCalls == 1,                     "…and not step input");
    _mockUartTxLen = 0;
    midiInNoteOn(60, 90);
    CHECK(_mockUartTxLen == 0 && gStepInCalls == 2, "in range: not forwarded, step input as before");
    midiInNoteOn(100, 90);
    { uint8_t m[] = { 100, 90 }; CHECK(txHas(m, 2), "above the range: forwarded too"); }
    { uint8_t m[] = { 0x91, 31, 90 }; midiIn(m, 3); }
    { uint8_t m[] = { 31, 90 }; CHECK(!txHas(m, 2), "another MIDI-in channel: not forwarded"); }

    songSetFwdChannel(*song, 0);                 // setting changed while 30 is held
    _mockUartTxLen = 0;
    midiInNoteOff(30);
    { uint8_t m[] = { 30, 0 };   // running status: channel 11's note-on was the last status out
      CHECK(_mockUartTxLen == 2 && txHas(m, 2), "the release still goes to channel 11"); }
    _mockUartTxLen = 0;
    midiInNoteOff(30);
    CHECK(_mockUartTxLen == 0,                   "a second release sends nothing");
    sampleMockDone();
}

// The lease runs out by itself if the client stops renewing it.
static void test_sample_keys_lease_expires() {
    printf("\ntest_sample_keys_lease_expires\n");
    buildPlainSong();
    sampleMockReset();
    _mockMs = 1000;
    sequencerSampleKeys(7);
    _mockMs = 1000 + SAMPLE_KEYS_LEASE_MS - 1;
    CHECK(sequencerSampleKeysId() == 7, "lease still live just inside the window");
    sequencerSampleKeys(7);                      // renewal restarts the clock
    _mockMs += SAMPLE_KEYS_LEASE_MS - 1;
    midiInNoteOn(60, 90);
    CHECK(_mockRamPlays == 1,           "renewed lease: keys still play the sample");
    midiInNoteOff(60);
    _mockMs += 2;                                // now past the renewed lease
    midiInNoteOn(60, 90);
    CHECK(_mockRamPlays == 1 && gStepInCalls == 1, "expired: the key is step input again");
    CHECK(sequencerSampleKeysId() == 0, "and the lease reports off");
    sampleMockDone();
}

// With a sample on the keys, a running song gets both: the key is still the
// performer's cue, and it plays the sample — and its release stops that note.
// Pads play over the song too.
static void test_sample_keys_and_pads_over_a_running_song() {
    printf("\ntest_sample_keys_and_pads_over_a_running_song\n");
    Song* song = buildPlainSong();
    putNote(song, 0, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);     // waits at row 0 for any key
    song->midiInNoteMin = 0; song->midiInNoteMax = 127;           // every key is in the cue range
    sampleMockReset();
    _mockMs = 0;
    sequencerSampleKeys(7);
    sequencerStart();
    sequencerTick();
    CHECK(_test_isWaiting(), "the song is waiting on its cue");
    midiInNoteOn(60, 90);
    CHECK(_mockRamPlays == 1 && _mockRamId == 7, "running: the key plays the sample");
    CHECK(!_test_isWaiting(),                    "…and is still the song's cue");
    midiInNoteOff(60);
    CHECK(_mockVoiceStops == 1,                  "releasing the key stops its note, song running or not");

    sequencerSamplePlay(7, 60);
    CHECK(_mockRamPlays == 2, "running: a pad plays too");
    midiInNoteOff(60);
    CHECK(_mockVoiceStops == 1, "a pad has no key: a note-off for 60 doesn't cut it");
    midiInNoteOn(64, 90);                        // a held key…
    sequencerSamplePadsStop();
    CHECK(_mockVoiceStops >= 3 && _mockStopAlls == 0,
          "running: STOP releases the page's pad and key voices, not the whole player");
    sequencerStop();
    sequencerSamplePlay(7, 60);
    CHECK(_mockRamPlays == 4, "stopped: the pad plays too");
    sequencerSamplePadsStop();
    CHECK(_mockStopAlls == 1, "stopped: STOP silences the whole player");
    sampleMockDone();
}

// A key whose (uncached) sample was streaming: once the song takes the stream
// for one of its own samples, that key's release must not cut the song's.
static void test_key_release_does_not_cut_a_song_stream() {
    printf("\ntest_key_release_does_not_cut_a_song_stream\n");
    Song* song = buildPlainSong();
    sampleMockReset();
    _mockRamCached = false;                      // everything streams
    _mockHaveFiles = true;
    song->columns[3].midiChannel = SFX_CHANNEL;
    song->columns[3].program     = 5;
    song->columns[3].volume      = 127;
    putNote(song, 0, 2, 3, makeNote(0, 4));      // the song streams sample 5 at row 2
    _mockMs = 0;
    sequencerSampleKeys(9);
    sequencerStart();
    sequencerTick();
    midiInNoteOn(60, 90);
    CHECK(_mockStreamPlays == 1, "the key's sample streams");
    for (int i = 0; i < 2; i++) { _mockMs = _test_getNextRowMs(); sequencerTick(); }
    CHECK(_mockStreamPlays == 2, "the song's sample takes the stream at row 2");
    midiInNoteOff(60);
    CHECK(_mockStreamStops == 0, "releasing the key leaves the song's stream alone");
    midiInNoteOn(62, 90);
    midiInNoteOff(62);
    CHECK(_mockStreamPlays == 3 && _mockStreamStops == 1, "a fresh key still starts and stops its own");
    sequencerStop();
    sampleMockDone();
}

// A streamed sample is mono, last-note priority: a second key takes over, and
// letting go of it brings back the most recent key still held (from the top,
// at its pitch).  Letting go of an older key changes nothing.
static void test_streamed_keys_fall_back_to_a_held_key() {
    printf("\ntest_streamed_keys_fall_back_to_a_held_key\n");
    buildPlainSong();
    sampleMockReset();
    _mockRamCached = false;                      // too big for the cache: it streams
    _mockHaveFiles = true;
    _mockMs = 1000;
    sequencerSampleKeys(9);

    midiInNoteOn(60, 100);
    midiInNoteOn(64, 100);
    CHECK(_mockStreamPlays == 2 && near(_mockStreamPitch, 4.0f), "the second key takes the stream");
    midiInNoteOff(64);
    CHECK(_mockStreamPlays == 3 && near(_mockStreamPitch, 0.0f) && _mockStreamStops == 0,
          "letting it go plays the first key again");
    midiInNoteOff(60);
    CHECK(_mockStreamPlays == 3 && _mockStreamStops == 1, "letting go of the last key stops it");

    midiInNoteOn(60, 100);
    midiInNoteOn(64, 100);
    midiInNoteOn(67, 100);                       // 4, 5, 6
    midiInNoteOff(60);
    CHECK(_mockStreamPlays == 6 && _mockStreamStops == 1, "letting go of an older key changes nothing");
    midiInNoteOff(67);
    CHECK(_mockStreamPlays == 7 && near(_mockStreamPitch, 4.0f), "...the newest key still held comes back");
    midiInNoteOn(64, 0);                         // velocity-0 note-off
    CHECK(_mockStreamPlays == 7 && _mockStreamStops == 2, "and the last one's release stops it");

    midiInNoteOn(60, 100);
    midiInNoteOn(64, 100);
    sequencerSamplePadsStop();                   // the page's STOP
    int plays = _mockStreamPlays;
    midiInNoteOff(64);
    CHECK(_mockStreamPlays == plays, "after STOP no held key comes back");
    midiInNoteOff(60);
    sampleMockDone();
}

// An uncached pad sample takes the single SD stream.  The song column whose
// streamed sample it replaced must not cut it with its own note-off, and the
// pads' STOP must stop it; once the song takes the stream back, the pads' STOP
// leaves it alone.
static void test_pad_on_the_stream_while_running() {
    printf("\ntest_pad_on_the_stream_while_running\n");
    Song* song = buildPlainSong();
    sampleMockReset();
    _mockRamCached = false;                      // nothing preloaded: everything streams
    _mockHaveFiles = true;
    song->columns[3].midiChannel = SFX_CHANNEL;
    song->columns[3].program     = 5;
    song->columns[3].volume      = 127;
    putNote(song, 0, 0, 3, makeNote(0, 4));      // row 0: the song streams sample 5
    putNote(song, 0, 2, 3, NOTE_OFF);            // row 2: and stops it
    putNote(song, 0, 4, 3, makeNote(0, 4));      // row 4: streams it again
    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    CHECK(_mockStreamPlays == 1, "song starts its streamed sample");

    sequencerSamplePlay(9, 60);                  // pad: takes the stream
    CHECK(_mockStreamPlays == 2, "pad sample streams (replacing the song's)");
    uint32_t rowMs = _test_getNextRowMs();       // step to row 2 (the column's OFF)
    for (int i = 0; i < 2; i++) { _mockMs = _test_getNextRowMs(); sequencerTick(); }
    CHECK(_test_getRow() >= 2 && _mockStreamStops == 0,
          "the column's note-off does not cut the pad's stream");
    (void)rowMs;

    sequencerSamplePadsStop();
    CHECK(_mockStreamStops == 1 && _mockStopAlls == 0, "pads' STOP stops the pad's stream");

    for (int i = 0; i < 2; i++) { _mockMs = _test_getNextRowMs(); sequencerTick(); }
    CHECK(_mockStreamPlays == 3, "song streams its sample again at row 4");
    sequencerSamplePadsStop();
    CHECK(_mockStreamStops == 1, "pads' STOP now leaves the song's stream alone");
    sequencerStop();
    sampleMockDone();
}

// VEL OFF in the sample editor: a key plays the sample at its own level,
// however hard it is struck.  Other samples still follow velocity.
static void test_sample_velocity_switch() {
    printf("\ntest_sample_velocity_switch\n");
    buildPlainSong();
    sampleMockReset();
    _mockTrim.id = 7; _mockTrim.velOff = 1;
    _mockMs = 1000;

    sequencerSampleKeys(7);
    midiInNoteOn(60, 20);
    CHECK(_mockRamPlays == 1 && _mockRamVol == 127, "soft key: the sample's own level");
    midiInNoteOff(60);
    midiInNoteOn(60, 127);
    CHECK(_mockRamVol == 127,                       "hard key: no boost either");
    midiInNoteOff(60);

    sequencerSampleKeys(8);                         // no metadata: velocity on
    midiInNoteOn(60, 127);
    CHECK(_mockRamId == 8 && _mockRamVol == 161,    "another sample still follows velocity");
    midiInNoteOff(60);
    sequencerSampleKeys(0);
    sampleMockDone();
}

// The sample's own TUNE applies wherever it plays, on top of a column's TUNE.
static void test_sample_tune_adds_to_pitch() {
    printf("\ntest_sample_tune_adds_to_pitch\n");
    Song* song = buildPlainSong();
    sampleMockReset();
    _mockTrim.id = 7; _mockTrim.tuneCents = -150;
    _mockMs = 1000;

    sequencerSamplePlay(7, 60);
    CHECK(near(_mockRamPitch, -1.5f), "pad: native pitch + the sample's TUNE");
    CHECK(_mockRamVol == 127,         "a pad is always full level");
    sequencerSamplePlay(8, 60);
    CHECK(near(_mockRamPitch, 0.0f),  "another sample is untouched");

    song->columns[3].midiChannel  = SFX_CHANNEL;
    song->columns[3].program      = 7;
    song->columns[3].volume       = 127;
    song->columns[3].sfxTuneCents = 50;
    sequencerAuditionRawNote(SFX_CHANNEL, 62, 100, 3);
    CHECK(near(_mockRamPitch, 2.0f - 1.5f + 0.5f), "column audition: key + sample TUNE + column TUNE");

    putNote(song, 0, 0, 3, makeNote(0, 4));      // C-4 = the sample's root note
    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    CHECK(near(_mockRamPitch, -1.5f + 0.5f), "song: a C-4 cell plays at sample TUNE + column TUNE");
    sequencerStop();
    sampleMockDone();
}

// ── Block switch inside the snap cooldown ────────────────────────────────────

// A stray key caught just BEFORE the key that switches block: the stray one
// takes effect and opens the fumble window, then the real one arrives inside
// it.  The switch must still play the new block's first row — here that row carries an
// OFF for the column the old block left sounding.  (It used to move to the new
// block and then sit waiting on its row 0, so the OFF never went out and the
// note hung until the next key.)
static void test_block_switch_inside_cooldown_plays_new_block() {
    printf("\ntest_block_switch_inside_cooldown_plays_new_block\n");
    Song* song = buildPlainSong();                          // col 1 = ch 1, col 2 = ch 2
    uint8_t n = makeNote(0, 4);
    putNote(song, 0, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 0, 0, 1, n);                              // block 0 row 0: note on col 1
    song->patterns[0].inputNotes[8].switchMode   = BlockSwitch::TOP;   // G# → block 1
    song->patterns[0].inputNotes[8].switchTarget = 1;
    putNote(song, 1, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 1, 0, 1, NOTE_OFF);                       // block 1 row 0: OFF on col 1
    putNote(song, 1, 0, 2, n);                              //               note on col 2

    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    txReset();                                              // count only what follows                                        // halts on block 0 row 0
    _mockMs = 100;
    _test_onPerformerNote(69);                              // stray A: resolves the ANY wait
    CHECK(noteOns(0, midiOf(n)) == 1,  "stray note played block 0 row 0 (col 1 sounding)");
    _mockMs = 110;                                          // well inside the cooldown
    _test_onPerformerNote(68);                              // G#: the intended block switch
    CHECK(_test_getPattern() == 1,     "switched to block 1");
    CHECK(!_test_isWaiting(),          "not left waiting on the new block's row 0");
    CHECK(noteOffs(0, midiOf(n)) == 1, "new block's row 0 OFF silenced col 1");
    CHECK(noteOns(1, midiOf(n)) == 1,  "new block's row 0 note played on col 2");
    CHECK(_test_getRow() == 1,         "moved on to row 1 of the new block");
}

// The bounce of a key that restarts its OWN block: inside the cooldown it is
// ignored, rather than rewinding to a row 0 that will not be played.
static void test_same_block_restart_bounce_is_ignored() {
    printf("\ntest_same_block_restart_bounce_is_ignored\n");
    Song* song = buildPlainSong();
    uint8_t n = makeNote(0, 4);
    putNote(song, 0, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 0, 0, 1, n);
    putNote(song, 0, 1, 1, NOTE_OFF);                       // row 1: OFF
    song->patterns[0].inputNotes[0].switchMode   = BlockSwitch::TOP;   // C → top of block 0
    song->patterns[0].inputNotes[0].switchTarget = 0;

    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    txReset();                                              // count only what follows
    _mockMs = 100;
    _test_onPerformerNote(60);                              // C: restart + play row 0
    CHECK(_test_getRow() == 1 && !_test_isWaiting(), "row 0 played, on to row 1");
    _mockMs = 110;
    _test_onPerformerNote(60);                              // key bounce
    CHECK(_test_getRow() == 1 && !_test_isWaiting(), "bounce did not rewind the block");
    CHECK(noteOns(0, midiOf(n)) == 1,  "row 0 note was not retriggered");
    tickNextRow();
    CHECK(noteOffs(0, midiOf(n)) == 1, "row 1 OFF still plays");

    // Outside the cooldown the same key does restart the block.
    _mockMs += 400;
    _test_onPerformerNote(60);
    CHECK(noteOns(0, midiOf(n)) == 2,  "after the cooldown the key restarts the block again");
}

// ── Fumble rule: the last key counts ─────────────────────────────────────────

// Two blocks in the shape of the real song that prompted this: in block 0, G
// plays on (it is the WAIT note) and A-flat leads to block 1, whose first row
// silences column 1 and starts a note on column 2.
static Song* buildFumbleSong() {
    Song* song = buildPlainSong();                          // col 1 = ch 1, col 2 = ch 2
    uint8_t G = makeNote(7, 4), n = makeNote(0, 4);
    putNote(song, 0, 0, INPUT_COLUMN, G, EFFECT_WAIT);
    putNote(song, 0, 0, 1, n);
    putNote(song, 0, 1, 1, NOTE_OFF);
    putNote(song, 0, 4, INPUT_COLUMN, G, EFFECT_WAIT);
    putNote(song, 0, 4, 1, n);
    putNote(song, 0, 5, 1, NOTE_OFF);
    song->patterns[0].inputNotes[8].switchMode   = BlockSwitch::TOP;   // A-flat → block 1
    song->patterns[0].inputNotes[8].switchTarget = 1;
    putNote(song, 1, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 1, 0, 1, NOTE_OFF);
    putNote(song, 1, 0, 2, n);
    return song;
}

// Play block 0 up to its second WAIT (row 4) and stop there, capture cleared.
static void fumbleSongToRow4() {
    _mockMs = 0;
    sequencerStart();
    sequencerTick();                                        // halts on row 0
    _mockMs = 100;
    _test_onPerformerNote(67);                              // G: row 0
    for (int i = 0; i < 4; i++) tickNextRow();              // rows 1..3, then halts on row 4
    _mockMs += 300;                                         // well clear of the first fumble window
    txReset();
}

static void test_fumble_last_key_counts_stray_switch_then_real_key() {
    printf("\ntest_fumble_last_key_counts_stray_switch_then_real_key\n");
    buildFumbleSong();
    uint8_t n = makeNote(0, 4);
    fumbleSongToRow4();
    CHECK(_test_isWaiting() && _test_getRow() == 4 && _test_getPattern() == 0, "waiting on block 0 row 4");

    _test_onPerformerNote(68);                              // A-flat (the slip): block 1 starts
    CHECK(_test_getPattern() == 1,     "A-flat alone would take us to block 1");
    CHECK(noteOns(1, midiOf(n)) == 1,  "…and block 1's row 0 has sounded on col 2");
    _mockMs += 10;
    _test_onPerformerNote(67);                              // G (what was meant)
    CHECK(_test_getPattern() == 0,     "G straight after: back in block 0");
    CHECK(_test_getRow() == 5 && !_test_isWaiting(), "block 0's row 4 was played, now on row 5");
    CHECK(noteOns(0, midiOf(n)) == 1,  "row 4's note sounded on col 1");
    CHECK(noteOffs(1, midiOf(n)) == 1, "the note the slip started on col 2 was silenced");
    // (the snap re-derived the tempo from the long gap before it, so a row is
    // now longer than ROW_MS — step until row 5 has gone)
    for (int i = 0; i < 6 && _test_getRow() == 5; i++) tickNextRow();
    CHECK(_test_getRow() == 6,         "block 0 carries on to row 6");
    CHECK(noteOffs(0, midiOf(n)) == 1, "…having played row 5's OFF");
}

static void test_fumble_last_key_counts_real_key_then_switch() {
    printf("\ntest_fumble_last_key_counts_real_key_then_switch\n");
    buildFumbleSong();
    uint8_t n = makeNote(0, 4);
    fumbleSongToRow4();
    _test_onPerformerNote(67);                              // G: row 4 plays (col 1 sounding)
    CHECK(_test_getPattern() == 0 && _test_getRow() == 5, "G played block 0 row 4");
    _mockMs += 10;
    _test_onPerformerNote(68);                              // A-flat: the last key
    CHECK(_test_getPattern() == 1,     "A-flat straight after: block 1");
    CHECK(_test_getRow() == 1 && !_test_isWaiting(), "block 1's row 0 was played");
    CHECK(noteOffs(0, midiOf(n)) == 1, "col 1 silenced (block 1's row 0 OFF)");
    CHECK(noteOns(1, midiOf(n)) == 1,  "block 1's row 0 note sounded on col 2");
}

static void test_fumble_third_key_is_judged_from_the_start() {
    printf("\ntest_fumble_third_key_is_judged_from_the_start\n");
    buildFumbleSong();
    fumbleSongToRow4();
    _test_onPerformerNote(68);  _mockMs += 8;               // A-flat → block 1
    _test_onPerformerNote(67);  _mockMs += 8;               // G      → back to block 0
    CHECK(_test_getPattern() == 0,     "after A-flat, G: block 0");
    _test_onPerformerNote(68);                              // A-flat again: it is the last key
    CHECK(_test_getPattern() == 1 && _test_getRow() == 1, "after A-flat, G, A-flat: block 1, row 0 played");
}

static void test_fumble_wrong_note_after_does_not_undo() {
    printf("\ntest_fumble_wrong_note_after_does_not_undo\n");
    buildFumbleSong();
    uint8_t n = makeNote(0, 4);
    fumbleSongToRow4();
    _test_onPerformerNote(67);                              // G: row 4 plays
    _mockMs += 10;
    _test_onPerformerNote(66);                              // F-sharp brushed: means nothing here
    CHECK(_test_getPattern() == 0 && _test_getRow() == 5 && !_test_isWaiting(), "G still stands");
    CHECK(noteOns(0, midiOf(n)) == 1 && noteOffs(0, midiOf(n)) == 0, "nothing replayed or cut");
}

static void test_fumble_chord_on_any_cue_plays_once() {
    printf("\ntest_fumble_chord_on_any_cue_plays_once\n");
    Song* song = buildPlainSong();
    uint8_t n = makeNote(0, 4);
    putNote(song, 0, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 0, 0, 1, n);
    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    txReset();
    _mockMs = 100; _test_onPerformerNote(60);               // C
    _mockMs += 6;  _test_onPerformerNote(64);               // E  — same cue, same result
    _mockMs += 6;  _test_onPerformerNote(67);               // G
    CHECK(noteOns(0, midiOf(n)) == 1,  "a chord on an any-note cue plays the row once");
    CHECK(_test_getRow() == 1,         "and advances one row");
}

// The owner's confirming scenario: block A sends F to block B and G to block C,
// anything else stays.  The performer fumbles E, F, G → must end on block C.
// (Blocks A/B/C are patterns 0/1/2 here.)  Run twice: with E meaning something
// in block A (an any-note cue it resolves) and with E meaning nothing there.
static Song* buildThreeWaySong(bool anyCueInBlockA) {
    Song* song = buildPlainSong();
    uint8_t n = makeNote(0, 4);
    song->numPatterns = 3;
    song->patterns[2].length = 8;
    for (int i = 0; i < 12; i++) {
        song->patterns[2].inputNotes[i].switchMode      = BlockSwitch::STAY;
        song->patterns[2].inputNotes[i].transposeAction = TransposeAction::KEEP;
    }
    song->columns[3].midiChannel = 3; song->columns[3].volume = 100;
    if (anyCueInBlockA) putNote(song, 0, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 0, 0, 1, n);                                          // block A sounds on ch 1
    song->patterns[0].inputNotes[5].switchMode   = BlockSwitch::TOP;    // F → block B
    song->patterns[0].inputNotes[5].switchTarget = 1;
    song->patterns[0].inputNotes[7].switchMode   = BlockSwitch::TOP;    // G → block C
    song->patterns[0].inputNotes[7].switchTarget = 2;
    putNote(song, 1, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 1, 0, 2, n);                                          // block B sounds on ch 2
    putNote(song, 2, 0, INPUT_COLUMN, NOTE_ANY, EFFECT_WAIT);
    putNote(song, 2, 0, 3, n);                                          // block C sounds on ch 3
    return song;
}

static void fumbleEFG(bool anyCueInBlockA, const uint8_t keys[3], uint8_t expectPattern, const char* what) {
    buildThreeWaySong(anyCueInBlockA);
    uint8_t n = makeNote(0, 4);
    _mockMs = 0;
    sequencerStart();
    sequencerTick();
    _mockMs = 100; txReset();
    for (int i = 0; i < 3; i++) { _test_onPerformerNote(keys[i]); _mockMs += 8; }
    CHECK(_test_getPattern() == expectPattern, what);
    if (expectPattern == 2) {
        CHECK(noteOns(2, midiOf(n)) == 1,                       "   block C's first row sounded");
        CHECK(noteOns(1, midiOf(n)) == noteOffs(1, midiOf(n)),  "   nothing from block B left sounding");
    }
    sequencerStop();
}

static void test_fumble_e_f_g_lands_on_g_block() {
    printf("\ntest_fumble_e_f_g_lands_on_g_block\n");
    const uint8_t EFG[3] = { 64, 65, 67 }, EGF[3] = { 64, 67, 65 }, GFE[3] = { 67, 65, 64 };
    fumbleEFG(true,  EFG, 2, "E, F, G (E resolves a cue in block A)  → block C");
    fumbleEFG(false, EFG, 2, "E, F, G (E means nothing in block A)   → block C");
    fumbleEFG(true,  EGF, 1, "E, G, F                                → block B (F was last)");
    fumbleEFG(false, GFE, 1, "G, F, E where E means nothing          → block B (E is ignored, F stands)");
    fumbleEFG(true,  GFE, 0, "G, F, E where E resolves block A's cue → block A (E was last)");
}

// ── Preview loop (the editors) ───────────────────────────────────────────────

// The drum editor's loop, played by the server: every drum column's hit on a
// row sounds (muted ones too — the editor shows no mutes), a melodic column
// stays silent, rows keep the time given however long the MIDI takes, and a
// retime keeps the loop's place.
static void test_drum_preview_loop() {
    printf("\ntest_drum_preview_loop\n");
    Song* song = buildPlainSong();                          // col 1 = ch 1, col 2 = ch 2
    song->columns[3].midiChannel = DRUM_MIDI_CHANNEL; song->columns[3].volume = 100;
    song->columns[4].midiChannel = DRUM_MIDI_CHANNEL; song->columns[4].volume = 100;
    song->columns[4].mute = 1;
    const uint8_t KICK = 36 - 11, SNARE = 38 - 11, C = makeNote(0, 4);
    putNote(song, 0, 0, 3, KICK);
    putNote(song, 0, 0, 4, SNARE);
    putNote(song, 0, 0, 1, C);
    putNote(song, 0, 2, 3, KICK);
    _mockMs = 0;
    sequencerStop();
    txReset();
    midiCost(320);                                           // DIN speed: rows cost time

    sequencerStartPreview(0, PREVIEW_COL_DRUMS, 100);
    sequencerTick();
    CHECK(noteOns(9, 36) == 1 && noteOns(9, 38) == 1,        "both drum hits on row 0 sound, the muted one too");
    CHECK(noteOns(0, midiOf(C)) == 0,                        "the melodic column is not in the drum loop");
    CHECK(seqPreviewNextMs == 100,                           "the next row is due 100 ms after the last, MIDI time included");

    _mockMs = 100; gMidiCostFrom = _mockUartTxTotal; sequencerTick();   // row 1
    _mockMs = 200; gMidiCostFrom = _mockUartTxTotal; sequencerTick();   // row 2
    CHECK(noteOns(9, 36) == 2,                               "row 2's kick plays on time");
    CHECK(seqPreviewRow == 3,                                "the loop is at row 3");

    sequencerStartPreview(0, PREVIEW_COL_DRUMS, 50, PREVIEW_KEEP_ROW);
    CHECK(seqPreview && seqPreviewRow == 3 && seqPreviewRowMs == 50,
                                                             "a retime keeps the loop's place");
    _mockMs = 300; gMidiCostFrom = _mockUartTxTotal; sequencerTick();   // row 3, then 50 ms rows
    CHECK(seqPreviewNextMs == 350,                           "...and the new tempo takes over");

    sequencerStopPreview();
    CHECK(!seqPreview,                                       "STOP ends the loop");
    sequencerStartPreview(0, PREVIEW_COL_DRUMS, 50, PREVIEW_KEEP_ROW);
    CHECK(seqPreview && seqPreviewRow == 0,                  "a retime with no loop playing starts one from the top");
    sequencerStopPreview();
    midiCost(0);
}

// The organ as a drum machine: the loop grabs it and plays its drum columns.
static void test_drum_preview_loop_on_the_organ() {
    printf("\ntest_drum_preview_loop_on_the_organ\n");
    Song* song = buildPlainSong();
    song->organ.flags = 1;
    song->organ.voice = ORGAN_VOICE_808;
    song->columns[3].midiChannel = ORGAN_CHANNEL;
    putNote(song, 0, 0, 3, 36 - 11);
    _mockMs = 0;
    sequencerStop();
    _mockOrganActive = false;
    int before = _mockOrganOnCount;
    sequencerStartPreview(0, PREVIEW_COL_DRUMS, 100);
    sequencerTick();
    CHECK(_mockOrganActive,                                  "the loop takes the organ");
    CHECK(_mockOrganOnCount == before + 1,                   "the organ drum column's hit plays");
    sequencerStopPreview();
    CHECK(!_mockOrganActive,                                 "STOP hands the organ back");
}

int main() {
    printf("=== Sequencer WAIT/SYNC unit tests ===\n");
    test_wait_resolves_current_row_only();
    test_sequential_waits_not_skipped();
    test_wrong_pitch_does_not_resolve_wait();
    test_sync_rule2_snap_one_row_before();
    test_sync_rule1_extends_row();
    test_sync_rule2_does_not_update_bpm();
    test_sync_far_ahead_ignored();
    test_preresolve_wait_while_running();
    test_fumble_double_note_ignored();
    test_passed_sync_does_not_snap_backward();
    test_passed_sync_does_not_block_later_wait();
    test_pass_swallows_matching_note();
    test_consumed_pass_lets_next_note_reach_wait();
    test_passed_pass_does_not_consume();
    test_avrg_sets_bpm_to_mean_of_recent_4();
    test_avrg_handles_partial_history();
    test_avrg_no_op_when_history_empty();
    test_avrg_keeps_only_last_4();
    test_transpose_applied_unconditionally();
    test_wait_timeout_resets_to_top();
    test_wait_timeout_silences_notes();
    test_row_clock_survives_millis_wrap();
    test_snap_cooldown_survives_millis_wrap();
    test_noteset_unplayed_row_plays();
    test_noteset_delete_cursor_node();
    test_noteset_other_pattern_and_bounds();
    test_noteset_while_stopped_then_resume();
    test_midi_note_zero_gets_note_off();
    test_ffff_stop_defers_only_the_organ_release();
    test_key_change_after_row0_cue_plays_row0();
    test_organ_steps_aside_for_samples();
    test_wait_on_last_row_then_next_pass_plays();
    test_block_switch_inside_cooldown_plays_new_block();
    test_drum_preview_loop();
    test_drum_preview_loop_on_the_organ();
    test_same_block_restart_bounce_is_ignored();
    test_fumble_last_key_counts_stray_switch_then_real_key();
    test_fumble_last_key_counts_real_key_then_switch();
    test_fumble_third_key_is_judged_from_the_start();
    test_fumble_wrong_note_after_does_not_undo();
    test_fumble_chord_on_any_cue_plays_once();
    test_fumble_e_f_g_lands_on_g_block();
    test_pan_effect_sends_cc10();
    test_pan_effect_ignored_where_it_does_not_apply();
    test_fm1_setup_waits_for_stop();
    test_pan_effect_on_organ_columns();
    test_sample_keys_play_the_sample_not_step_input();
    test_sample_keys_lease_expires();
    test_forward_notes_outside_the_range();
    test_tempo_follows_through_chord_changes();
    test_early_downbeat_takes_the_next_pass();
    test_mid_bar_key_restarts_the_bar();
    test_pasa_keeps_mid_bar_keys_in_the_groove();
    test_next_pass_wait_not_on_row_0();
    test_rows_on_the_way_play_in_order();
    test_race_from_past_the_end_of_a_shorter_block();
    test_cue_beyond_the_block_length_is_ignored();
    test_stop_on_the_way_stops_the_song();
    test_sweet_dreams_riff_evenly_spaced();
    test_forward_snap_counts_skipped_rows();
    test_sample_keys_and_pads_over_a_running_song();
    test_key_release_does_not_cut_a_song_stream();
    test_streamed_keys_fall_back_to_a_held_key();
    test_pad_on_the_stream_while_running();
    test_sample_tune_adds_to_pitch();
    test_sample_velocity_switch();
    test_scrub_sounds_each_row();
    printf("\n%d passed, %d failed\n", gPassed, gFailed);
    return gFailed > 0 ? 1 : 0;
}

#endif // ARDUINO
