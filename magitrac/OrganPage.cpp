#include "OrganPage.h"
#include "ServerPairing.h"
#include "MagiMsg.h"   // OrganOp constants


// Footage labels, low harmonic → high (matches the Hammond panel order).
static const char* const OR_FOOTAGE[OR_N] =
    { "16", "5 1/3", "8", "4", "2 2/3", "2", "1 3/5", "1 1/3", "1" };

// Organ voice models — must line up with the server's organ type numbering
// (see ORGAN_TYPE_COUNT in the server's drawbar_organ.h).
static const char* const OR_TYPE_NAMES[OR_TYPE_N] =
    { "DRAWBAR", "TONEWHEEL", "CLAUDE", "NEBULA", "PROC" };
static const char* const OR_VC_NAMES[OR_VC_N]   = { "OFF", "V1", "V2", "V3", "C1", "C2", "C3" };
static const char* const OR_LES_NAMES[OR_LES_N] = { "STOP", "SLOW", "FAST" };
static const char* const OR_DRV_NAMES[OR_DRV_N] = { "OFF", "ON" };
static const char* const OR_RVB_NAMES[OR_RVB_N] = { "OFF", "ROOM", "HALL" };

static int orFxX(int i) { return OR_FX_X0 + i * (OR_FX_W + OR_FX_GAP); }

// PROC sound button i: two to a row, left to right then down.
static int orProcX(int i) { return OR_PRESET_X + (i % OR_PROC_COLS) * (OR_PROCBTN_W + OR_PROC_GAP); }
static int orProcY(int i) { return OR_PRESET_Y0 + (i / OR_PROC_COLS) * (OR_PRESET_H + OR_PRESET_GAP); }

// Paged effects (top bar slots 1..3).  Add new effects here and they page
// automatically.
enum { FX_VIB = 0, FX_LES, FX_DRIVE,
#if ORGAN_REVERB
       FX_VERB,
#endif
       FX_COUNT };
static int orFxPages() { return (FX_COUNT + OR_FX_PER_PAGE - 1) / OR_FX_PER_PAGE; }

// Per-type knob column.  Order/meaning must match the server's s_param mapping.
struct OrKnobCfg { int n; const char* names[OR_NKNOB]; };
static const OrKnobCfg OR_KNOBCFG[OR_TYPE_N] = {
    { 0, { "" } },                                  // DRAWBAR  — drawbars only
    { 1, { "CLICK" } },                             // TONEWHEEL
    { 0, { "" } },                                  // CLAUDE   — knob-less on purpose
    { 3, { "DETUNE", "GLIDE", "BRIGHT" } },         // NEBULA
    { 0, { "" } },                                  // PROC — sliders come per-sound
};

// PROC sounds — name + sliders + defaults; mirror of the server's PROC_SOUNDS
// registry in proc_sounds.h (same order — songs store the position).
struct OrProcCfg { const char* name; OrKnobCfg knobs; uint8_t defs[OR_NKNOB]; };
static const OrProcCfg OR_PROC[OR_PROC_N] = {
    // Reed organ (harmonium / accordion).  WAVE is the reeds' pulse width
    // (0 hollow … 8 thin and nasal), CELESTE a second rank tuned sharp so the
    // two beat, BRIGHT the tone, STOPS which ranks sound (the tooltip names
    // them), CHAMBER the nasal resonance of the reed cells — right up, with
    // WAVE 8, BRIGHT 1 and STOPS 8', it is an oboe.
    { "REED",       { 5, { "WAVE", "CELESTE", "BRIGHT", "STOPS", "CHAMBER" } },
                    { 4, 2, 6, 1, 2 } },
    { "CHOIR",      { 5, { "BREATH", "ENSMBL", "BRIGHT", "ATTACK", "AHH" } },
                    { 4, 4, 8, 4, 4 } },
    // The mic vocoder: the held notes speak what goes into the server's mic.
    // WAVE is the tone being vocoded: 0 = sawtooth, 1..8 = pulse from square
    // down to thin.  PWM is a slow LFO on the pulse's width.  SSS is the
    // consonant noise, GATE how loud the mic must be before it opens, SMOOTH
    // how slowly the bands let go.
    { "VOCODER",    { 5, { "WAVE", "PWM", "SSS", "GATE", "SMOOTH" } },
                    { 0, 0, 4, 1, 3 } },
    // The subtractive synth: no sliders here — its EDIT SOUND button opens
    // the SynthEditor screen.
    { "SYNTH",      { 0, { "" } }, { 0 } },
    // The drum machines: notes play drums on the GM drum map.  All 22 of
    // their settings (OrganSynth.h) — the page shows them a drum at a time
    // (OR_808_GROUPS / OR_CR78_GROUPS); an unnamed one is unused, kept at 4.
    // The 808: kick decay and tone, the snare's noise, the open hat's decay,
    // the low tom's tuning; snare and cymbal tone, cymbal decay, accent, five
    // levels; then kick, snare, mid and high tom tuning.
    { "808",        { ORGAN_DRUM_PARAMS, { "BD DEC", "BD TONE", "SNAPPY", "OH DEC", "LOW TUNE",
                            "SD TONE", "CY TONE", "CY DEC", "ACCENT",
                            "KICK", "SNARE", "HATS", "TOMS", "PERC",
                            "BD TUNE", "SD TUNE", "MID TUNE", "HI TUNE", "", "", "", "" } },
                    { 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 } },
    // Roland's CR-78, also on the GM drum map; 4 is its factory alignment.
    // Ours on top: kick click and pitch, snare pitch and ring, hat tone,
    // conga/bongo decay, three levels, conga/bongo pitch.
    { "CR78",       { ORGAN_DRUM_PARAMS, { "BD DEC", "SNAPPY", "HH DEC", "CY DEC", "TUNE",
                            "BD TONE", "BD TUNE", "SD TUNE", "SD RING", "HAT TN",
                            "PRC DEC", "KICK", "SNARE", "PERC",
                            "PRC TUNE", "", "", "", "", "", "", "" } },
                    { 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4 } },
};

// REED's STOPS slider, 0..8 — mirror of REED_STOPS in the server's
// drawbar_organ.cpp.
static const char* const OR_REED_STOPS[9] = {
    "8'", "8' 4'", "16' 8'", "16' 8' 4'", "8' 4' 2'",
    "16' 8' 4' 2'", "8' 2 2/3'", "16' 8' 2 2/3'", "16' 8' 4' 2 2/3'",
};

