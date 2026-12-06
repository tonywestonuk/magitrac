#include "SongConfigPage.h"
#include <string.h>
#include <stdio.h>

static const char* MIDI_NOTE_NAMES[12] = {
    "C-","C#","D-","D#","E-","F-","F#","G-","G#","A-","A#","B-"
};

static void midiNoteStr(uint8_t note, char* buf) {
    snprintf(buf, 6, "%s%d", MIDI_NOTE_NAMES[note % 12], note / 12);
}

// ── Constructor ───────────────────────────────────────────────────────────────

SongConfigPage::SongConfigPage(EPD_PainterAdafruit& display, GT911_Lite& touch,
                                Song& song)
    : _d(display)
    , _touch(touch)
    , _song(song)
    , _wasDown(false)
    , _patchPending(false)
    , _picker(display, touch)
{}

// ── open / draw ───────────────────────────────────────────────────────────────

void SongConfigPage::open() {
    _patchPending = false;
    _wasDown      = _touch.isTouched;
}

void SongConfigPage::draw() {
    _d.fillScreen(COL_WHITE);
    drawHeader();
    drawPage0();
}

// ── Header ────────────────────────────────────────────────────────────────────

void SongConfigPage::drawHeader() {
    _d.fillRect(0, 0, 960, SC_HDR_H, COL_BLACK);
    _d.setTextSize(3);
    _d.setTextColor(COL_WHITE);

    const char* title = "SONG SETTINGS";
    int tw = 13 * 18;  // "SONG SETTINGS"
    _d.setCursor((960 - tw) / 2, (SC_HDR_H - 24) / 2);
    _d.print(title);

    uiButton(_d, SC_HOME_X, 0, SC_HOME_W, SC_HDR_H, "HOME", COL_BLACK, COL_WHITE, 3);

    drawMidiClockBtn();
}

// MIDI clock output toggle (per-song).  Explicit ON/OFF text + colour so it
// reads on the black header: lit white when on, dim grey when off.
void SongConfigPage::drawMidiClockBtn() {
    bool on = (_song.flags & SONG_FLAG_MIDI_CLOCK) != 0;
    uiButton(_d, SC_CLK_X, SC_CLK_Y, SC_CLK_W, SC_CLK_H,
             on ? "MIDI CLK ON" : "MIDI CLK OFF",
             on ? COL_WHITE  : COL_DKGREY,
             on ? COL_BLACK  : COL_WHITE, 2);
}

// ── Sub-page 0: BPM + MIDI IN + SLOT ENABLE ──────────────────────────────────

void SongConfigPage::drawPage0() {
    drawBpmSection();
    drawMidiInSection();
    drawSlotSection();
    drawTransposeSection();
}

// Both sections are a row of field names over a row of controls, one column
// per field.  A stepper is [-] value [+] centred in its column.
struct ScStepper { int btnW, gap, valW; };
static const ScStepper BPM_STEP = { SC_BPM_BTN_W, SC_BPM_GAP, SC_BPM_VAL_W };
static const ScStepper MI_STEP  = { SC_MI_BTN_W,  SC_MI_GAP,  SC_MI_VAL_W  };

static const int MI_COL_X[SC_NUM_MI + 1] = { 0, 230, 460, 690, 960 };

static void bpmCol(int f, int& x, int& w) { x = f * SC_BPM_COL_W; w = SC_BPM_COL_W; }
static void miCol (int f, int& x, int& w) { x = MI_COL_X[f]; w = MI_COL_X[f + 1] - x; }

static int stepW(const ScStepper& s)                     { return 2 * s.btnW + 2 * s.gap + s.valW; }
static int stepX(const ScStepper& s, int colX, int colW) { return colX + (colW - stepW(s)) / 2; }
static int selBtnY(int selY)                             { return selY + (SC_SEL_H - SC_BTN_H) / 2; }

static void drawStrip(EPD_PainterAdafruit& d, int y, const char* title) {
    d.fillRect(0, y, 960, SC_STRIP_H, COL_LTGREY);
    d.setTextSize(3);
    d.setTextColor(COL_BLACK);
    d.setCursor(10, y + (SC_STRIP_H - 24) / 2);
    d.print(title);
}

