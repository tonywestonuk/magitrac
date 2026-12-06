#pragma once
#include <Arduino.h>
#include "EPD_Painter_Adafruit.h"
#include "gt911_lite.h"
#include "TrackerData.h"
#include "UIHelpers.h"
#include "HoldRepeat.h"
#include "MidiNotePicker.h"

// ── SongConfigPage — BPM + MIDI IN + SLOT ENABLE settings ───────────────────
//
//  y=  0  ┌─ Header: [MIDI CLK]  "SONG SETTINGS"  [HOME]  (50px)
//  y= 50  ├─ "BPM" strip (30px)
//  y= 80  ├─ INITIAL / MIN / MAX names (36px)
//  y=116  ├─ [-] value [+] under each name (60px)
//  y=176  ├─ "MIDI IN" strip (30px)
//  y=206  ├─ CHANNEL / NOTE LOW / NOTE HIGH / OTHER NOTES TO names (36px)
//  y=242  ├─ steppers / note buttons under each name (60px)
//  y=302  ├─ "SLOT ENABLE" strip (30px)
//  y=332  ├─ 4 toggle buttons: [A] [B] [C] [D]  (90px)
//  y=422  ├─ transpose-channel strip (30px)
//  y=452  ├─ 16 toggle buttons: [1]..[16]  (80px)
//  y=532  └─

// ── Shared header ─────────────────────────────────────────────────────────────
static const int SC_HDR_H       = 50;
static const int SC_HOME_X      = 830;
static const int SC_HOME_W      = 130;
// MIDI-clock toggle sits on the LEFT of the header (clear of the centred title
// and the right-edge HOME).  Dim when off, lit white when on.
static const int SC_CLK_X       = 15;
static const int SC_CLK_Y       = 6;
static const int SC_CLK_W       = 230;
static const int SC_CLK_H       = SC_HDR_H - 12;

// ── Shared section geometry ───────────────────────────────────────────────────
static const int SC_STRIP_H     = 30;    // grey section-title strip
static const int SC_NAME_H      = 36;    // row of field names
static const int SC_SEL_H       = 60;    // row of controls under the names
static const int SC_FIELDS_H    = SC_NAME_H + SC_SEL_H;
static const int SC_BTN_H       = 50;

// ── BPM section: 3 fields, a third of the width each ─────────────────────────
static const int SC_BPM_LBL_Y   = SC_HDR_H;
static const int SC_BPM_Y       = SC_BPM_LBL_Y + SC_STRIP_H;     // 80
static const int SC_BPM_SEL_Y   = SC_BPM_Y + SC_NAME_H;          // 116
static const int SC_NUM_BPM     = 3;
static const int SC_BPM_COL_W   = 960 / SC_NUM_BPM;              // 320
static const int SC_BPM_BTN_W   = 80;
static const int SC_BPM_GAP     = 8;
static const int SC_BPM_VAL_W   = 120;

// ── MIDI IN section: 4 fields (OTHER NOTES TO gets the widest column) ────────
static const int SC_MI_LBL_Y    = SC_BPM_Y + SC_FIELDS_H;        // 176
static const int SC_MI_Y        = SC_MI_LBL_Y + SC_STRIP_H;      // 206
static const int SC_MI_SEL_Y    = SC_MI_Y + SC_NAME_H;           // 242
static const int SC_NUM_MI      = 4;   // CHANNEL, NOTE LOW, NOTE HIGH, OTHER NOTES TO
static const int SC_MI_FWD      = 3;   // the forward-channel field (a stepper, like CHANNEL)
static const int SC_MI_BTN_W    = 60;
static const int SC_MI_GAP      = 6;
static const int SC_MI_VAL_W    = 76;

// ── SLOT ENABLE section ───────────────────────────────────────────────────────
static const int SC_SL_LBL_Y    = SC_MI_Y + SC_FIELDS_H;         // 302
static const int SC_SL_Y        = SC_SL_LBL_Y + SC_STRIP_H;      // 332
static const int SC_SL_H        = 90;
static const int SC_SL_BTN_W    = 160;
static const int SC_SL_BTN_H    = 70;
static const int SC_SL_GAP      = 20;
static const int SC_SL_COUNT    = 4;
// Centred horizontally: total = 4*160 + 3*20 = 700, margin = (960-700)/2 = 130
static const int SC_SL_X0       = 130;

// ── TRANSPOSE CHANNELS section ────────────────────────────────────────────────
// 16 toggle buttons (1..16) — one per MIDI channel.  On = follows performer
// transpose; off = fixed pitch.  Default disables ch 10 (drums).
static const int SC_TR_LBL_Y    = SC_SL_Y + SC_SL_H;             // 422
static const int SC_TR_Y        = SC_TR_LBL_Y + SC_STRIP_H;      // 452
static const int SC_TR_H        = 80;
static const int SC_TR_BTN_W    = 54;
static const int SC_TR_BTN_H    = 60;
static const int SC_TR_GAP      = 4;
static const int SC_TR_COUNT    = 16;
// Centred: total = 16*54 + 15*4 = 924, margin = (960-924)/2 = 18
static const int SC_TR_X0       = 18;

// ── Class ─────────────────────────────────────────────────────────────────────

class SongConfigPage {
public:
    SongConfigPage(EPD_PainterAdafruit& display, GT911_Lite& touch,
                   Song& song);

    void open();
    void draw();
    bool poll();         // returns true when HOME tapped

    bool patchPending() const { return _patchPending; }

    // The song's BPM changed underneath (FM-1 panel): repaint it.
    void refreshBpm();
    void clearPatch()         { _patchPending = false; }

private:
    EPD_PainterAdafruit& _d;
    GT911_Lite&          _touch;
    Song&                _song;
    bool                 _wasDown;
    bool                 _patchPending; // set whenever any song config value changes

    HoldRepeat _hold;  // type: 1=BPM, 2=MIDIIN

    // Note picker overlay — opened by tapping NOTE LOW / NOTE HIGH row.
    MidiNotePicker _picker;
    int            _pickerField = -1;  // -1 = inactive, 1 = NOTE LOW, 2 = NOTE HIGH

    void drawPage0();
    void drawHeader();
    void drawMidiClockBtn();
    void drawBpmSection();
    void drawBpmField(int field);
    void drawMidiInSection();
    void drawMidiInField(int field);
    void drawSlotSection();
    void drawTransposeSection();

    void bpmLabel(int field, char* out) const;
    void bpmValue(int field, char* out) const;
    void adjustBpm(int field, int delta);

    void midiInLabel(int field, char* out) const;
    void midiInValue(int field, char* out) const;
    void adjustMidiIn(int field, int delta);

    void fireHeld();
    bool hitHome      (int sx, int sy) const;
    bool hitMidiClock (int sx, int sy) const;
    int  hitBpm       (int sx, int sy, int& delta) const;
    int  hitMidiIn    (int sx, int sy, int& delta) const;
    int  hitSlot      (int sx, int sy) const;
    int  hitTranspose (int sx, int sy) const;

    void rawToScreen(int rx, int ry, int& sx, int& sy) const;
};