// A drum machine's 14 settings, a drum to a tab: which settings (indices
// into the sound's sliders above) and their short names under the tab.  The
// readout box still names them in full.
struct OrDrumGroup { const char* tab; int n; uint8_t k[4]; const char* names[4]; };
static const OrDrumGroup OR_808_GROUPS[] = {
    { "KICK",  4, { 0, 1, DRUM808_KICK_TUNE, 9 },   { "DECAY", "TONE", "TUNE", "LEVEL" } },
    { "SNARE", 4, { 2, 5, DRUM808_SNARE_TUNE, 10 }, { "SNAPPY", "TONE", "TUNE", "LEVEL" } },
    { "HATS",  4, { 3, 7, 6, 11 },                  { "OH DEC", "CY DEC", "CY TONE", "LEVEL" } },
    // Each tuning is a tom and its conga, as on the 808.
    { "TOMS",  4, { 4, DRUM808_MID_TUNE, DRUM808_HIGH_TUNE, 12 }, { "LOW", "MID", "HIGH", "LEVEL" } },
    { "PERC",  2, { 13, 8 },       { "LEVEL", "ACCENT" } },
};
// The CR78's hats and cymbal have no level of their own; its TUNE moves every
// pitched drum (KIT TUNE), and sits with the percussion.
static const OrDrumGroup OR_CR78_GROUPS[] = {
    { "KICK",  4, { 0, 5, 6, 11 },  { "DECAY", "CLICK", "TUNE", "LEVEL" } },
    { "SNARE", 4, { 1, 7, 8, 12 },  { "SNAPPY", "TUNE", "RING", "LEVEL" } },
    { "HATS",  3, { 2, 3, 9 },      { "HH DEC", "CY DEC", "TONE" } },
    { "PERC",  4, { 10, CR78_PERC_TUNE, 13, 4 }, { "DECAY", "TUNE", "LEVEL", "KIT TUNE" } },
};
static const int OR_808_GROUP_N  = (int)(sizeof(OR_808_GROUPS)  / sizeof(OR_808_GROUPS[0]));
static const int OR_CR78_GROUP_N = (int)(sizeof(OR_CR78_GROUPS) / sizeof(OR_CR78_GROUPS[0]));

static const OrDrumGroup* orDrumGroups(int procSel, int& n) {
    if (procSel == OR_PROC_808)  { n = OR_808_GROUP_N;  return OR_808_GROUPS; }
    if (procSel == OR_PROC_CR78) { n = OR_CR78_GROUP_N; return OR_CR78_GROUPS; }
    n = 0; return nullptr;
}

// Classic Hammond registrations (drawbar values 0..8, low → high footage).
struct OrganPreset { const char* name; uint8_t bars[OR_N]; };
static const OrganPreset OR_PRESETS[OR_PRESET_N] = {
    { "FULL",   { 8, 8, 8, 8, 8, 8, 8, 8, 8 } },   // everything out — big and bright
    { "JAZZ",   { 8, 8, 8, 0, 0, 0, 0, 0, 0 } },   // Jimmy Smith comping
    { "GOSPEL", { 8, 8, 8, 8, 0, 0, 0, 8, 8 } },   // foundation + sparkle on top
    { "FLUTE",  { 0, 0, 8, 8, 0, 6, 0, 0, 0 } },   // mellow flutes
    { "ROCK",   { 8, 8, 8, 8, 0, 0, 0, 0, 0 } },   // Booker T / Green Onions
};

OrganPage::OrganPage(EPD_PainterAdafruit& display, GT911_Lite& touch, Song& song)
    : _d(display)
    , _touch(touch)
    , _song(song)
    , _open(false)
    , _wasDown(false)
    , _dragCol(-1)
    , _dragKnob(-1)
    , _tipShown(false)
    , _activePreset(1)   // JAZZ — matches the default registration below
    , _type(0)           // DRAWBAR
    , _vibChorus(0)      // effects default OFF so the page opens dry
    , _leslie(0)
    , _drive(0)
    , _reverb(0)
    , _fxPage(0)
    , _procSel(0)
    , _synthEd(display)
{
    // Classic full-drawbar default: 16' 5 1/3' 8' pulled, rest in.
    const uint8_t init[OR_N] = { 8, 8, 8, 0, 0, 0, 0, 0, 0 };
    for (int i = 0; i < OR_N; i++) _bars[i] = init[i];

    for (int t = 0; t < OR_TYPE_N; t++)
        for (int k = 0; k < OR_NKNOB; k++) _knob[t][k] = 0;
    _knob[1][0] = 4;                         // TONEWHEEL click
    _knob[3][0] = 4; _knob[3][1] = 5; _knob[3][2] = 6;   // NEBULA detune/glide/bright
    for (int p = 0; p < OR_PROC_N; p++)
        for (int k = 0; k < OR_NKNOB; k++) _procKnob[p][k] = OR_PROC[p].defs[k];
    memcpy(_synth, ORGAN_SYNTH_DEFAULT, sizeof(_synth));
}

// The active slider set: the type's knobs, or the selected sound's in PROC.
static const OrKnobCfg& orActiveCfg(int type, int procSel) {
    return (type == OR_TYPE_PROC) ? OR_PROC[procSel].knobs : OR_KNOBCFG[type];
}

uint8_t& OrganPage::knobRef(int k) {
    return (_type == OR_TYPE_PROC) ? _procKnob[_procSel][k] : _knob[_type][k];
}

// The tab on show, clamped (the other machine may have had more tabs).
static const OrDrumGroup& orDrumGroup(int procSel, int& sel) {
    int n; const OrDrumGroup* g = orDrumGroups(procSel, n);
    if (sel < 0 || sel >= n) sel = 0;
    return g[sel];
}

int OrganPage::shownKnobs() const {
    if (!isDrums()) return orActiveCfg(_type, _procSel).n;
    int sel = _drumGroup;
    return orDrumGroup(_procSel, sel).n;
}

int OrganPage::knobAt(int s) const {
    if (!isDrums()) return s;
    int sel = _drumGroup;
    return orDrumGroup(_procSel, sel).k[s];
}

int OrganPage::slotOf(int k) const {
    for (int s = 0; s < shownKnobs(); s++) if (knobAt(s) == k) return s;
    return -1;
}