static void drawName(EPD_PainterAdafruit& d, int colX, int colW, int y, const char* name) {
    d.setTextSize(3);
    d.setTextColor(COL_BLACK);
    d.setCursor(colX + (colW - (int)strlen(name) * 18) / 2, y + (SC_NAME_H - 24) / 2 + 4);
    d.print(name);
}

static void drawStepper(EPD_PainterAdafruit& d, const ScStepper& s,
                        int colX, int colW, int selY, const char* val) {
    int btnY = selBtnY(selY);
    int x    = stepX(s, colX, colW);
    int vx   = x + s.btnW + s.gap;
    uiButton(d, x, btnY, s.btnW, SC_BTN_H, "-", COL_WHITE, COL_BLACK, 3);
    d.drawRect(vx, btnY, s.valW, SC_BTN_H, COL_BLACK);
    d.setTextSize(3);
    d.setTextColor(COL_BLACK);
    d.setCursor(vx + (s.valW - (int)strlen(val) * 18) / 2, btnY + (SC_BTN_H - 24) / 2);
    d.print(val);
    uiButton(d, vx + s.valW + s.gap, btnY, s.btnW, SC_BTN_H, "+", COL_WHITE, COL_BLACK, 3);
}

// -1 / +1 for the stepper's buttons, 0 for anywhere else.
static int hitStepper(const ScStepper& s, int colX, int colW, int selY, int sx, int sy) {
    int btnY = selBtnY(selY);
    if (sy < btnY || sy >= btnY + SC_BTN_H) return 0;
    int x    = stepX(s, colX, colW);
    int plus = x + s.btnW + s.gap + s.valW + s.gap;
    if (sx >= x    && sx < x    + s.btnW) return -1;
    if (sx >= plus && sx < plus + s.btnW) return +1;
    return 0;
}

void SongConfigPage::drawBpmSection() {
    drawStrip(_d, SC_BPM_LBL_Y, "BPM");
    _d.fillRect(0, SC_BPM_Y, 960, SC_FIELDS_H, COL_WHITE);
    _d.drawFastHLine(0, SC_BPM_Y + SC_FIELDS_H - 1, 960, COL_BLACK);
    char label[16];
    for (int i = 0; i < SC_NUM_BPM; i++) {
        int x, w;
        bpmCol(i, x, w);
        bpmLabel(i, label);
        drawName(_d, x, w, SC_BPM_Y, label);
        drawBpmField(i);
    }
}

void SongConfigPage::refreshBpm() {
    if (_pickerField >= 0) return;
    drawBpmField(0);
    _d.paintLater();
}

void SongConfigPage::drawBpmField(int field) {
    int x, w;
    bpmCol(field, x, w);
    _d.fillRect(x, SC_BPM_SEL_Y, w, SC_SEL_H - 1, COL_WHITE);
    char val[8];
    bpmValue(field, val);
    drawStepper(_d, BPM_STEP, x, w, SC_BPM_SEL_Y, val);
}

// The MIDI IN fields with -/+ buttons (NOTE LOW/HIGH open a picker instead).
static bool isMiStepper(int field) { return field == 0 || field == SC_MI_FWD; }

void SongConfigPage::drawMidiInSection() {
    drawStrip(_d, SC_MI_LBL_Y, "MIDI IN");
    _d.fillRect(0, SC_MI_Y, 960, SC_FIELDS_H, COL_WHITE);
    _d.drawFastHLine(0, SC_MI_Y + SC_FIELDS_H - 1, 960, COL_BLACK);
    char label[16];
    for (int i = 0; i < SC_NUM_MI; i++) {
        int x, w;
        miCol(i, x, w);
        midiInLabel(i, label);
        drawName(_d, x, w, SC_MI_Y, label);
        drawMidiInField(i);
    }
}

void SongConfigPage::drawMidiInField(int field) {
    int x, w;
    miCol(field, x, w);
    _d.fillRect(x, SC_MI_SEL_Y, w, SC_SEL_H - 1, COL_WHITE);
    char val[8];
    midiInValue(field, val);
    if (isMiStepper(field)) {
        drawStepper(_d, MI_STEP, x, w, SC_MI_SEL_Y, val);
    } else {
        uiButton(_d, stepX(MI_STEP, x, w), selBtnY(SC_MI_SEL_Y), stepW(MI_STEP), SC_BTN_H,
                 val, COL_WHITE, COL_BLACK, 3);
    }
}

// ── Slot Enable section ──────────────────────────────────────────────────────

void SongConfigPage::drawSlotSection() {
    drawStrip(_d, SC_SL_LBL_Y, "SLOT ENABLE");
    _d.fillRect(0, SC_SL_Y, 960, SC_SL_H, COL_WHITE);

    static const char* SLOT_NAMES[4] = { "A", "B", "C", "D" };
    int btnY = SC_SL_Y + (SC_SL_H - SC_SL_BTN_H) / 2;

    for (int i = 0; i < SC_SL_COUNT; i++) {
        int x = SC_SL_X0 + i * (SC_SL_BTN_W + SC_SL_GAP);
        bool on = (_song.performerMask >> i) & 1;
        if (on) {
            uiButton(_d, x, btnY, SC_SL_BTN_W, SC_SL_BTN_H, SLOT_NAMES[i], COL_BLACK, COL_WHITE, 3);
        } else {
            uiButton(_d, x, btnY, SC_SL_BTN_W, SC_SL_BTN_H, SLOT_NAMES[i], COL_WHITE, COL_BLACK, 3);
        }
    }
}

// ── Transpose Channels section ───────────────────────────────────────────────

void SongConfigPage::drawTransposeSection() {
    drawStrip(_d, SC_TR_LBL_Y, "MIDI CHANNELS THAT FOLLOW TRANSPOSE");
    _d.fillRect(0, SC_TR_Y, 960, SC_TR_H, COL_WHITE);

    int btnY = SC_TR_Y + (SC_TR_H - SC_TR_BTN_H) / 2;
    char lbl[4];
    for (int i = 0; i < SC_TR_COUNT; i++) {
        int x = SC_TR_X0 + i * (SC_TR_BTN_W + SC_TR_GAP);
        snprintf(lbl, sizeof(lbl), "%d", i + 1);
        bool on = (_song.transposeChMask >> i) & 1;
        if (on) {
            uiButton(_d, x, btnY, SC_TR_BTN_W, SC_TR_BTN_H, lbl, COL_BLACK, COL_WHITE, 3);
        } else {
            uiButton(_d, x, btnY, SC_TR_BTN_W, SC_TR_BTN_H, lbl, COL_WHITE, COL_BLACK, 3);
        }
    }
}

// ── Value helpers — BPM ───────────────────────────────────────────────────────

static const char* SC_BPM_LABELS[3] = { "INITIAL", "MIN", "MAX" };

void SongConfigPage::bpmLabel(int field, char* out) const {
    strncpy(out, SC_BPM_LABELS[field], 15);
    out[15] = '\0';
}

void SongConfigPage::bpmValue(int field, char* out) const {
    switch (field) {
        case 0: snprintf(out, 8, "%d", (int)_song.bpm);    break;
        case 1: snprintf(out, 8, "%d", (int)_song.minBPM); break;
        case 2: snprintf(out, 8, "%d", (int)_song.maxBPM); break;
        default: out[0] = '\0'; break;
    }
}

void SongConfigPage::adjustBpm(int field, int delta) {
    switch (field) {
        case 0: _song.bpm    = (uint16_t)constrain((int)_song.bpm    + delta, (int)_song.minBPM, (int)_song.maxBPM); break;
        case 1: _song.minBPM = (uint16_t)constrain((int)_song.minBPM + delta, 20,                (int)_song.bpm);    break;
        case 2: _song.maxBPM = (uint16_t)constrain((int)_song.maxBPM + delta, (int)_song.bpm,    400);               break;
    }
}

// ── Value helpers — MIDI IN ───────────────────────────────────────────────────

static const char* SC_MI_LABELS[SC_NUM_MI] = { "CHANNEL", "NOTE LOW", "NOTE HIGH", "OTHER NOTES TO" };

void SongConfigPage::midiInLabel(int field, char* out) const {
    strncpy(out, SC_MI_LABELS[field], 15);
    out[15] = '\0';
}