int OrganPage::knobW() const { return isDrums() ? OR_DKNOB_W : OR_KCOL_W; }

int OrganPage::knobX(int s) const {
    if (isDrums()) return OR_DKNOB_X0 + s * OR_DKNOB_PITCH;
    int x0 = (_type == OR_TYPE_PROC) ? OR_KCOL_X0_PROC : OR_KCOL_X0;
    return x0 + s * (OR_KCOL_W + OR_KCOL_GAP);
}

int OrganPage::knobTop() const {
    return isDrums() ? OR_DTAB_Y + OR_DTAB_H + 2 : OR_HDR_H + 2;
}

static int orDrumTabW(int n) { return (OR_DTAB_X1 - OR_DTAB_X0 - (n - 1) * OR_DTAB_GAP) / n; }

void OrganPage::drawDrumTabs() {
    int n; const OrDrumGroup* g = orDrumGroups(_procSel, n);
    if (_drumGroup >= n) _drumGroup = 0;
    int w = orDrumTabW(n);
    for (int i = 0; i < n; i++) {
        bool on = (i == _drumGroup);
        uiButton(_d, OR_DTAB_X0 + i * (w + OR_DTAB_GAP), OR_DTAB_Y, w, OR_DTAB_H,
                 g[i].tab, on ? COL_BLACK : COL_WHITE, on ? COL_WHITE : COL_BLACK, 2);
    }
}

int OrganPage::hitDrumTab(int sx, int sy) const {
    if (!isDrums() || sy < OR_DTAB_Y || sy >= OR_DTAB_Y + OR_DTAB_H) return -1;
    int n; orDrumGroups(_procSel, n);
    int w = orDrumTabW(n);
    for (int i = 0; i < n; i++) {
        int x = OR_DTAB_X0 + i * (w + OR_DTAB_GAP);
        if (sx >= x && sx < x + w) return i;
    }
    return -1;
}

// One organ per song: the page's ENTIRE state (voice, drawbars, sliders,
// effects) is the song's OrganPatch.  Any change writes it and patches the
// 20-byte struct to the server, so a live tweak persists in the song — and
// the sequencer's block-transition reapply lands on the values just played.
// Only persists when the song actually uses the organ (has an ORGAN column);
// noodling on the page in an organ-less song changes nothing.
void OrganPage::applyToSong() {
    bool used = false;
    for (int c = 1; c < MAX_COLUMNS; c++)
        if (_song.columns[c].midiChannel == ORGAN_CHANNEL) { used = true; break; }
    if (!used) return;

    OrganPatch& op = _song.organ;
    op.flags = 1;                        // bit0 = present (bit1 was the old vocoder toggle)
    op.voice = (_type < OR_TYPE_PROC) ? (uint8_t)_type : organVoiceFromProc(_procSel);
    if (isSynth()) {
        // SYNTH's settings take the drawbars' and sliders' place (OrganSynth.h).
        for (int i = 0; i < ORGAN_SYNTH_PARAMS; i++) organSynthParam(op, i) = _synth[i];
    } else if (isDrums()) {
        // So do a drum machine's (the page keeps its registration for later).
        for (int k = 0; k < ORGAN_DRUM_PARAMS; k++) organDrumParam(op, k) = knobRef(k);
    } else {
        for (int b = 0; b < ORGAN_PATCH_BARS; b++) op.bars[b] = _bars[b];
        const OrKnobCfg& cfg = orActiveCfg(_type, _procSel);
        for (int k = 0; k < ORGAN_PATCH_SLIDERS; k++)
            op.sliders[k] = (k < cfg.n) ? knobRef(k) : 0;
    }
    op.vibChorus = (uint8_t)_vibChorus;
    op.leslie    = (uint8_t)_leslie;
    op.drive     = (uint8_t)_drive;
    op.reverb    = (uint8_t)_reverb;
    gServerPairing.sendSongPatch(_song, &op, (uint8_t)sizeof(OrganPatch));
}

// The song is master: opening the page adopts its OrganPatch when present.
void OrganPage::adoptFromSong() {
    const OrganPatch& op = _song.organ;
    if (!(op.flags & 1)) return;
    int proc = organProcFromVoice(op.voice);
    if (proc < 0) {
        _type = op.voice;
    } else {
        _type    = OR_TYPE_PROC;
        _procSel = (proc >= OR_PROC_N) ? OR_PROC_N - 1 : proc;
    }
    if (isSynth()) {
        for (int i = 0; i < ORGAN_SYNTH_PARAMS; i++) _synth[i] = organSynthClamp(i, organSynthParam(op, i));
    } else if (isDrums()) {
        bool stale = organDrumBarsStale(op);
        for (int k = 0; k < ORGAN_DRUM_PARAMS; k++) {
            uint8_t v = (stale && k >= ORGAN_PATCH_SLIDERS && k < ORGAN_DRUM_BASE) ? 4 : organDrumParam(op, k);
            knobRef(k) = (v > 8) ? 8 : v;
        }
    } else {
        for (int b = 0; b < OR_N; b++) _bars[b] = (op.bars[b] > 8) ? 8 : op.bars[b];
        const OrKnobCfg& cfg = orActiveCfg(_type, _procSel);
        for (int k = 0; k < cfg.n; k++)
            knobRef(k) = (op.sliders[k] > 8) ? 8 : op.sliders[k];
    }
    _vibChorus    = op.vibChorus % OR_VC_N;
    _leslie       = op.leslie    % OR_LES_N;
    _drive        = op.drive     % OR_DRV_N;
    _reverb       = op.reverb    % OR_RVB_N;
    _activePreset = -1;   // registration came from the song, not a preset
}