void SongConfigPage::midiInValue(int field, char* out) const {
    switch (field) {
        case 0:
            if (_song.midiInChannel == 0) strcpy(out, "ANY");
            else snprintf(out, 8, "%d", (int)_song.midiInChannel);
            break;
        case 1: midiNoteStr(_song.midiInNoteMin, out); break;
        case 2: midiNoteStr(_song.midiInNoteMax, out); break;
        case SC_MI_FWD: {
            uint8_t ch = songFwdChannel(_song);
            if (ch == 0) strcpy(out, "OFF");
            else snprintf(out, 8, "%d", (int)ch);
            break;
        }
        default: out[0] = '\0'; break;
    }
}

void SongConfigPage::adjustMidiIn(int field, int delta) {
    switch (field) {
        case 0:
            _song.midiInChannel = (uint8_t)constrain((int)_song.midiInChannel + delta, 0, 16);
            break;
        case 1:
            _song.midiInNoteMin = (uint8_t)constrain((int)_song.midiInNoteMin + delta, 0, (int)_song.midiInNoteMax);
            break;
        case 2:
            _song.midiInNoteMax = (uint8_t)constrain((int)_song.midiInNoteMax + delta, (int)_song.midiInNoteMin, 127);
            break;
        case SC_MI_FWD:
            songSetFwdChannel(_song, (uint8_t)constrain((int)songFwdChannel(_song) + delta, 0, 16));
            break;
    }
}

// ── Poll ──────────────────────────────────────────────────────────────────────

void SongConfigPage::fireHeld() {
    int f = _hold.active() ? _hold.field()  : _hold.savedField();
    int d = _hold.active() ? _hold.delta()  : _hold.savedDelta();
    int t = _hold.active() ? _hold.type()   : _hold.savedType();
    switch (t) {
        case 1: adjustBpm   (f, d); drawBpmField (f); break;
        case 2: adjustMidiIn(f, d); drawMidiInField(f); break;
    }
    _patchPending = true;
    _d.paintLater();
}

bool SongConfigPage::poll() {

    // ── Note picker overlay takes precedence ──────────────────────────────────
    if (_pickerField >= 0) {
        if (_picker.poll()) {
            if (_picker.accepted()) {
                uint8_t v = _picker.value();
                if (_pickerField == 1) {
                    if (v > _song.midiInNoteMax) v = _song.midiInNoteMax;
                    _song.midiInNoteMin = v;
                } else if (_pickerField == 2) {
                    if (v < _song.midiInNoteMin) v = _song.midiInNoteMin;
                    _song.midiInNoteMax = v;
                }
                _patchPending = true;
            }
            _pickerField = -1;
            _wasDown     = _touch.isTouched;
            draw();
            _d.paintLater();
        }
        return false;
    }

    // ── Hold-repeat ───────────────────────────────────────────────────────────
    if (_wasDown && _hold.active() && _hold.tickSlow()) fireHeld();

    if (!_touch.read()) return false;

    bool down = _touch.isTouched;
    int sx, sy;
    rawToScreen(_touch.x, _touch.y, sx, sy);

    // ── Rising edge — record held button ──────────────────────────────────────
    if (down && !_wasDown) {
        _wasDown = true;
        int fi, bd;
        if      ((fi = hitBpm   (sx, sy, bd)) >= 0)            _hold.start(fi, bd, 1);
        else if ((fi = hitMidiIn(sx, sy, bd)) >= 0 && bd != 0) _hold.start(fi, bd, 2);
        return false;
    }

    // ── Falling edge ──────────────────────────────────────────────────────────
    if (!down && _wasDown) {
        _wasDown = false;
        _hold.release();

        if (hitHome(sx, sy)) return true;

        // MIDI clock toggle (header, falling edge)
        if (hitMidiClock(sx, sy)) {
            _song.flags ^= SONG_FLAG_MIDI_CLOCK;
            drawMidiClockBtn();
            _patchPending = true;
            _d.paintLater();
            return false;
        }

        // NOTE LOW / NOTE HIGH tap → open picker
        int bd;
        int f = hitMidiIn(sx, sy, bd);
        if (f >= 0 && !isMiStepper(f)) {
            _pickerField = f;
            uint8_t initial = (f == 1) ? _song.midiInNoteMin : _song.midiInNoteMax;
            const char* title = (f == 1) ? "MIDI-IN NOTE LOW" : "MIDI-IN NOTE HIGH";
            _picker.open(initial, 0, 127, title);
            _picker.draw();
            _d.paintLater();
            return false;
        }

        // Slot toggle (falling edge only, no hold-repeat)
        int slot = hitSlot(sx, sy);
        if (slot >= 0) {
            _song.performerMask ^= (1 << slot);
            drawSlotSection();
            _patchPending = true;
            _d.paintLater();
            return false;
        }

        // Transpose-channel toggle (falling edge only)
        int trCh = hitTranspose(sx, sy);
        if (trCh >= 0) {
            _song.transposeChMask ^= (uint16_t)(1 << trCh);
            drawTransposeSection();
            _patchPending = true;
            _d.paintLater();
            return false;
        }

        // Only fire a quick-tap if the rising edge actually hit a +/- button
        // (savedField >= 0 means start() was called this press).
        if (!_hold.wasFired() && _hold.savedType() > 0 && _hold.savedField() >= 0) {
            fireHeld();
        }
    }

    return false;
}