void OrganPage::open(bool backLabel) {
    _open      = true;
    _backLabel = backLabel;
    _wasDown = _touch.isTouched;
    _dragCol  = -1;
    _dragKnob = -1;      // a drag cut short by leaving the page must not resume
    _tipShown = false;
    _synthOpen = false;
    bool fromSong = (_song.organ.flags & 1) != 0;
    adoptFromSong();   // the song's OrganPatch (if present) overrides the page state
    _d.clear();
    draw();
    _d.paint();

    // Flip the server into organ mode and sync type, effects + registration.
    gServerPairing.sendOrgan(ORGAN_OP_ENTER);
    // The song's patch is sent as it stands; without one, the sound's last
    // settings come back from the server (pollOrganSound).
    if (fromSong) {
        gServerPairing.sendOrgan(ORGAN_OP_TYPE, 0, (uint8_t)_type);
        if (_type == OR_TYPE_PROC) gServerPairing.sendOrgan(ORGAN_OP_PROCSEL, 0, (uint8_t)_procSel);
    } else {
        gServerPairing.sendOrgan(ORGAN_OP_RECALL, (uint8_t)_type, (uint8_t)_procSel);
    }
    gServerPairing.sendOrgan(ORGAN_OP_VIBCHORUS, 0, (uint8_t)_vibChorus);
    gServerPairing.sendOrgan(ORGAN_OP_LESLIE,    0, (uint8_t)_leslie);
    gServerPairing.sendOrgan(ORGAN_OP_DRIVE,     0, (uint8_t)_drive);
    gServerPairing.sendOrgan(ORGAN_OP_REVERB,    0, (uint8_t)_reverb);
    if (fromSong) syncKnobs();   // (and the registration, unless a drum machine's settings ride the drawbars)
    else          syncBars();
}

// The performer swapped type / sound: the server saves the old sound's
// settings and answers with the new one's last, which go in the song.
void OrganPage::swapOnServer() {
    gServerPairing.sendOrgan(ORGAN_OP_SWAP, (uint8_t)_type, (uint8_t)_procSel);
}

// The registration belongs to the song, not to a sound: resend it whenever a
// drum machine (whose settings ride the drawbars) isn't playing.
void OrganPage::syncBars() {
    if (isDrums() || isSynth()) return;
    for (int i = 0; i < OR_N; i++) gServerPairing.sendOrgan(ORGAN_OP_SET, (uint8_t)i, _bars[i]);
}

// The settings the server brought back for the sound just swapped in.
void OrganPage::pollOrganSound() {
    MsgOrganSound m;
    if (!gServerPairing.takeOrganSound(m)) return;
    if (m.type != _type || (_type == OR_TYPE_PROC && m.procSel != _procSel)) return;   // superseded
    if (isSynth()) {
        for (int i = 0; i < ORGAN_SYNTH_PARAMS; i++) _synth[i] = organSynthClamp(i, m.values[i]);
    } else {
        int n = orActiveCfg(_type, _procSel).n;
        for (int k = 0; k < n && k < ORGAN_SOUND_VALUES; k++)
            knobRef(k) = m.values[k] > 8 ? 8 : m.values[k];
    }
    applyToSong();
    syncBars();
    if (_synthOpen) { _synthEd.open(_synth); return; }
    drawKnobs();
    _d.paintLater();
}

void OrganPage::draw() {
    if (_synthOpen) { _synthEd.draw(); return; }
    _d.fillRect(0, 0, 960, 540, COL_WHITE);
    _tipShown = false;   // full repaint took the tooltip with it
    drawHeader();
    if (_type == OR_TYPE_PROC) {
        drawProcList();
    } else {
        drawPresets();
        for (int i = 0; i < OR_N; i++) drawBar(i);
    }
    drawKnobs();
    drawFooter();
}

// PROC mode: the sound list takes the presets + drawbars area.
void OrganPage::drawProcList() {
    _d.setTextSize(2);
    _d.setTextColor(COL_DKGREY);
    _d.setCursor(OR_PRESET_X + 8, OR_HDR_H + 4);
    _d.print("SOUNDS");
    for (int i = 0; i < OR_PROC_N; i++) {
        bool active = (i == _procSel);
        uint8_t bg = active ? COL_BLACK : COL_WHITE;
        uint8_t fg = active ? COL_WHITE : COL_BLACK;
        uiButton(_d, orProcX(i), orProcY(i), OR_PROCBTN_W, OR_PRESET_H,
                 OR_PROC[i].name, bg, fg, 3);
    }
}

int OrganPage::hitProc(int sx, int sy) const {
    for (int i = 0; i < OR_PROC_N; i++) {
        int x = orProcX(i), y = orProcY(i);
        if (sx >= x && sx < x + OR_PROCBTN_W && sy >= y && sy < y + OR_PRESET_H)
            return i;
    }
    return -1;
}

void OrganPage::selectProc(int idx) {
    if (idx < 0 || idx >= OR_PROC_N || idx == _procSel) return;
    // From one drum machine to the other: stay on the same drum's tab.
    int nFrom, nTo;
    const OrDrumGroup* from = orDrumGroups(_procSel, nFrom);
    const OrDrumGroup* to   = orDrumGroups(idx, nTo);
    if (from && to && _drumGroup < nFrom) {
        int keep = 0;
        for (int i = 0; i < nTo; i++)
            if (!strcmp(to[i].tab, from[_drumGroup].tab)) keep = i;
        _drumGroup = keep;
    }
    _procSel = idx;
    swapOnServer();       // its settings come back from the server, then go in the song
    drawProcList();
    drawKnobs();
    _d.paintLater();
}

void OrganPage::drawPresets() {
    _d.setTextSize(2);
    _d.setTextColor(COL_DKGREY);
    _d.setCursor(OR_PRESET_X + 8, OR_HDR_H + 4);
    _d.print("PRESETS");
    for (int i = 0; i < OR_PRESET_N; i++) {
        int y = OR_PRESET_Y0 + i * (OR_PRESET_H + OR_PRESET_GAP);
        bool active = (i == _activePreset);
        uint8_t bg = active ? COL_BLACK : COL_WHITE;
        uint8_t fg = active ? COL_WHITE : COL_BLACK;
        uiButton(_d, OR_PRESET_X, y, OR_PRESET_W, OR_PRESET_H, OR_PRESETS[i].name, bg, fg, 3);
    }
}

void OrganPage::applyPreset(int idx) {
    if (idx < 0 || idx >= OR_PRESET_N) return;
    for (int i = 0; i < OR_N; i++) _bars[i] = OR_PRESETS[idx].bars[i];
    _activePreset = idx;
    drawPresets();
    for (int i = 0; i < OR_N; i++) drawBar(i);
    _d.paintLater();
    for (int i = 0; i < OR_N; i++) gServerPairing.sendOrgan(ORGAN_OP_SET, (uint8_t)i, _bars[i]);
    applyToSong();
}