// ── Hit tests ─────────────────────────────────────────────────────────────────

bool SongConfigPage::hitHome(int sx, int sy) const {
    return (sx >= SC_HOME_X && sx < SC_HOME_X + SC_HOME_W && sy >= 0 && sy < SC_HDR_H);
}

bool SongConfigPage::hitMidiClock(int sx, int sy) const {
    return (sx >= SC_CLK_X && sx < SC_CLK_X + SC_CLK_W && sy >= 0 && sy < SC_HDR_H);
}

int SongConfigPage::hitBpm(int sx, int sy, int& delta) const {
    for (int f = 0; f < SC_NUM_BPM; f++) {
        int x, w;
        bpmCol(f, x, w);
        if (sx < x || sx >= x + w) continue;
        delta = hitStepper(BPM_STEP, x, w, SC_BPM_SEL_Y, sx, sy);
        return delta ? f : -1;
    }
    return -1;
}

// The field whose control was hit: delta is -1 / +1 on a stepper's buttons,
// 0 on a note button (which fills its column's control row).
int SongConfigPage::hitMidiIn(int sx, int sy, int& delta) const {
    if (sy < SC_MI_SEL_Y || sy >= SC_MI_SEL_Y + SC_SEL_H) return -1;
    for (int f = 0; f < SC_NUM_MI; f++) {
        int x, w;
        miCol(f, x, w);
        if (sx < x || sx >= x + w) continue;
        delta = 0;
        if (!isMiStepper(f)) return f;
        delta = hitStepper(MI_STEP, x, w, SC_MI_SEL_Y, sx, sy);
        return delta ? f : -1;
    }
    return -1;
}

int SongConfigPage::hitSlot(int sx, int sy) const {
    int btnY = SC_SL_Y + (SC_SL_H - SC_SL_BTN_H) / 2;
    if (sy < btnY || sy >= btnY + SC_SL_BTN_H) return -1;
    for (int i = 0; i < SC_SL_COUNT; i++) {
        int x = SC_SL_X0 + i * (SC_SL_BTN_W + SC_SL_GAP);
        if (sx >= x && sx < x + SC_SL_BTN_W) return i;
    }
    return -1;
}

int SongConfigPage::hitTranspose(int sx, int sy) const {
    int btnY = SC_TR_Y + (SC_TR_H - SC_TR_BTN_H) / 2;
    if (sy < btnY || sy >= btnY + SC_TR_BTN_H) return -1;
    for (int i = 0; i < SC_TR_COUNT; i++) {
        int x = SC_TR_X0 + i * (SC_TR_BTN_W + SC_TR_GAP);
        if (sx >= x && sx < x + SC_TR_BTN_W) return i;
    }
    return -1;
}

void SongConfigPage::rawToScreen(int rx, int ry, int& sx, int& sy) const {
    sx = ry;
    sy = 540 - rx;
}