// One effect button.  Inverts (black) when the effect is not OFF, so an active
// effect reads at a glance.
void OrganPage::drawFxButton(int slot, int id) {
    char buf[20];
    bool on = false;
    switch (id) {
        case FX_VIB:   snprintf(buf, sizeof(buf), "VIB %s",   OR_VC_NAMES[_vibChorus]); on = _vibChorus; break;
        case FX_LES:   snprintf(buf, sizeof(buf), "LES %s",   OR_LES_NAMES[_leslie]);   on = _leslie;    break;
        case FX_DRIVE: snprintf(buf, sizeof(buf), "DRIVE %s", OR_DRV_NAMES[_drive]);    on = _drive;     break;
#if ORGAN_REVERB
        case FX_VERB:  snprintf(buf, sizeof(buf), "VERB %s",  OR_RVB_NAMES[_reverb]);   on = _reverb;    break;
#endif
        default:       return;
    }
    uiButton(_d, orFxX(slot), OR_BTN_Y, OR_FX_W, OR_BTN_H, buf,
             on ? COL_BLACK : COL_WHITE, on ? COL_WHITE : COL_BLACK, 2);
}

void OrganPage::cycleFx(int id) {
    switch (id) {
        case FX_VIB:   _vibChorus = (_vibChorus + 1) % OR_VC_N;
                       gServerPairing.sendOrgan(ORGAN_OP_VIBCHORUS, 0, (uint8_t)_vibChorus); break;
        case FX_LES:   _leslie    = (_leslie + 1) % OR_LES_N;
                       gServerPairing.sendOrgan(ORGAN_OP_LESLIE,    0, (uint8_t)_leslie);    break;
        case FX_DRIVE: _drive     = (_drive + 1) % OR_DRV_N;
                       gServerPairing.sendOrgan(ORGAN_OP_DRIVE,     0, (uint8_t)_drive);     break;
#if ORGAN_REVERB
        case FX_VERB:  _reverb    = (_reverb + 1) % OR_RVB_N;
                       gServerPairing.sendOrgan(ORGAN_OP_REVERB,    0, (uint8_t)_reverb);    break;
#endif
        default:       return;
    }
    applyToSong();
}

void OrganPage::drawHeader() {
    _d.fillRect(0, 0, 960, OR_HDR_H, COL_BLACK);

    char buf[20];
    // Slot 0: voice TYPE (always shown).
    snprintf(buf, sizeof(buf), "%s", OR_TYPE_NAMES[_type]);
    uiButton(_d, orFxX(0), OR_BTN_Y, OR_FX_W, OR_BTN_H, buf, COL_WHITE, COL_BLACK, 2);

    // Slots 1..OR_FX_PER_PAGE: the current page of effects (blank if none).
    for (int slot = 1; slot <= OR_FX_PER_PAGE; slot++) {
        int id = _fxPage * OR_FX_PER_PAGE + (slot - 1);
        if (id < FX_COUNT) drawFxButton(slot, id);   // else leave black
    }

    // Slot 4: effect-page cycler (ltgrey so it reads as nav, not an effect).
    snprintf(buf, sizeof(buf), "FX %d/%d", _fxPage + 1, orFxPages());
    uiButton(_d, orFxX(4), OR_BTN_Y, OR_FX_W, OR_BTN_H, buf, COL_LTGREY, COL_BLACK, 2);

    uiButton(_d, OR_HOME_X, OR_BTN_Y, OR_HOME_W, OR_BTN_H, _backLabel ? "BACK" : "HOME",
             COL_WHITE, COL_BLACK, 3);
}

// SYNTH's slider column is one button that opens its own screen.
static const int OR_SYNTH_EDIT_X = OR_KCOL_X0_PROC;
static const int OR_SYNTH_EDIT_Y = 200;
static const int OR_SYNTH_EDIT_W = 960 - 15 - OR_KCOL_X0_PROC;
static const int OR_SYNTH_EDIT_H = 110;

void OrganPage::drawKnobs() {
    // Clear the column, then draw the active type's knobs (if any).  In PROC
    // mode that's everything right of the sound list: a drum machine's tabs
    // may be there from the sound before.
    int x0 = (_type == OR_TYPE_PROC) ? OR_PRESET_X + 424 + 6 : OR_KCOL_X0;
    _d.fillRect(x0 - 6, OR_HDR_H + 2, 960 - (x0 - 6),
                (OR_LABEL_Y + 24) - (OR_HDR_H + 2), COL_WHITE);
    if (isSynth()) {
        uiButton(_d, OR_SYNTH_EDIT_X, OR_SYNTH_EDIT_Y, OR_SYNTH_EDIT_W, OR_SYNTH_EDIT_H,
                 "EDIT SOUND", COL_BLACK, COL_WHITE, 3);
        return;
    }
    if (isDrums()) drawDrumTabs();
    for (int s = 0; s < shownKnobs(); s++) drawKnob(knobAt(s));
}

bool OrganPage::hitSynthEdit(int sx, int sy) const {
    return isSynth() &&
           sx >= OR_SYNTH_EDIT_X && sx < OR_SYNTH_EDIT_X + OR_SYNTH_EDIT_W &&
           sy >= OR_SYNTH_EDIT_Y && sy < OR_SYNTH_EDIT_Y + OR_SYNTH_EDIT_H;
}

void OrganPage::openSynth() {
    _synthOpen = true;
    _synthEd.open(_synth);
}

void OrganPage::drawKnob(int k) {
    int s = slotOf(k);
    if (s < 0) return;
    const int w = knobW();
    int x  = knobX(s);
    int cx = x + w / 2;
    int v  = knobRef(k);
    char b[4]; snprintf(b, sizeof(b), "%d", v);

    // Wipe this knob's slot first, else the old tab/number ghosts (e-paper).
    int top = knobTop();
    _d.fillRect(x, top, w, (OR_LABEL_Y + 24) - top, COL_WHITE);

    if (!isDrums()) {   // (the drum tabs sit where this would go)
        _d.setTextSize(3); _d.setTextColor(COL_BLACK);
        int nw = (int)strlen(b) * 18;
        _d.setCursor(cx - nw / 2, OR_VAL_Y); _d.print(b);
    }

    _d.fillRect(cx - 2, OR_TOP, 4, OR_BOT - OR_TOP, COL_LTGREY);     // groove
    int tabY = OR_TOP + v * (OR_BOT - OR_TOP) / 8;
    if (tabY > OR_TOP) _d.fillRect(cx - 3, OR_TOP, 6, tabY - OR_TOP, COL_DKGREY);
    int ky = tabY - OR_KNOB_H / 2;
    _d.fillRect(x + 2, ky, w - 4, OR_KNOB_H, COL_DKGREY);    // grey tab (≠ drawbars)
    _d.drawRect(x + 2, ky, w - 4, OR_KNOB_H, COL_BLACK);
    _d.setTextSize(2); _d.setTextColor(COL_WHITE);
    int kw = (int)strlen(b) * 12;
    _d.setCursor(cx - kw / 2, ky + (OR_KNOB_H - 16) / 2); _d.print(b);

    drawKnobLabel(k);
}

void OrganPage::drawKnobLabel(int k) {
    int s = slotOf(k);
    if (s < 0) return;
    int cx = knobX(s) + knobW() / 2;
    if (isDrums()) {
        int sel = _drumGroup;
        const char* lab = orDrumGroup(_procSel, sel).names[s];
        _d.setTextSize(2); _d.setTextColor(COL_BLACK);
        _d.setCursor(cx - (int)strlen(lab) * 6, OR_LABEL_Y); _d.print(lab);
        return;
    }
    const char* lab = orActiveCfg(_type, _procSel).names[k];
    _d.setTextSize(1); _d.setTextColor(COL_BLACK);
    int lw = (int)strlen(lab) * 6;
    _d.setCursor(cx - lw / 2, OR_LABEL_Y + 2); _d.print(lab);
}

// A drum machine's level slider, in dB (0 = off).
static void orLevelTip(char* buf, size_t n, const char* name, int v) {
    if (v == 0) snprintf(buf, n, "%s OFF", name);
    else        snprintf(buf, n, "%s %+d dB", name, (v - 4) * 3);
}

// Left edge of the tooltip box — always just clear of the slider column, which
// itself shifts left in PROC mode.
static int orTipX(int knob0X) { return knob0X - 10 - OR_TIP_W; }

void OrganPage::drawKnobTip(int k) {
    const OrKnobCfg& cfg = orActiveCfg(_type, _procSel);
    if (k < 0 || k >= cfg.n) return;

    int x = orTipX(knobX(0));
    _d.fillRect(x, OR_TIP_Y, OR_TIP_W, OR_TIP_H, COL_WHITE);
    _d.drawRect(x,     OR_TIP_Y,     OR_TIP_W,     OR_TIP_H,     COL_BLACK);
    _d.drawRect(x + 2, OR_TIP_Y + 2, OR_TIP_W - 4, OR_TIP_H - 4, COL_BLACK);

    char buf[24];
    int  v = (int)knobRef(k);
    if (_type == OR_TYPE_PROC && _procSel == OR_PROC_VOC && k == 0) {
        // The vocoder's WAVE slider picks a waveform, not an amount: name it.
        if (v == 0) snprintf(buf, sizeof(buf), "SAWTOOTH");
        else        snprintf(buf, sizeof(buf), "PULSE %d", v);
    } else if (_type == OR_TYPE_PROC && _procSel == OR_PROC_REED && k == 3) {
        // REED's STOPS slider picks ranks: name them by footage.
        snprintf(buf, sizeof(buf), "%s", OR_REED_STOPS[(v >= 0 && v <= 8) ? v : 0]);
    } else if (_type == OR_TYPE_PROC && _procSel == OR_PROC_808 && k != 2) {
        // The 808's sliders in what they set (OrganSynth.h).
        if (k == 0)      snprintf(buf, sizeof(buf), "KICK %d ms", (int)drum808KickDecayMs(v));
        else if (k == 1) snprintf(buf, sizeof(buf), "TONE %d Hz", (int)drum808KickToneHz(v));
        else if (k == 3) snprintf(buf, sizeof(buf), "OPEN HAT %d ms", (int)drum808OpenHatMs(v));
        else if (k == 4 || k == DRUM808_MID_TUNE || k == DRUM808_HIGH_TUNE)
            snprintf(buf, sizeof(buf), "%s TOMS %d", k == 4 ? "LOW" : k == DRUM808_MID_TUNE ? "MID" : "HIGH", v);
        else if (k == DRUM808_KICK_TUNE)  snprintf(buf, sizeof(buf), "KICK %+.1f", drumTuneSemis(v));
        else if (k == DRUM808_SNARE_TUNE) snprintf(buf, sizeof(buf), "SNARE %+.1f", drumTuneSemis(v));
        else if (k == 5) snprintf(buf, sizeof(buf), "SNARE %.1f kHz", drum808SnareToneHz(v) * 0.001f);
        else if (k == 6) snprintf(buf, sizeof(buf), "CYMBAL %s", v < 3 ? "DARK" : v > 5 ? "BRIGHT" : "MID");
        else if (k == 7) snprintf(buf, sizeof(buf), "CYMBAL %d ms", (int)(1125.0f * drum808CymbalDecay(v)));
        else if (k == 8) snprintf(buf, sizeof(buf), v == 0 ? "ACCENT OFF" : "ACCENT %d%%", v * 25);
        else             orLevelTip(buf, sizeof(buf), cfg.names[k], v);
    } else if (_type == OR_TYPE_PROC && _procSel == OR_PROC_CR78) {
        if (k == 0)      snprintf(buf, sizeof(buf), "KICK %d ms", (int)cr78KickDecayMs(v));
        else if (k == 1) snprintf(buf, sizeof(buf), v == 0 ? "SNAP CW-78" : v == 4 ? "SNAP 1980" : "SNAP %+d dB", (int)cr78SnapDb(v));
        else if (k == 2) snprintf(buf, sizeof(buf), "HI-HAT %d ms", (int)cr78HatDecayMs(v));
        else if (k == 3) snprintf(buf, sizeof(buf), "CYMBAL %d ms", (int)cr78CymbalDecayMs(v));
        else if (k == 4) snprintf(buf, sizeof(buf), "TUNE %+.1f", cr78TuneSemis(v));
        else if (k == 5) snprintf(buf, sizeof(buf), v == 0 ? "CLICK OFF" : "CLICK %+d dB", (v - 4) * 3);
        else if (k == 6) snprintf(buf, sizeof(buf), "KICK %+.1f", cr78TuneSemis(v));
        else if (k == 7) snprintf(buf, sizeof(buf), "SNARE %+.1f", cr78TuneSemis(v));
        else if (k == 8) snprintf(buf, sizeof(buf), "RING %d ms", (int)cr78SnareRingMs(v));
        else if (k == 9) snprintf(buf, sizeof(buf), "HATS %s", v < 3 ? "DARK" : v > 5 ? "BRIGHT" : "MID");
        else if (k == 10) snprintf(buf, sizeof(buf), "CONGA %d ms", (int)(150.0f * cr78PercDecay(v)));
        else if (k == CR78_PERC_TUNE) snprintf(buf, sizeof(buf), "CONGA %+.1f", drumTuneSemis(v));
        else             orLevelTip(buf, sizeof(buf), cfg.names[k], v);
    } else {
        snprintf(buf, sizeof(buf), "%s  %d", cfg.names[k], v);
    }
    int sz = ((int)strlen(buf) * 18 <= OR_TIP_W - 12) ? 3 : 2;   // REED's longest stop
    _d.setTextSize(sz);
    _d.setTextColor(COL_BLACK);
    int tw = (int)strlen(buf) * 6 * sz;
    _d.setCursor(x + (OR_TIP_W - tw) / 2, OR_TIP_Y + (OR_TIP_H - 8 * sz) / 2);
    _d.print(buf);

    _tipShown = true;
}

void OrganPage::hideKnobTip() {
    if (!_tipShown) return;
    _tipShown = false;

    int x = orTipX(knobX(0));
    _d.fillRect(x, OR_TIP_Y, OR_TIP_W, OR_TIP_H, COL_WHITE);

    // Repaint whatever the box sat on top of: the sound buttons, under a drum
    // machine's sliders; otherwise the drawbars whose columns the box
    // overlapped (drawBar wipes + rebuilds its own slot).
    if (_type == OR_TYPE_PROC) {
        if (x < OR_PRESET_X + 424) drawProcList();
    } else {
        for (int i = 0; i < OR_N; i++) {
            int bx = OR_MARGIN + i * OR_COL_W;
            if (bx + OR_COL_W > x && bx < x + OR_TIP_W) drawBar(i);
        }
    }
}

void OrganPage::syncKnobs() {
    if (isSynth()) {
        for (int i = 0; i < ORGAN_SYNTH_PARAMS; i++)
            gServerPairing.sendOrgan(ORGAN_OP_SYNTH, (uint8_t)i, _synth[i]);
        return;
    }
    for (int k = 0; k < orActiveCfg(_type, _procSel).n; k++) sendKnob(k);
    // The registration — which a drum machine's settings replace while it plays.
    if (!isDrums())
        for (int i = 0; i < OR_N; i++) gServerPairing.sendOrgan(ORGAN_OP_SET, (uint8_t)i, _bars[i]);
}

void OrganPage::sendKnob(int k) {
    if (isDrums())
        gServerPairing.sendOrgan(ORGAN_OP_DRUM, (uint8_t)k, knobRef(k));
    else
        gServerPairing.sendOrgan(ORGAN_OP_PARAM, (uint8_t)k, knobRef(k));
}

int OrganPage::hitKnob(int sx, int sy) const {
    if (sy < (isDrums() ? knobTop() : OR_HDR_H) || sy >= OR_LABEL_Y) return -1;
    // A drum machine's sliders are wide apart: give each the whole pitch.
    int slack = isDrums() ? (OR_DKNOB_PITCH - OR_DKNOB_W) / 2 : 0;
    for (int s = 0; s < shownKnobs(); s++) {
        int x = knobX(s);
        if (sx >= x - slack && sx < x + knobW() + slack) return knobAt(s);
    }
    return -1;
}

void OrganPage::drawFooter() {
    _d.setTextSize(2);
    _d.setTextColor(COL_DKGREY);
    _d.setCursor(20, 510);
    _d.print(_type == OR_TYPE_PROC
                 ? "Pick a sound - play your MIDI keyboard to hear it"
                 : "Drag the drawbars - play your MIDI keyboard to sound the organ");
}

void OrganPage::drawBar(int i) {
    int x  = OR_MARGIN + i * OR_COL_W;
    int cx = x + OR_COL_W / 2;
    int v  = _bars[i];

    // Hammond colour code, mapped to the 4 e-paper shades.
    uint8_t knobBg, knobFg;
    switch (i) {
        case 0: case 1:         knobBg = COL_DKGREY; knobFg = COL_WHITE; break;  // 16',5 1/3' brown
        case 4: case 6: case 7: knobBg = COL_BLACK;  knobFg = COL_WHITE; break;  // mutations  black
        default:                knobBg = COL_WHITE;  knobFg = COL_BLACK; break;  // foundation white
    }

    // Clear the column body (down to just below the footage label, above the footer).
    _d.fillRect(x, OR_HDR_H + 2, OR_COL_W, (OR_LABEL_Y + 16) - (OR_HDR_H + 2), COL_WHITE);

    // Value number on top.
    char b[4]; snprintf(b, sizeof(b), "%d", v);
    int nw = (int)strlen(b) * 6 * 4;
    _d.setTextSize(4);
    _d.setTextColor(COL_BLACK);
    _d.setCursor(cx - nw / 2, OR_VAL_Y);
    _d.print(b);

    // Groove + pulled stem + knob.
    _d.fillRect(cx - 2, OR_TOP, 4, OR_BOT - OR_TOP, COL_LTGREY);
    int tabY = OR_TOP + v * (OR_BOT - OR_TOP) / 8;
    if (tabY > OR_TOP) _d.fillRect(cx - 4, OR_TOP, 8, tabY - OR_TOP, COL_DKGREY);

    int ky = tabY - OR_KNOB_H / 2;
    _d.fillRect(cx - OR_KNOB_W / 2, ky, OR_KNOB_W, OR_KNOB_H, knobBg);
    _d.drawRect(cx - OR_KNOB_W / 2,     ky,     OR_KNOB_W,     OR_KNOB_H,     COL_BLACK);
    _d.drawRect(cx - OR_KNOB_W / 2 + 1, ky + 1, OR_KNOB_W - 2, OR_KNOB_H - 2, COL_BLACK);
    // A value tick on the knob face so the setting reads at a glance.
    _d.setTextSize(2);
    _d.setTextColor(knobFg);
    int kw = (int)strlen(b) * 6 * 2;
    _d.setCursor(cx - kw / 2, ky + (OR_KNOB_H - 16) / 2);
    _d.print(b);

    // Footage label below.
    _d.setTextSize(2);
    _d.setTextColor(COL_BLACK);
    const char* lab = OR_FOOTAGE[i];
    int lw = (int)strlen(lab) * 6 * 2;
    _d.setCursor(cx - lw / 2, OR_LABEL_Y);
    _d.print(lab);
}

OrganPage::Result OrganPage::poll() {
    if (!_open) return Result::NONE;
    pollOrganSound();
    if (!_touch.read()) return Result::NONE;

    bool down = _touch.isTouched;
    int sx, sy;
    rawToScreen(_touch.x, _touch.y, sx, sy);

    if (_synthOpen) {
        SynthEditor::Result r = _synthEd.touch(down, sx, sy);
        if (r == SynthEditor::Result::CHANGED) {
            applyToSong();
        } else if (r == SynthEditor::Result::BACK) {
            _synthOpen = false;
            _wasDown   = false;
            _d.clear();
            draw();
            _d.paint();
        }
        return Result::NONE;
    }

    if (down) {
        if (!_wasDown) {
            _wasDown = true;
            _dragCol = (_type != OR_TYPE_PROC &&      // no drawbars in PROC mode
                        sy >= OR_HDR_H && sx >= OR_MARGIN &&
                        sx < OR_MARGIN + OR_COL_W * OR_N)
                       ? (sx - OR_MARGIN) / OR_COL_W : -1;
            _dragKnob = (_dragCol < 0) ? hitKnob(sx, sy) : -1;
            if (_dragKnob >= 0) {
                // Show which slider is under the finger straight away — the
                // labels under the column are too small to read mid-drag.
                drawKnobTip(_dragKnob);
                _d.paintLater();
            }
        }
        int span = OR_BOT - OR_TOP;
        int v = ((sy - OR_TOP) * 8 + span / 2) / span;
        if (v < 0) v = 0;
        if (v > 8) v = 8;
        if (_dragCol >= 0 && _dragCol < OR_N) {
            if (v != _bars[_dragCol]) {
                _bars[_dragCol] = (uint8_t)v;
                gServerPairing.sendOrgan(ORGAN_OP_SET, (uint8_t)_dragCol, (uint8_t)v);
                applyToSong();
                drawBar(_dragCol);
                if (_activePreset != -1) { _activePreset = -1; drawPresets(); }  // hand-edited
                _d.paintLater();
            }
        } else if (_dragKnob >= 0) {
            if (v != knobRef(_dragKnob)) {
                knobRef(_dragKnob) = (uint8_t)v;
                sendKnob(_dragKnob);
                applyToSong();
                drawKnob(_dragKnob);
                drawKnobTip(_dragKnob);   // keep the big readout in step
                _d.paintLater();
            }
        }
    } else if (_wasDown) {
        _wasDown = false;
        int col = _dragCol, knob = _dragKnob;
        _dragCol = -1; _dragKnob = -1;
        if (_tipShown) { hideKnobTip(); _d.paintLater(); }
        if (col < 0 && knob < 0) {
            if (hitHome(sx, sy)) {
                _open = false;
                gServerPairing.sendOrgan(ORGAN_OP_EXIT);
                return Result::HOME;
            }
            if (_type == OR_TYPE_PROC) {
                int pi = hitProc(sx, sy);
                if (pi >= 0) {
                    // Tapping SYNTH again opens its editor.
                    if (pi == OR_PROC_SYNTH && pi == _procSel) openSynth();
                    else selectProc(pi);
                    return Result::NONE;
                }
                if (hitSynthEdit(sx, sy)) { openSynth(); return Result::NONE; }
                int dt = hitDrumTab(sx, sy);
                if (dt >= 0) {
                    if (dt != _drumGroup) { _drumGroup = dt; drawKnobs(); _d.paintLater(); }
                    return Result::NONE;
                }
            } else {
                int p = hitPreset(sx, sy);
                if (p >= 0) { applyPreset(p); return Result::NONE; }
            }

            int fx = hitFx(sx, sy);
            if (fx >= 0) {
                bool changed = true;
                if (fx == 0) {                       // slot 0: cycle voice TYPE
                    bool wasProc = (_type == OR_TYPE_PROC);
                    _type = (_type + 1) % OR_TYPE_N;
                    swapOnServer();       // its settings come back from the server, then go in the song
                    if (wasProc || _type == OR_TYPE_PROC) draw();   // body layout swaps
                    else drawKnobs();     // its knob column differs
                } else if (fx == OR_FX_N - 1) {      // last slot: cycle effect page
                    _fxPage = (_fxPage + 1) % orFxPages();
                } else {                             // slots 1..3: cycle that effect
                    int id = _fxPage * OR_FX_PER_PAGE + (fx - 1);
                    if (id < FX_COUNT) cycleFx(id);
                    else changed = false;            // tap on a blank slot
                }
                if (changed) {
                    drawHeader();
                    _d.paintLater();
                }
            }
        }
    }
    return Result::NONE;
}

int OrganPage::hitPreset(int sx, int sy) const {
    if (sx < OR_PRESET_X || sx >= OR_PRESET_X + OR_PRESET_W) return -1;
    for (int i = 0; i < OR_PRESET_N; i++) {
        int y = OR_PRESET_Y0 + i * (OR_PRESET_H + OR_PRESET_GAP);
        if (sy >= y && sy < y + OR_PRESET_H) return i;
    }
    return -1;
}

int OrganPage::hitFx(int sx, int sy) const {
    if (sy < OR_BTN_Y || sy >= OR_BTN_Y + OR_BTN_H) return -1;
    for (int i = 0; i < OR_FX_N; i++) {
        int x = orFxX(i);
        if (sx >= x && sx < x + OR_FX_W) return i;
    }
    return -1;
}

bool OrganPage::hitHome(int sx, int sy) const {
    return (sx >= OR_HOME_X && sx < OR_HOME_X + OR_HOME_W &&
            sy >= OR_BTN_Y  && sy < OR_BTN_Y  + OR_BTN_H);
}

void OrganPage::rawToScreen(int rx, int ry, int& sx, int& sy) const {
    sx = ry;
    sy = 540 - rx;
}
