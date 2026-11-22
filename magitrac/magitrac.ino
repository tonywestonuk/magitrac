// MagiTrac — ProTracker-style MIDI sequencer for LilyGo T5 S3
// Display: 960×540 e-paper via EPD_Painter (Adafruit GFX binding)
// Touch:   GT911_Lite (polling, no interrupts)
// Audio:   none here — this is the UI/editing client.  Sequencing and MIDI
//          run on the server, reached over WiFi (MagiLink TCP + UDP updates).


//#define EPD_PAINTER_PRESET_LILYGO_T5_S3_GPS

#include <magitrac_lib.h>
#include <WiFi.h>
#include "EPD_Painter_presets.h"
#include "EPD_Painter_Adafruit.h"
#include "gt911_lite.h"
#include "TrackerEngine.h"
#include "TrackerUI.h"
#include "TouchHandler.h"
#include "NoteEditor.h"
#include "PageManager.h"
#include "BlockSettingsPage.h"
#include "DrumEditorPage.h"
#include "ColumnNoteEditorPage.h"
#include "SongStorage.h"
#include "SongPage.h"
#include "ServerPairing.h"
#include "BootMenu.h"
#include "InstrumentsPage.h"
#include "SongConfigPage.h"
#include "ColumnEditor.h"
#include "SampleEditPage.h"
#include "DrumTrackImportPage.h"
#include "SettingsPage.h"
#include "BackupRestorePage.h"
#include "PerformancePage.h"
#include "PixelPostManualPage.h"
#include "SetlistPage.h"
#include "OrganPage.h"
#include "SamplesPage.h"
#include "SampleRecordPage.h"
#include "AiPage.h"
#include "WiFiSettingsPage.h"
#include "Battery.h"
#include "BatteryGauge.h"
#include "Autosave.h"
#include <SD.h>
#include <I2C_BM8563.h>



// ── Backlight + boot button ───────────────────────────────────────────────────
#define BOARD_BL_EN   11   // PWM frontlight enable — LilyGo T5 S3
#define BL_ON_LEVEL   128  // half brightness when on (e-paper holds its image
                           // with no light; the frontlight is battery-costly)
#define BOOT_BTN_PIN   0   // GPIO 0 = BOOT button (active LOW, internal pull-up)
static bool gBacklightOn    = false;   // off by default — boot button turns it on
static bool gBootBtnWasDown = false;
static bool gHasBacklight   = false;   // set in setup(): LilyGo only (see there)

// Tracker note numbers start at 1 = C-0; MIDI note = tracker note + this.
static const int TRACKER_TO_MIDI_OFFSET = 11;

// ── SD card pins ──────────────────────────────────────────────────────────────
// LilyGo T5 4.7" S3
#define SD_CS_LILYGO    12
#define SD_SCLK_LILYGO  14
#define SD_MISO_LILYGO  21
#define SD_MOSI_LILYGO  13
// M5PaperS3
#define SD_CS_M5        47
#define SD_SCLK_M5      39
#define SD_MISO_M5      40
#define SD_MOSI_M5      38

// ── Hardware objects ──────────────────────────────────────────────────────────

// 180° flip (panel mounted upside down).  Set rotation back to ROTATION_0 and
// drop the touch.setRotate180() call below to revert.
EPD_PainterAdafruit display(EPD_PAINTER_PRESET.withRotation(EPD_Painter::Rotation::ROTATION_180));
GT911_Lite          touch;

// ── Application objects ───────────────────────────────────────────────────────

// Heap-allocated so CONFIG_SPIRAM_USE_MALLOC routes them to PSRAM (>4 KB threshold).
// Using Song& keeps all call sites unchanged.
Song&         song         = *new Song();
Instrument*   gInstruments =  new Instrument[MAX_INSTRUMENTS]();
TrackerEngine engine(&song);
TrackerUI     ui(display, song, engine);
TouchHandler  handler(touch, ui, engine, song);
NoteEditor         noteEditor(display, touch);
PageManager        pageManager;
BlockSettingsPage  blockSettings(display, touch, song);
DrumEditorPage     drumEditor   (display, touch, song);
ColumnNoteEditorPage noteEditorPage(display, touch, song);
SongPage           songPage(display, touch, song);
BootMenu           bootMenu(display, touch);
InstrumentsPage    instrumentsPage(display, touch, gInstruments);
SongConfigPage     songConfigPage(display, touch, song);
ColumnEditor       columnEditor(display, touch, song, gInstruments);
SampleEditPage     sampleEditPage(display, touch);
ConfirmDialog      pasteConfirm(display, touch);   // "Paste selected rows?" over the grid
DrumTrackImportPage drumTrackImportPage(display, touch, song);
PerformancePage    performancePage(display, touch, song);
PixelPostManualPage pixelpostManualPage(display, touch);
SetlistPage        setlistPage(display, touch, song);
OrganPage          organPage(display, touch, song);
SamplesPage        samplesPage(display, touch);
SampleRecordPage   sampleRecordPage(display, touch);
AiPage             aiPage(display, touch);
I2C_BM8563*        rtc = nullptr;
SettingsPage*      settingsPage = nullptr;
WiFiSettingsPage   wifiSettingsPage(display, touch);
BackupRestorePage* backupRestorePage = nullptr;

bool gSdAvailable = false;
int  gSdCs        = -1;   // chip-select pin used for SD; set in setup()

// Paste the row-selection (source column ui.rsCol(), rows ui.rsLo()..rsHi())
// into the current block starting at (targetRow, targetCol), one row down per
// selected row.  Stops at the end of the block.  Source cells are snapshotted
// first so a same-column overlapping paste can't read its own writes.
static void applyRowPaste(int8_t targetRow, int8_t targetCol) {
    uint8_t  srcPat = ui.rsPat();                  // block the copy came from
    uint8_t  dstPat = engine.currentPattern();     // block we're pasting into
    int8_t   srcCol = ui.rsCol();
    int8_t   lo     = ui.rsLo();
    int8_t   hi     = ui.rsHi();
    if (srcCol < 0 || lo < 0 || hi < lo) return;
    if (srcPat >= song.numPatterns) return;

    int n = hi - lo + 1;
    Note buf[MAX_ROWS];
    {   // snapshot source first — a same-block overlapping paste mustn't read its writes
        NoteGrid src(song.notePool, &song.noteFreeHead, &song.patterns[srcPat].noteHead);
        // get() reads a missing cell as {0,0,0,0}, and velocity 0 is an
        // EXPLICIT velocity — indistinguishable from a real velocity-only row.
        // Record missing cells as all-default so set() below clears them.
        for (int i = 0; i < n && i < MAX_ROWS; i++) {
            uint8_t r = (uint8_t)(lo + i);
            if (src.has(r, (uint8_t)srcCol)) buf[i] = src.get(r, (uint8_t)srcCol);
            else buf[i] = Note{ NOTE_EMPTY, VEL_DEFAULT, 0, 0 };
        }
    }

    int patLen = song.patterns[dstPat].length;
    NoteGrid dst(song.notePool, &song.noteFreeHead, &song.patterns[dstPat].noteHead);
    for (int i = 0; i < n && i < MAX_ROWS; i++) {
        int tr = (int)targetRow + i;
        if (tr >= patLen) break;                       // don't spill past the block
        // set() clears the cell itself for an all-default note and keeps
        // velocity-only / attr-only rows (PXL slider + move rows).
        dst.set((uint8_t)tr, (uint8_t)targetCol, buf[i]);
        if (gServerPairing.isPaired())
            gServerPairing.sendNoteSet(song, dstPat, (uint8_t)tr, (uint8_t)targetCol);
    }
}

// ── Pairing ceremony state (declared here so drawPairingScreen/pollPairingUi can use them)
static bool            gPairingUiWasDown = false;
static PairClientState gLastPairState    = PairClientState::IDLE;
static bool            gPairConfirmFailed = false;

// ── Pairing ceremony UI ───────────────────────────────────────────────────────

static void drawPairingScreen() {
    PairClientState state = gServerPairing.pairState();
    display.fillScreen(COL_WHITE);

    // Header bar
    display.fillRect(0, 0, 960, 80, COL_BLACK);
    uiButton(display, 0, 0, 960, 80, "PAIRING SETUP", COL_BLACK, COL_WHITE, 4);

    if (state == PairClientState::PAIRING_REQUEST) {
        uiButton(display, 100, 200, 760, 100, "Put server in pair mode...", COL_WHITE, COL_BLACK, 3);

    } else if (state == PairClientState::PAIRING_CONFIRM) {
        uiButton(display, 100, 140, 760, 80,  "Check code matches on server:", COL_WHITE, COL_BLACK, 3);
        // Large code display
        const uint8_t* code = gServerPairing.pairCode();
        char codeStr[6];
        snprintf(codeStr, sizeof(codeStr), "%c%c%c%c",
                 code[0], code[1], code[2], code[3]);
        uiButton(display, 280, 240, 400, 120, codeStr, COL_LTGREY, COL_BLACK, 6);
        // Confirm button
        uiButton(display, 280, 390, 400, 100, "CONFIRM", COL_BLACK, COL_WHITE, 4);
        if (gPairConfirmFailed)
            uiButton(display, 240, 500, 700, 36, "Didn't reach the server - tap CONFIRM again",
                     COL_WHITE, COL_BLACK, 2);

    } else {
        // SUCCESS or IDLE — close the UI from loop()
    }

    // Cancel button (bottom-left)
    uiButton(display, 20, 440, 200, 80, "CANCEL", COL_WHITE, COL_BLACK, 3);

    display.paint();
}

// Handle touch while pairing UI is open. Returns true when the UI should close.
static bool pollPairingUi() {
    PairClientState state = gServerPairing.pairState();

    // Auto-close when ceremony finishes or connection established
    if (state == PairClientState::SUCCESS ||
        state == PairClientState::AUTO_CONNECTING ||
        state == PairClientState::IDLE) {
        return true;
    }

    // Redraw on state change BEFORE the touch early-return — otherwise
    // PIN never repaints on REQUEST→CONFIRM unless the user happens to
    // be touching the screen at that exact moment.
    if (state != gLastPairState) {
        gLastPairState = state;
        gPairConfirmFailed = false;
        drawPairingScreen();
    }

    if (!touch.read()) return false;
    bool down = touch.isTouched;
    int rx = touch.x, ry = touch.y;
    // rawToScreen: sx = ry, sy = 540 - rx  (same as BootMenu)
    int sx = ry, sy = 540 - rx;

    if (!down && gPairingUiWasDown) {
        gPairingUiWasDown = false;

        // CANCEL button (x=20..220, y=440..520)
        if (sx >= 20 && sx < 220 && sy >= 440 && sy < 520) {
            gServerPairing.cancelPairing();
            return true;
        }

        // CONFIRM button — only shown in PAIRING_CONFIRM state (x=280..680, y=390..490)
        if (state == PairClientState::PAIRING_CONFIRM &&
            sx >= 280 && sx < 680 && sy >= 390 && sy < 490) {
            gPairConfirmFailed = !gServerPairing.confirmPairCode();
            drawPairingScreen();   // repaint for the state confirmPairCode() left us in
        }
    }
    if (down && !gPairingUiWasDown) gPairingUiWasDown = true;
    return false;
}

// ── Redraw flags ──────────────────────────────────────────────────────────────

static bool     gWasPaired         = false;  // track connect edge to trigger instrument request
static bool     needsFullRedraw    = false;
static bool     gPairingUiOpen     = false;  // pairing ceremony screen is showing
static bool     needsHeaderRedraw  = false;
static bool     needsGridRedraw    = false;
static bool     needsStatusRedraw  = false;
static Page     lastPage          = Page::TRACKER;
static bool     songPageOpen        = false;
static bool     instrumentsPageOpen = false;
static bool     songConfigPageOpen  = false;
static bool     columnEditorOpen    = false;
static bool     sampleEditOpen      = false;
static bool     pasteConfirmOpen    = false;   // row-paste confirm modal over the grid
static int8_t   gPasteRow = 0, gPasteCol = 0;  // long-pressed paste target
static bool     drumTrackImportOpen = false;
static bool     noteEditorPageOpen  = false;
static bool     drumEditorOpen      = false;
static bool     settingsPageOpen     = false;
static bool     wifiSettingsPageOpen = false;
static bool     backupRestorePageOpen = false;
static bool     performancePageOpen   = false;
static bool     pixelpostManualPageOpen = false;
static bool     setlistPageOpen       = false;
static bool     organPageOpen         = false;
static bool     samplesPageOpen       = false;
static bool     sampleRecordOpen      = false;   // ADD SAMPLE (from the samples page)
static bool     aiPageOpen            = false;   // MENU → AI (external WiFi only)

// The AI needs the internet, so MENU only offers it on an external network.
static bool clientOnExternalAp() {
    char    ssid[33] = {};
    char    psk[64]  = {};
    uint8_t mode     = MAGI_AP_MODE_SERVER;
    return pairNvsLoadCreds("magitrac_cli", ssid, psk, &mode) && mode == MAGI_AP_MODE_EXTERNAL;
}
static bool     sampleEditFromPads    = false;   // sample editor opened from the
                                                 // samples page, not a column
static bool     perfReturn            = false;   // organ / samples page was opened
                                                 // from the performance page: its
                                                 // BACK goes there, not the tracker

// Back to the performance page from a page opened off it.
static void returnToPerformance() {
    perfReturn          = false;
    performancePageOpen = true;
    performancePage.resume(/*stopped=*/!gServerPairing.serverPlaying());
    display.clear();
    performancePage.draw();
    display.paint();
}

// ── Temporary header note ─────────────────────────────────────────────────────
// A short message in the tracker header's status slot (where "Connected" /
// "Connecting..." normally sits).  It holds for STATUS_NOTE_MS, then the
// connection-status block in loop() puts the connection text back.
static bool     gStatusNoteActive = false;
static uint32_t gStatusNoteMs     = 0;
static const uint32_t STATUS_NOTE_MS = 8000;

static void showStatusNote(const char* msg) {
    ui.setStatus(msg);
    gStatusNoteActive = true;
    gStatusNoteMs     = millis();
    needsHeaderRedraw = true;
}

// An explicit save was reported failed while SongPage was showing (it put up
// its SAVE FAILED banner).  If the page then closes on a song load within
// moments — "save changes? YES" followed by the load it was guarding — the
// banner was barely on screen, so the tracker header repeats the note.
static bool     gSongPageSaveFail   = false;
static uint32_t gSongPageSaveFailMs = 0;
static const uint32_t SAVE_FAIL_CARRY_MS = 3000;

// ── Autosave state ───────────────────────────────────────────────────────
// markSongDirty() is called from ServerPairing::sendSongPatch / sendNoteSet,
// which sit on every song-mutation path.  30 s after the last edit, if we're
// idle on the tracker page, linked, and the song has a server filename
// (songPage.srvLoadedName()), loop() shows a "Saving..." indicator and asks
// the server to write its copy to /autosave (sendSaveActive, isAutosave).
static bool     gSongDirty = false;
static uint32_t gLastEditMs = 0;
static const uint32_t AUTOSAVE_DELAY_MS = 30000;
// After autosave we delay the tracker repaint by ~500 ms so the "Saving..."
// indicator stays visible (paint() already flushed it).  0 = no pending paint.
static uint32_t gAutosaveRepaintAtMs    = 0;
static const uint32_t AUTOSAVE_BANNER_MS = 500;

void markSongDirty() {
    gSongDirty  = true;
    gLastEditMs = millis();
}

void markSongClean() {
    gSongDirty = false;
}

bool songIsDirty() {
    return gSongDirty;
}

// ── Grid pause state ─────────────────────────────────────────────────────
// When the user touches the grid while the server is playing we PAUSE (not STOP)
// so the server freezes in place.  On finger-up we UNPAUSE to resume.
// gGridPaused stays true across the note editor so UNPAUSE fires when it closes.
static bool     gGridPaused    = false;
static uint32_t gLastBattMs    = 0;
static int      gLastBattPct   = -2;   // -2 = never read
static uint32_t gLastClockMs   = 0;
static int8_t   gLastClockMin  = -1;   // force first update
static bool     gLastBattChg   = false;


// ── setup() ───────────────────────────────────────────────────────────────────

// The display's direct-transition sweep lists (26 KB) go in PSRAM: the
// internal RAM is worth more to WiFi and the link task's stack.  Measured
// 2026-11-18: refresh timing unchanged (row loop 61 ms, cycle ~287 ms);
// internal free once linked 16.6 -> 43.2 KB, largest block 7.1 -> 31.7 KB.
#define EPD_SWEEPS_IN_PSRAM 1


// Internal RAM checkpoint: free, and the largest block (a task stack or a
// WiFi buffer needs one piece — free can be ample while that is too small).
// Kept and printed again at the end of setup(): USB serial is usually not
// re-attached on the Mac until boot is well under way.
struct MemMark { const char* where; uint32_t freeI, bigI, freeP; };
static MemMark sMemMarks[14];
static int     sMemMarkN = 0;
static void memLog(const char* where) {
    MemMark m = { where,
                  (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM) };
    if (sMemMarkN < 14) sMemMarks[sMemMarkN++] = m;
    Serial.printf("[MEM] %-28s internal free %6u largest %6u | PSRAM free %u\n", m.where,
                  (unsigned)m.freeI, (unsigned)m.bigI, (unsigned)m.freeP);
}
static void memLogReplay() {
    for (int i = 0; i < sMemMarkN; i++)
        Serial.printf("[MEM] %-28s internal free %6u largest %6u | PSRAM free %u\n",
                      sMemMarks[i].where, (unsigned)sMemMarks[i].freeI,
                      (unsigned)sMemMarks[i].bigI, (unsigned)sMemMarks[i].freeP);
}

void setup() {
    Serial.begin(115200);
    // With USB plugged into a computer that isn't reading the port, the
    // core's USB serial waits up to 2 s (20 x 100 ms) per print before giving
    // up — that stalled ADD SAMPLE's hold screen ~4 s on a println.  Drop the
    // output instead when nobody is listening.
    // NOT 0 on this core (m5stack 3.2.5): HWCDC::write counts its retries in a
    // uint32 that starts at the timeout and is decremented before the == 0
    // test, so 0 wraps and a print with an unread port hangs forever — the
    // white screen at boot with USB plugged in.  1 ms gives up at once.
#if ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
    Serial.setTxTimeoutMs(1);
#endif
    delay(200);
    memLog("boot");

    // Pre-init the WiFi driver BEFORE display.begin() takes LCD_CAM.
    // This claims WiFi's internal resources (netifs, driver structs) so
    // the WiFi.begin() call later — after display init — doesn't fight
    // with LCD_CAM for resources.  Keep AP_STA mode so ESP-NOW (for the
    // pairing ceremony) coexists with the STA association.
    // persistent(false) suppresses WiFi's own NVS writes of SSID/PSK.
    WiFi.persistent(false);
    WiFi.mode(WIFI_AP_STA);
    // Disable STA modem-sleep.  The server's AP runs a 400ms beacon (RF-hum
    // mitigation for its audio path); with default power-save the client only
    // wakes at DTIM beacons, so the AP buffers our downlink UDP playhead
    // packets and flushes them in ~400ms lumps → the row cursor feels laggy.
    // Keeping the radio awake delivers them immediately.  Costs some current,
    // worth it for a live-performance client.
    WiFi.setSleep(false);

    memLog("WiFi driver up");
    if (!display.begin()) {
        Serial.printf("[MEM] After fail — internal: %u  PSRAM: %u\n",
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        Serial.println("Display init failed — halting");
        while (1) {}
    }
    memLog("display.begin()");
    display.setQuality(EPD_Painter::Quality::QUALITY_NORMAL);
    // Drive changed greys straight to their new level with the board's
    // tuned NORMAL direct trains — no erase-to-white two-step flash on
    // every UI repaint. Pairs without a train keep the two-step.
    if (!display.driver().setDirectTransitions(true, EPD_SWEEPS_IN_PSRAM))
        Serial.println("[EPD] direct transitions refused (allocation) — two-step path");
    // Power-cycle ghosts root-caused and fixed in the library (powerOn
    // SPH re-arm, decision-engine 1e7ebe2) — the 120 s mitigation timeout
    // is no longer needed. Short timeout for now to exercise the fix with
    // frequent rail cycles; raise/remove once trusted.
    display.driver().setIdleTimeout(3);
    memLog("direct transitions");
    display.clear();
    memLog("display.clear()");

    // Display is up.  Bring up the pairing transport + (if paired) the
    // WiFi STA association to the server's AP.  Server is the AP at
    // 192.168.0.1; we get the static slot 192.168.0.2 issued at pair time.
    loadWifiChannel();   // populates gWifiChannelIdx for the settings UI
    gServerPairing.begin();
    memLog("ServerPairing.begin()");

    // ── MagiLink (reliable TCP transport) ───────────────────────────────────
    //
    // Two paths depending on apMode:
    //   SERVER_AP   — server hosts its own AP at fixed MAGI_SERVER_IP and
    //                 stops softAP DHCP.  Client must assign itself a
    //                 static IP via WiFi.config, and the server's address
    //                 is known up-front, so beginConnect can fire here.
    //   EXTERNAL_AP — both devices join a third-party AP and take DHCP.
    //                 Server's address is no longer predictable; we defer
    //                 beginConnect until the first MSG_SERVER_ANNOUNCE
    //                 beacon arrives (handled by tickDiscoveryConnect()
    //                 in loop()).
    {
        char    creds_ssid[33] = {};
        char    creds_psk[64]  = {};
        uint8_t apMode         = 0;
        if (pairNvsLoadCreds("magitrac_cli", creds_ssid, creds_psk, &apMode)) {
            Serial.printf("[SETUP] WiFi creds present — STA→%s (apMode=%u)\n",
                creds_ssid, (unsigned)apMode);
            if (apMode == MAGI_AP_MODE_SERVER) {
                WiFi.config(IPAddress(MAGI_CLIENT_IP_0, MAGI_CLIENT_IP_1,
                                      MAGI_CLIENT_IP_2, MAGI_CLIENT_IP_3),
                            IPAddress(MAGI_SERVER_IP_0, MAGI_SERVER_IP_1,
                                      MAGI_SERVER_IP_2, MAGI_SERVER_IP_3),
                            IPAddress(255, 255, 255, 0));
                WiFi.begin(creds_ssid, creds_psk);
                memLog("WiFi.begin()");
                gMagiLink.beginConnect(MAGI_PORT,
                    IPAddress(MAGI_SERVER_IP_0, MAGI_SERVER_IP_1,
                              MAGI_SERVER_IP_2, MAGI_SERVER_IP_3));
                memLog("link task started");
            } else {
                // EXTERNAL_AP — DHCP everywhere; server IP comes via
                // MSG_SERVER_ANNOUNCE discovery beacon.
                WiFi.begin(creds_ssid, creds_psk);
                Serial.println("[SETUP] EXTERNAL_AP — waiting for server discovery beacon");
            }
        } else {
            Serial.println("[SETUP] no WiFi creds — open WiFi page + pair to connect");
        }
    }

    // Backlight — only available on LilyGo T5 boards (BOARD_BL_EN conflicts
    // with display pins on M5PaperS3)
    if (display.getPreset() != &EPD_M5PAPER_S3_PRESET) {
        gHasBacklight = true;
        pinMode(BOARD_BL_EN,  OUTPUT);
        // Off by default (gBacklightOn=false); boot button toggles it on at
        // half brightness.  Respect the flag rather than forcing it on.
        analogWrite(BOARD_BL_EN, gBacklightOn ? BL_ON_LEVEL : 0);
    }

    TwoWire* wire = display.getConfig().i2c.wire;
    touch.begin(wire, 20);
    touch.setRotate180(true, 540, 960);   // match the 180° display flip (touch res 540×960)

    // RTC — BM8563 shares the display's I2C bus
    if (wire) {
        rtc = new I2C_BM8563(I2C_BM8563_DEFAULT_ADDRESS, *wire);
        rtc->begin();
        settingsPage = new SettingsPage(display, touch, *rtc);

        // Read initial clock for header display
        I2C_BM8563_TimeTypeDef t;
        I2C_BM8563_DateTypeDef d;
        rtc->getTime(&t);
        rtc->getDate(&d);
        ui.setClock(t.hours, t.minutes, d.date, d.month, d.year);
        gLastClockMin = t.minutes;
    }

    backupRestorePage = new BackupRestorePage(display, touch, rtc);

#if defined(EPD_PAINTER_PRESET_M5PAPER_S3)
    bool m5paper = true;
#elif defined(EPD_PAINTER_PRESET_AUTO)
    bool m5paper = (display.getPreset() == &EPD_M5PAPER_S3_PRESET);
#else
    bool m5paper = false;
#endif
    gSdCs        = m5paper ? SD_CS_M5    : SD_CS_LILYGO;
    int sdSclk   = m5paper ? SD_SCLK_M5  : SD_SCLK_LILYGO;
    int sdMiso   = m5paper ? SD_MISO_M5  : SD_MISO_LILYGO;
    int sdMosi   = m5paper ? SD_MOSI_M5  : SD_MOSI_LILYGO;
    SPI.begin(sdSclk, sdMiso, sdMosi, gSdCs);
    gSdAvailable = SD.begin(gSdCs);
    memLog("touch, RTC, SD");
    Serial.printf("[SD] %s\n", gSdAvailable ? "OK" : "not found / no card?");

    // gServerPairing.begin() and loadWifiChannel() (which only reads the saved
    // channel index for the settings UI) already ran above, once the display
    // was up.  The one WiFi step that has to precede display.begin() is the
    // driver pre-init at the top of setup().
    loadMidiLimits();
    loadPixelPostFlashCtrl();

    // Battery — LilyGo T5 S3 has BQ25896 PMIC on I2C with ADC fallback;
    // M5PaperS3 senses via ADC: BAT_ADC on GPIO 3 (2:1 divider), charge
    // status on GPIO 4 (low = charging) — pin map per M5Unified Power_Class.
    if (m5paper) {
        battery_begin_adc(3, 2.0f, 4200, 3000, /*chg_stat_pin=*/4);
    } else {
        battery_begin_adc(4, 2.0f);
        if (display.getConfig().i2c.wire)
            battery_begin_bq25896(display.getConfig().i2c.wire);
    }
    batteryGaugeBegin();
    if (batteryLastDeath().flatBattery) {
        // Surfaced on the header status line until pairing overwrites it; also
        // logged to serial and persisted in NVS by the gauge.
        char msg[32];
        snprintf(msg, sizeof(msg), "Battery ran flat (%u%%)",
                 batteryLastDeath().lastSoc);
        ui.setStatus(msg);
    }

    initSong(&song);

    // Instruments are server-owned: start from defaults, then the server pushes
    // the real bank on connect (requestInstruments / copyInstruments in loop()).
    initInstruments(gInstruments);

    ui.drawAll();
    display.paintLater();

    memLog("setup done");
    Serial.println("MagiTrac ready.");
}

// ── loop() ────────────────────────────────────────────────────────────────────

void loop() {
    {   // [MEM] once linked and settled, and again a minute in
        static uint8_t memStage = 0;
        static uint32_t linkedMs = 0;
        if (memStage < 2 && gMagiLink.isConnected()) {
            if (!linkedMs) linkedMs = millis();
            uint32_t due = memStage == 0 ? 10000 : 60000;
            if (millis() - linkedMs >= due) {
                memLogReplay();
                memLog(memStage == 0 ? "linked +10 s" : "linked +60 s");
                memStage++;
            }
        }
    }
    uint32_t now = millis();

    // ── Debug tick (2 s) — paired/link/STA snapshot + EPD engine state.
    // Compiled in only with MAGITRAC_DEBUG=1 (Constants.h).
#if MAGITRAC_DEBUG
    {
        static uint32_t sDbgMs = 0;
        if (now - sDbgMs >= 2000) {
            sDbgMs = now;
            const char* st;
            switch (WiFi.status()) {
                case WL_IDLE_STATUS:     st = "IDLE";       break;
                case WL_NO_SSID_AVAIL:   st = "NO_SSID";    break;
                case WL_SCAN_COMPLETED:  st = "SCAN_DONE";  break;
                case WL_CONNECTED:       st = "CONNECTED";  break;
                case WL_CONNECT_FAILED:  st = "FAILED";     break;
                case WL_CONNECTION_LOST: st = "LOST";       break;
                case WL_DISCONNECTED:    st = "DISCONNECT"; break;
                default:                 st = "?";          break;
            }
            Serial.printf("[DBG] STA=%s SSID='%s' RSSI=%ld IP=%s GW=%s | paired=%d link=%d\n",
                          st,
                          WiFi.SSID().c_str(),
                          WiFi.RSSI(),
                          WiFi.localIP().toString().c_str(),
                          WiFi.gatewayIP().toString().c_str(),
                          (int)gServerPairing.isPaired(),
                          (int)gMagiLink.isConnected());
            // EPD corruption hunt: engine flags + template pointers + heap
            // watermarks. The library also self-reports two tripwires on
            // this serial: "template overlay ACTIVE" (must NEVER appear —
            // magitrac doesn't use templates) and "CORRUPTION: screenbuffer
            // changed BETWEEN drives" (external write clobbered the delta
            // engine's state — the un-erasable-ghost mechanism).
            display.driver().debugState();
        }
    }
#endif

    // ── Discovery: the link goes where our server's beacon comes from ────────
    //
    // In SERVER_AP mode beginConnect was fired at setup().  In EXTERNAL_AP
    // mode we defer until ServerPairing has seen a MSG_SERVER_ANNOUNCE
    // beacon; this kicks gMagiLink the moment that lands.  Either way, when
    // the paired server's beacon later comes from another address (WiFi mode
    // switched without a reboot), the link is retargeted there.  Once per
    // address — sIssuedForIp.
    {
        static IPAddress sIssuedForIp((uint32_t)0);
        if (gServerPairing.hasDiscoveredServerIP()) {
            IPAddress disc = gServerPairing.discoveredServerIP();
            uint16_t  port = gServerPairing.discoveredServerPort();
            if (disc != sIssuedForIp) {
                Serial.printf("[MAGI] discovery → beginConnect %s:%u\n",
                              disc.toString().c_str(), (unsigned)port);
                gMagiLink.beginConnect(port ? port : (uint16_t)MAGI_PORT, disc);
                sIssuedForIp = disc;
            }
        }
    }

    // ── Boot button — toggle backlight ────────────────────────────────────────
    {
        bool down = (digitalRead(BOOT_BTN_PIN) == LOW);
        if (down && !gBootBtnWasDown && gHasBacklight) {
            gBacklightOn = !gBacklightOn;
            analogWrite(BOARD_BL_EN, gBacklightOn ? BL_ON_LEVEL : 0);
        }
        gBootBtnWasDown = down;
    }

    // ── Connection status text in header ─────────────────────────────────────
    {
        static char sStatusBuf[32]     = {};
        static char sLastStatusBuf[32] = {};

        // Connected, or our server's beacon is being heard (it is on this
        // network), or not even that yet.
        if (gMagiLink.isConnected()) {
            strncpy(sStatusBuf, "Connected", 31);
        } else if (gServerPairing.serverBeaconRecent()) {
            strncpy(sStatusBuf, "Connecting...", 31);
        } else {
            strncpy(sStatusBuf, "Searching...", 31);
        }
        sStatusBuf[31] = '\0';

        // A temporary note (showStatusNote) owns the slot until it expires;
        // blanking the remembered text then forces the connection text back.
        if (gStatusNoteActive && millis() - gStatusNoteMs >= STATUS_NOTE_MS) {
            gStatusNoteActive = false;
            sLastStatusBuf[0] = '\0';
        }

        if (!gStatusNoteActive && strcmp(sStatusBuf, sLastStatusBuf) != 0) {
            strncpy(sLastStatusBuf, sStatusBuf, 31);
            sLastStatusBuf[31] = '\0';
            ui.setStatus(sStatusBuf);
            needsHeaderRedraw = true;
        }
    }

    // ── Server pairing tick + instrument sync ────────────────────────────────
    {
        gServerPairing.tick();
        bool nowPaired = gServerPairing.isPaired();
        if (nowPaired && !gWasPaired) {
            // Just connected — request instruments from server
            gServerPairing.requestInstruments();
        }
        gWasPaired = nowPaired;

        // Copy instruments once the server's array has fully arrived
        if (gServerPairing.instrumentsReady()) {
            if (gServerPairing.copyInstruments(gInstruments)) {
                Serial.println("[INST] received instruments from server");
            }
            gServerPairing.resetInstruments();
        }
    }

    // ── Battery poll — every 30 s, redraw header if value changed ────────────
    if (now - gLastBattMs >= 30000 || gLastBattPct == -2) {
        gLastBattMs = now;
        batteryGaugeUpdate(now);
        int  pct = batteryGaugePct();
        bool chg = batteryGaugeCharging();
        if (pct >= 0 && (pct != gLastBattPct || chg != gLastBattChg)) {
            gLastBattPct = pct;
            gLastBattChg = chg;
            ui.setBattery(pct, chg);
            needsHeaderRedraw = true;
        } else if (pct < 0 && gLastBattPct == -2) {
            gLastBattPct = -1;   // mark first attempt complete; stop spamming retries
        }
    }

    // ── Clock poll — every 10 s, redraw header if minute changed ──────────────
    if (rtc && (now - gLastClockMs >= 10000 || gLastClockMin == -1)) {
        gLastClockMs = now;
        I2C_BM8563_TimeTypeDef t;
        I2C_BM8563_DateTypeDef d;
        rtc->getTime(&t);
        rtc->getDate(&d);
        if (t.minutes != gLastClockMin) {
            gLastClockMin = t.minutes;
            ui.setClock(t.hours, t.minutes, d.date, d.month, d.year);
            needsHeaderRedraw = true;
        }
    }

    // ── Tracker redraw requested by PageManager::goHome() ────────────────────
    if (pageManager.trackerRedrawNeeded()) {
        ui.drawAll();
        display.paintLater();
    }

    // ── Deferred post-autosave repaint ───────────────────────────────────────
    // Fires AUTOSAVE_BANNER_MS after the autosave finished, replacing the
    // "Saving..." indicator with the freshly-drawn tracker UI.
    if (gAutosaveRepaintAtMs != 0 && now >= gAutosaveRepaintAtMs) {
        gAutosaveRepaintAtMs = 0;
        display.paintLater();
    }

    // ── Autosave tick ────────────────────────────────────────────────────────
    // Fires only when sitting idle on the tracker page (no overlay open) with
    // a known server filename, paired, and 30 s have passed since the last
    // edit.  Edits mark dirty via markSongDirty() called from
    // ServerPairing::sendSongPatch / sendNoteSet — they sit on every
    // song-mutation path.  The save streams the song to the server, which
    // writes its own SD copy (the source of truth).
    if (gSongDirty && (now - gLastEditMs >= AUTOSAVE_DELAY_MS) &&
        gServerPairing.isPaired() && gMagiLink.isConnected() &&
        !bootMenu.isOpen() && !gPairingUiOpen &&
        !songPageOpen && !instrumentsPageOpen && !songConfigPageOpen &&
        !columnEditorOpen && !sampleEditOpen && !noteEditorPageOpen && !settingsPageOpen &&
        !wifiSettingsPageOpen && !backupRestorePageOpen &&
        !drumTrackImportOpen && !drumEditorOpen &&
        !performancePageOpen && !pixelpostManualPageOpen && !setlistPageOpen &&
        !organPageOpen && !samplesPageOpen && !sampleRecordOpen && !aiPageOpen && !pasteConfirmOpen &&
        !noteEditor.isOpen() &&
        pageManager.currentPage() == Page::TRACKER) {
        const char* srvName = songPage.srvLoadedName();
        if (srvName && srvName[0]) {
            // Small "Saving..." indicator overlaid on the bottom-left corner.
            const int bx = 8, by = 506, bw = 130, bh = 28;
            display.fillRect(bx, by, bw, bh, COL_WHITE);
            display.drawRect(bx, by, bw, bh, COL_BLACK);
            display.setTextSize(2);
            display.setTextColor(COL_BLACK);
            display.setCursor(bx + 14, by + 7);
            display.print("Saving...");
            display.paint();   // synchronous — make sure the indicator is visible

            // Tiny "save your in-memory song to SD under this name" — the
            // server already has every edit via the patch / note-set stream,
            // so we don't need to ship the song bytes again.  isAutosave=true
            // routes the server write to /autosave/<name>.mgt — the canonical
            // /songs/<name>.mgt is only touched by explicit Save.
            bool ok = gServerPairing.sendSaveActive(srvName, /*isAutosave=*/true);
            if (ok) gSongDirty = false;
            // If !ok (link dropped between the isConnected() gate and here)
            // push the retry out a full AUTOSAVE_DELAY_MS instead of leaving
            // it dirty — otherwise we'd re-attempt and re-paint the
            // synchronous "Saving..." banner on every loop iteration until
            // the link returns (an e-paper repaint storm).
            else    gLastEditMs = now;

            // Stage the tracker UI back into the framebuffer, but don't
            // flush yet — the display still shows the "Saving..." indicator
            // from the synchronous paint() above.  We let it sit for
            // AUTOSAVE_BANNER_MS, then a later loop tick fires paintLater
            // to push the framebuffer (which clears the indicator).
            ui.drawAll();
            gAutosaveRepaintAtMs = millis() + AUTOSAVE_BANNER_MS;
        }
        // No server filename: leave dirty; user can Save As to give it one.
    }

    // ── Save result from the server ──────────────────────────────────────────
    // sendSaveActive() returning true only means the request was sent; this is
    // the server's answer (SD write + verify).  Handled up here, ahead of every
    // page's early return, so it is never left pending.  A failed save puts
    // the dirty flag back — the sender cleared it on "sent" — so autosave
    // retries; a failed EXPLICIT save is also shown: on SongPage's header bar
    // if that page is open, otherwise as a note in the tracker header.
    if (gServerPairing.saveResultPending()) {
        bool ok       = gServerPairing.saveResultOk();
        bool autosave = gServerPairing.saveResultIsAutosave();
        if (!ok) {
            Serial.printf("[SAVE] server reports %s FAILED for '%s'\n",
                          autosave ? "autosave" : "save",
                          gServerPairing.saveResultName());
            markSongDirty();
            if (!autosave) {
                if (songPageOpen) {
                    songPage.showSaveFailed();
                    gSongPageSaveFail   = true;
                    gSongPageSaveFailMs = millis();
                } else {
                    showStatusNote("SAVE FAILED");
                }
            }
        } else if (!autosave) {
            gSongPageSaveFail = false;     // a later explicit save went through
        }
        gServerPairing.clearSaveResult();
    }

    // ── Boot menu overlay ─────────────────────────────────────────────────────
    if (bootMenu.isOpen()) {
        BootMenuResult bmr = bootMenu.poll();
        switch (bmr) {
            case BootMenuResult::SONG:
                songConfigPageOpen = true;
                songConfigPage.open();
                display.clear();
                songConfigPage.draw();
                display.paint();
                break;
            case BootMenuResult::INSTRUMENTS:
                instrumentsPageOpen = true;
                instrumentsPage.open();
                display.clear();
                instrumentsPage.draw();
                display.paint();
                break;
            case BootMenuResult::SETTINGS:
                if (settingsPage) {
                    settingsPageOpen = true;
                    settingsPage->open();
                    display.clear();
                    settingsPage->draw();
                    display.paint();
                }
                break;
            case BootMenuResult::BACKUP:
                if (backupRestorePage) {
                    backupRestorePageOpen = true;
                    backupRestorePage->open();
                    display.clear();
                    backupRestorePage->draw();
                    display.paint();
                }
                break;
            case BootMenuResult::PERFORM:
                if (gServerPairing.isPaired() && !gServerPairing.serverPlaying()) {
                    gServerPairing.sendControl(MSG_PLAY);
                }
                performancePageOpen = true;
                performancePage.open(engine.currentPattern());
                display.clear();
                performancePage.draw();
                display.paint();
                break;
            case BootMenuResult::PIXELPOST:
                pixelpostManualPageOpen = true;
                pixelpostManualPage.open(touch.isTouched);
                display.clear();
                pixelpostManualPage.draw();
                display.paint();
                break;
            case BootMenuResult::DRAWBAR_ORGAN:
                perfReturn    = false;
                organPageOpen = true;
                organPage.open();   // draws + tells the server to enter organ mode
                break;
            case BootMenuResult::SAMPLES:
                perfReturn      = false;
                samplesPageOpen = true;
                samplesPage.open();   // fetches the sample list + draws
                break;
            case BootMenuResult::AI:
                aiPageOpen = true;
                aiPage.open();        // draws + asks the server where any request is
                break;
            case BootMenuResult::DISMISSED:
                display.clear();
                ui.drawAll();
                display.paintLater();
                break;
            default:
                break;
        }
        return;
    }

    // ── Pairing ceremony UI ───────────────────────────────────────────────────
    if (gPairingUiOpen) {
        if (pollPairingUi()) {
            gPairingUiOpen = false;
            display.clear();
            if (settingsPageOpen && settingsPage) settingsPage->draw();
            else                                  ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Server set to OFF — clear song and show message ──────────────────────
    if (gServerPairing.noSongPending()) {
        gServerPairing.clearNoSong();
        bool wasOff = ui.noSong();       // already showing No Song → this is an echo
        engine.stop();
        initSong(&song);
        song.numPatterns = 0;            // OFF = no blocks → perform pads all grey
        ui.setSelected(0, 0);
        ui.setNoSong(true);
        // If the server went OFF on its own (its own "-- OFF --"), reflect it
        // now.  When we already drove OFF locally (setlist no-file entry), this
        // is the echo and we skip the redundant redraw.
        if (!wasOff) {
            if (performancePageOpen) {
                performancePage.open(engine.currentPattern(), /*stopped=*/true);
                display.clear();
                performancePage.draw();
                display.paint();
            } else {
                needsFullRedraw = true;
            }
        }
    }

    // ── Load failure nobody is waiting on ─────────────────────────────────────
    // SongPage / SetlistPage consume MSG_SONG_LOAD_FAILED themselves.  If the
    // page that asked has since closed, drop it — the song in hand is untouched.
    if (!songPageOpen && !setlistPageOpen && gServerPairing.loadFailPending()) {
        Serial.printf("[SONG] server load failed (%s) — no page waiting\n",
                      gServerPairing.loadFailText());
        gServerPairing.clearLoadFail();
    }

    // ── Unsolicited song push (server pushed song on connect or song change) ──
    // Skip when SongPage or SetlistPage is open — those pages own the SONG_READY
    // handling themselves and will copy the song into place.
    if (!songPageOpen && !setlistPageOpen &&
        gServerPairing.browseState() == BrowseState::SONG_READY) {
        if (gServerPairing.copySong(&song)) {
            engine.stop();
            ui.setSelected(0, 0);
            ui.setNoSong(false);
            // The loaded song is the FILE the server pushed (what SAVE and
            // autosave must write back to) — not the name field inside it.
            songPage.adoptPushedSongName();
            Serial.println("[SONG] applied server-pushed song");
        }
        gServerPairing.resetBrowse();
        needsFullRedraw = true;
    }

    // ── Backup/Restore page ─────────────────────────────────────────────────
    if (backupRestorePageOpen && backupRestorePage) {
        if (backupRestorePage->poll()) {
            backupRestorePageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Setlist page (overlay on PerformancePage) ────────────────────────────
    if (setlistPageOpen) {
        SetlistResult sres = setlistPage.poll();
        if (sres == SetlistResult::BACK) {
            setlistPageOpen = false;
            display.clear();
            performancePage.draw();
            display.paint();
        } else if (sres == SetlistResult::SONG_LOADED) {
            setlistPageOpen = false;
            engine.stop();
            ui.setSelected(0, 0);
            ui.setNoSong(false);
            if (gServerPairing.isPaired()) {
                // Identify the loaded song by the setlist's FILENAME — it's the
                // exact server file we loaded, so it always matches the Songs
                // browser list and the autosave target.  (Relying on the song's
                // internal name field fails when it's blank or out of sync.)
                char bare[STORAGE_FILENAME_MAX];
                strncpy(bare, setlistPage.loadedFilename(), sizeof(bare) - 1);
                bare[sizeof(bare) - 1] = '\0';
                int bl = (int)strlen(bare);
                if (bl > 4 && bare[bl - 4] == '.' &&
                    (bare[bl - 3] == 'm' || bare[bl - 3] == 'M')) {
                    bare[bl - 4] = '\0';
                }
                songPage.setServerLoadedName(bare);
                // Make the tracker status bar (which shows song.name) reflect
                // the setlist filename.  App convention keeps name == filename
                // on save, so this is a no-op for well-formed songs and a fix
                // for any whose internal name is blank or out of sync.
                strncpy(song.name, bare, sizeof(song.name) - 1);
                song.name[sizeof(song.name) - 1] = '\0';
            } else {
                songPage.clearLoadedFile();
            }
            // Stay on PerformancePage with the freshly-loaded song.  Server-
            // side song load stops the sequencer; we leave it stopped with no
            // pad lit — the performer chooses which pad starts playback.
            performancePage.open(engine.currentPattern(), /*stopped=*/true);
            performancePage.setTitleOverride(setlistPage.loadedDisplayName());
            display.clear();
            performancePage.draw();
            display.paint();
        } else if (sres == SetlistResult::TITLE_ONLY) {
            // No song file attached → drop to OFF / No Song.  Command the server
            // to OFF (it stops the sequencer + clears its active song) and clear
            // locally so the PerformancePage shows no blocks — all pads grey.
            // The server's MsgNoSong reply re-runs noSongPending() but no-ops
            // since we're already OFF.
            setlistPageOpen = false;
            gServerPairing.sendSetOff();
            engine.stop();
            initSong(&song);
            song.numPatterns = 0;            // no blocks → all perform pads grey
            ui.setSelected(0, 0);
            ui.setNoSong(true);
            performancePage.open(engine.currentPattern(), /*stopped=*/true);
            performancePage.setTitleOverride(setlistPage.loadedDisplayName());
            display.clear();
            performancePage.draw();
            display.paint();
        }
        return;
    }

    // ── PixelPost manual control page ─────────────────────────────────────────
    if (pixelpostManualPageOpen) {
        if (pixelpostManualPage.poll()) {
            pixelpostManualPageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Drawbar organ page ────────────────────────────────────────────────────
    if (organPageOpen) {
        if (organPage.poll() == OrganPage::Result::HOME) {
            organPageOpen = false;   // page already sent ORGAN_OP_EXIT to the server
            if (perfReturn) {
                returnToPerformance();
            } else {
                display.clear();
                ui.drawAll();
                display.paintLater();
            }
        }
        return;
    }

    // ── AI (MENU → AI): ask Claude to rewrite the song on the server ─────────
    // The answer arrives as an ordinary server song push (handled above,
    // whatever page is open), so BACK just shows the tracker with it.
    if (aiPageOpen) {
        { uint8_t n; gServerPairing.pollMidiNoteIn(&n); }
        if (aiPage.poll() == AiPage::Result::BACK) {
            aiPageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── ADD SAMPLE (opened from the samples page) ────────────────────────────
    if (sampleRecordOpen) {
        { uint8_t n; gServerPairing.pollMidiNoteIn(&n); }
        SampleRecordPage::Result r = sampleRecordPage.poll();
        if (r == SampleRecordPage::Result::BACK) {
            sampleRecordOpen = false;
            samplesPageOpen  = true;
            samplesPage.reopen();
        } else if (r == SampleRecordPage::Result::SAVED) {
            // Straight into the editor on the new sample (trim it, tune it);
            // its BACK leads to the squares, which fetch the list again.
            sampleRecordOpen   = false;
            sampleEditOpen     = true;
            sampleEditFromPads = true;
            sampleEditPage.open(sampleRecordPage.savedId(), sampleRecordPage.savedName());
        }
        return;
    }

    // ── Samples page (tappable sample squares) ───────────────────────────────
    if (samplesPageOpen) {
        // Keys played here are not step input: don't let one sit pending and
        // land in the tracker when the page closes.
        { uint8_t n; gServerPairing.pollMidiNoteIn(&n); }
        SamplesPage::Result r = samplesPage.poll();
        if (r == SamplesPage::Result::HOME) {
            samplesPageOpen = false;
            if (perfReturn) {
                returnToPerformance();
            } else {
                display.clear();
                ui.drawAll();
                display.paintLater();
            }
        } else if (r == SamplesPage::Result::EDIT) {
            // A square was held: edit that sample.  The editor's BACK comes
            // back here (see the sampleEditOpen block).
            samplesPageOpen    = false;
            sampleEditOpen     = true;
            sampleEditFromPads = true;
            sampleEditPage.open(samplesPage.editId(), samplesPage.editName());
        } else if (r == SamplesPage::Result::ADD) {
            samplesPageOpen  = false;
            sampleRecordOpen = true;
            sampleRecordPage.open();
        }
        return;
    }

    // ── Performance page ──────────────────────────────────────────────────────
    if (performancePageOpen) {
        // Forward server position updates to the performance page.  Only
        // light a pad when the server is actually playing — sequencerReset()
        // on the server fires a (pat=0,row=0) notify after song load, and
        // we don't want that to light pad 1 on a freshly-loaded setlist.
        {
            uint8_t rPat, rRow;
            if (gServerPairing.remoteSeqPos(&rPat, &rRow)) {
                if (gServerPairing.serverPlaying()) {
                    performancePage.setPlayingPattern(rPat);
                }
                engine.setPosition(rPat, rRow);
            }
        }
        // Sync perfPad config to server when changed
        if (gServerPairing.isPaired() && performancePage.patchPending()) {
            const uint8_t* padStart = (const uint8_t*)&song.perfPads;
            uint16_t padSize = (uint16_t)sizeof(song.perfPads);
            uint16_t off = 0;
            while (off < padSize) {
                uint8_t chunk = (padSize - off) > SONG_PATCH_MAX ? SONG_PATCH_MAX : (uint8_t)(padSize - off);
                gServerPairing.sendSongPatch(song, padStart + off, chunk);
                off += chunk;
            }
            performancePage.clearPatch();
        }
        PerformancePage::Result pres = performancePage.poll();
        if (pres == PerformancePage::Result::HOME) {
            performancePageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        } else if (pres == PerformancePage::Result::SETLIST) {
            setlistPageOpen = true;
            setlistPage.open();
            display.clear();
            setlistPage.draw();
            display.paint();
        } else if (pres == PerformancePage::Result::ORGAN ||
                   pres == PerformancePage::Result::SAMPLES) {
            // Off to the organ / samples page; its BACK comes back here.  The
            // performance page is marked closed meanwhile so the page blocks
            // below it in this loop (the sample editor) still get polled.
            performancePageOpen = false;
            perfReturn          = true;
            if (pres == PerformancePage::Result::ORGAN) {
                organPageOpen = true;
                organPage.open(/*backLabel=*/true);
            } else {
                samplesPageOpen = true;
                samplesPage.open(/*backLabel=*/true);
            }
        }
        return;
    }

    // ── Song config page ──────────────────────────────────────────────────────
    if (songConfigPageOpen) {
        if (gServerPairing.isPaired() && songConfigPage.patchPending()) {
            // Send all editable song-level fields in one patch (bpm..transposeChMask)
            const uint8_t* start = (const uint8_t*)&song.bpm;
            const uint8_t* end   = (const uint8_t*)&song.transposeChMask + sizeof(song.transposeChMask);
            gServerPairing.sendSongPatch(song, start, (uint8_t)(end - start));
            // Song::flags lives in the tail (past organ), outside that range —
            // a separate 1-byte patch keeps the server's MIDI-clock flag in sync.
            gServerPairing.sendSongPatch(song, &song.flags, 1);
            songConfigPage.clearPatch();
        }
        if (songConfigPage.poll()) {
            songConfigPageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Instruments page ──────────────────────────────────────────────────────
    if (instrumentsPageOpen) {
        if (instrumentsPage.poll()) {
            instrumentsPageOpen = false;
            if (!instrumentsPage.anyEditMade()) {
                // Nothing was edited — nothing to push, nothing to reload.
            } else if (instrumentsPage.saveOnExit()) {
                // Instruments are server-owned — push edits up.  When unpaired
                // there's nowhere to persist; edits stay in memory and the
                // server bank reloads on the next connect.
                if (gServerPairing.isPaired()) {
                    for (int i = 0; i < MAX_INSTRUMENTS; i++)
                        gServerPairing.sendInstrumentPatch(gInstruments, i);
                }
            } else {
                // User chose NO — discard edits by reloading the server bank.
                if (gServerPairing.isPaired()) {
                    gServerPairing.requestInstruments();  // async reload from server
                }
            }
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── WiFi settings page ────────────────────────────────────────────────────
    if (wifiSettingsPageOpen) {
        if (wifiSettingsPage.poll()) {
            wifiSettingsPageOpen = false;
            if (settingsPageOpen && settingsPage) {
                // Return to the parent SettingsPage.
                display.clear();
                settingsPage->draw();
                display.paintLater();
            } else {
                display.clear();
                ui.drawAll();
                display.paintLater();
            }
        }
        return;
    }

    // ── Settings page ─────────────────────────────────────────────────────────
    if (settingsPageOpen && settingsPage) {
        int rc = settingsPage->poll();
        if (rc == 1) {
            settingsPageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        } else if (rc == 2) {
            wifiSettingsPageOpen = true;
            wifiSettingsPage.open();
            display.clear();
            wifiSettingsPage.draw();
            display.paintLater();
        } else if (rc == 3) {
            // Pairing ceremony — SettingsPage stays "open" underneath so the
            // ceremony returns here rather than to the tracker grid.
            gPairingUiOpen    = true;
            gPairingUiWasDown = touch.isTouched;
            gLastPairState    = gServerPairing.pairState();
            gServerPairing.startPairCeremony();
            display.clear();
            drawPairingScreen();
        }
        return;
    }

    // ── Column editor page ──────────────────────────────────────────────────
    if (columnEditorOpen) {
        // Tune-by-ear: while stopped, MIDI keys play the edited SFX column's
        // sample at the played pitch (+ the TUNE field being adjusted).
        {
            uint8_t inNote, inVel;
            if (!gServerPairing.serverPlaying() &&
                gServerPairing.pollMidiNoteIn(&inNote, &inVel) &&
                song.columns[columnEditor.editCol()].midiChannel == SFX_CHANNEL) {
                gServerPairing.sendAuditionRawNote(SFX_CHANNEL, inNote,
                                                   inVel ? inVel : 100,
                                                   columnEditor.editCol());
            }
        }
        if (gServerPairing.isPaired() && columnEditor.patchPending()) {
            // Sync the edited column's settings to the server (per-song)
            uint8_t c = columnEditor.editCol();
            const uint8_t* colStart = (const uint8_t*)&song.columns[c];
            uint16_t colSize = (uint16_t)sizeof(ColumnSettings);
            uint16_t off = 0;
            while (off < colSize) {
                uint8_t chunk = (colSize - off) > SONG_PATCH_MAX ? SONG_PATCH_MAX : (uint8_t)(colSize - off);
                gServerPairing.sendSongPatch(song, colStart + off, chunk);
                off += chunk;
            }
            uint32_t shared = columnEditor.presetSyncMask();
            for (uint8_t i = 1; i < MAX_COLUMNS; i++) {
                if (!(shared & (1UL << i))) continue;
                static_assert(offsetof(ColumnSettings, program) == offsetof(ColumnSettings, bankMSB) + 1,
                              "bank and program patched as one pair");
                gServerPairing.sendSongPatch(song, &song.columns[i].bankMSB, 2);
            }
            columnEditor.clearPresetSync();
            columnEditor.clearPatch();
        }
        if (gServerPairing.isPaired() && columnEditor.pasteNotesPending()) {
            // PASTE changed one column's notes in the current block only —
            // resync just that block's cells (settings rode patchPending above).
            // All MAX_ROWS: paste writes the full column, so rows past the
            // block length (cleared) must sync too or client/server drift.
            uint8_t p = columnEditor.editPattern();
            uint8_t c = columnEditor.editCol();
            for (uint8_t r = 0; r < MAX_ROWS; r++)
                gServerPairing.sendNoteSet(song, p, r, c);
            columnEditor.clearPasteNotes();
        }
        if (gServerPairing.isPaired() && columnEditor.resyncMask()) {
            // After CLEAR: push settings + every cell of every affected
            // column across all patterns up to its used length.
            uint32_t mask = columnEditor.resyncMask();
            for (uint8_t c = 0; c < MAX_COLUMNS; c++) {
                if (!(mask & (1u << c))) continue;
                const uint8_t* colStart = (const uint8_t*)&song.columns[c];
                uint16_t colSize = (uint16_t)sizeof(ColumnSettings);
                uint16_t off = 0;
                while (off < colSize) {
                    uint8_t chunk = (colSize - off) > SONG_PATCH_MAX
                                  ? SONG_PATCH_MAX : (uint8_t)(colSize - off);
                    gServerPairing.sendSongPatch(song, colStart + off, chunk);
                    off += chunk;
                }
                for (uint8_t p = 0; p < song.numPatterns; p++) {
                    uint8_t len = song.patterns[p].length;
                    for (uint8_t r = 0; r < len; r++) {
                        gServerPairing.sendNoteSet(song, p, r, c);
                    }
                }
            }
            columnEditor.clearResync();
        }
        if (columnEditor.poll()) {
            columnEditorOpen = false;
            if (columnEditor.importRequested()) {
                columnEditor.clearImportRequest();
                drumTrackImportOpen = true;
                drumTrackImportPage.open(columnEditor.editPattern(),
                                          columnEditor.editCol());
            } else if (columnEditor.sampleEditRequested()) {
                columnEditor.clearSampleEditRequest();
                uint8_t c = columnEditor.editCol();
                sampleEditOpen     = true;
                sampleEditFromPads = false;
                sampleEditPage.open(song.columns[c].program,
                                    song.columns[c].name, c,
                                    song.columns[c].sfxTuneCents);
            } else {
                display.clear();
                ui.drawAll();
                display.paintLater();
            }
        }
        return;
    }

    // ── Sample trim/loop/tune editor ────────────────────────────────────────
    if (sampleEditOpen) {
        // MIDI keys play the sample being edited.  From the samples page the
        // server does it by itself (SAMPLE_EDIT_KEYS), so here the notes are
        // only drained; from a column they are relayed as tune-by-ear
        // auditions through that column, as in the column editor.
        {
            uint8_t inNote, inVel;
            if (gServerPairing.pollMidiNoteIn(&inNote, &inVel) &&
                !sampleEditFromPads && !gServerPairing.serverPlaying()) {
                gServerPairing.sendAuditionRawNote(SFX_CHANNEL, inNote,
                                                   inVel ? inVel : 100,
                                                   columnEditor.editCol());
            }
        }
        if (sampleEditPage.poll()) {
            sampleEditOpen = false;
            if (sampleEditFromPads) {
                sampleEditFromPads = false;
                samplesPageOpen    = true;     // back to the squares
                if (sampleEditPage.deleted()) samplesPage.refetchOnReopen();
                samplesPage.reopen();
            } else {
                columnEditorOpen = true;    // back to the column that opened it
                columnEditor.open(columnEditor.editPattern(), columnEditor.editCol());
                display.clear();            // open() doesn't draw — same recipe as
                columnEditor.draw();        // the tracker's entry point
                display.paint();
            }
        }
        return;
    }

    // ── Drum-track import page ─────────────────────────────────────────────
    if (drumTrackImportOpen) {
        if (drumTrackImportPage.poll()) {
            const bool drumEditorMode =
                drumTrackImportPage.mode() == DrumTrackImportPage::Mode::DRUM_EDITOR;

            if (drumEditorMode) {
                // Drum-editor mode: hand the picked block to the drum editor.
                // importBlock() sends per-note and per-column patches itself.
                if (drumTrackImportPage.importDidComplete()) {
                    drumEditor.importBlock(drumTrackImportPage.pickedFile(),
                                           drumTrackImportPage.pickedBlock(),
                                           drumTrackImportPage.pickedKit());
                    markSongDirty();
                }
                drumTrackImportPage.clearResync();
                drumEditor.clearResync();
                drumTrackImportOpen = false;
                drumEditor.resumeTouch();
                drumEditor.draw();
                display.clear();
                display.paint();
                return;
            }

            // Column-editor mode (original behaviour).  Resync on the mask,
            // not on importDidComplete(): an import that failed part-way has
            // still written / cleared the columns it got to, and the mask
            // carries a bit for each of them.
            uint32_t mask = drumTrackImportPage.resyncMask();
            if (gServerPairing.isPaired() && mask != 0) {
                uint8_t pat = columnEditor.editPattern();
                for (uint8_t c = 0; c < MAX_COLUMNS; c++) {
                    if (!(mask & (1u << c))) continue;
                    const uint8_t* colStart = (const uint8_t*)&song.columns[c];
                    uint16_t colSize = (uint16_t)sizeof(ColumnSettings);
                    uint16_t off = 0;
                    while (off < colSize) {
                        uint8_t chunk = (colSize - off) > SONG_PATCH_MAX
                                      ? SONG_PATCH_MAX : (uint8_t)(colSize - off);
                        gServerPairing.sendSongPatch(song, colStart + off, chunk);
                        off += chunk;
                    }
                    // Every row, not just the block's length: the import
                    // clears the whole column, and rows past the length that
                    // stay un-synced are client/server drift.
                    for (uint8_t r = 0; r < MAX_ROWS; r++) {
                        gServerPairing.sendNoteSet(song, pat, r, c);
                    }
                }
                markSongDirty();
            }
            drumTrackImportPage.clearResync();
            drumTrackImportOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Column note editor page ───────────────────────────────────────────────
    if (noteEditorPageOpen) {
        if (gServerPairing.isPaired() && noteEditorPage.notePending()) {
            uint8_t p = noteEditorPage.pendingPat();
            uint8_t r = noteEditorPage.pendingRow();
            uint8_t c = noteEditorPage.pendingCol();
            gServerPairing.sendNoteSet(song, p, r, c);
            noteEditorPage.clearPending();
        }
        if (gServerPairing.isPaired() && noteEditorPage.auditionPending()) {
            gServerPairing.sendAuditionNote(noteEditorPage.auditionPat(),
                                            noteEditorPage.auditionRow(),
                                            noteEditorPage.auditionCol());
            noteEditorPage.clearAuditionPending();
        }
        if (noteEditorPage.pastePending()) {
            // PASTE wrote a run of rows in one column — send just those cells.
            // (A full-song push would stop the server's sequencer.)  Unpaired,
            // the run is dropped like any other unsent edit: the server's
            // copy replaces ours on the next connect.
            if (gServerPairing.isPaired()) {
                uint8_t p  = noteEditorPage.pastePat();
                uint8_t c  = noteEditorPage.pasteCol();
                uint8_t hi = noteEditorPage.pasteRowHi();
                for (uint8_t r = noteEditorPage.pasteRowLo(); r <= hi && r < MAX_ROWS; r++)
                    gServerPairing.sendNoteSet(song, p, r, c);
            }
            noteEditorPage.clearPastePending();
        }
        uint8_t prevRow;
        if (gServerPairing.pollPreviewRow(&prevRow)) {
            noteEditorPage.setPreviewRow(prevRow);
        }
        bool exiting = noteEditorPage.poll();
        // Drain preview pending flags AFTER poll() — taps, HOME, and segment
        // navigation all set these from inside poll().
        if (gServerPairing.isPaired() && noteEditorPage.previewStartPending()) {
            gServerPairing.sendPreviewStart(noteEditorPage.previewStartPat(),
                                            noteEditorPage.previewStartCol());
            noteEditorPage.clearPreviewStartPending();
        }
        if (gServerPairing.isPaired() && noteEditorPage.previewStopPending()) {
            gServerPairing.sendPreviewStop();
            noteEditorPage.clearPreviewStopPending();
        }
        if (exiting) {
            noteEditorPageOpen = false;
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Drum editor page ──────────────────────────────────────────────────────
    if (drumEditorOpen) {
        if (drumEditor.poll()) {
            // IMPORT button tapped — hand off to the drum-track import overlay
            // in drum-editor mode.  Drum editor stays open underneath.
            if (drumEditor.importRequested()) {
                drumEditor.clearImportRequest();
                drumTrackImportOpen = true;
                drumTrackImportPage.openForDrumEditor(drumEditor.patIdx());
                return;
            }
            // BACK tapped — return to Block Settings on the same pattern
            drumEditorOpen = false;
            blockSettings.open(drumEditor.patIdx());
            blockSettings.draw();
            display.clear();
            display.paint();
            lastPage = Page::BLOCKS;
        }
        return;
    }

    // ── Block settings page ───────────────────────────────────────────────────
    if (pageManager.currentPage() == Page::BLOCKS) {
        // First frame on this page — open and draw
        if (lastPage != Page::BLOCKS) {
            lastPage = Page::BLOCKS;
            blockSettings.open(engine.currentPattern());
            blockSettings.draw();
            display.clear();
            display.paint();
        }
        if (gServerPairing.isPaired() && blockSettings.keyChangePending()) {
            uint8_t p = blockSettings.keyChangePat();
            gServerPairing.sendSongPatch(song, &song.patterns[p].keyChangeMode,
                                         sizeof(song.patterns[p].keyChangeMode));
            blockSettings.clearKeyChange();
        }
        if (gServerPairing.isPaired() && blockSettings.navChangePending()) {
            uint8_t p = blockSettings.navChangePat();
            gServerPairing.sendSongPatch(song, &song.patterns[p].blockEndNav,
                                         sizeof(song.patterns[p].blockEndNav));
            blockSettings.clearNavChange();
        }
        if (gServerPairing.isPaired() && blockSettings.didSplit()) {
            // Split modifies source pattern (truncated, notes removed) AND creates
            // a new pattern with notes. Sync immediately so server sees it.
            gServerPairing.sendSongToServer("", &song);
            blockSettings.clearSplit();
        }
        if (blockSettings.poll()) {
            // Drum-Editor button: hand off to that page, don't go HOME.
            if (blockSettings.drumEditorRequested()) {
                blockSettings.clearDrumEditor();
                drumEditor.open(blockSettings.patIdx());
                drumEditor.draw();
                display.clear();
                display.paint();
                drumEditorOpen = true;
                return;
            }
            if (gServerPairing.isPaired() && blockSettings.didStructuralChange()) {
                // Structural changes (new, delete, duplicate, length,
                // inputNote edits) affect noteHead links / note pool topology /
                // playback — send full song so the server has a consistent copy.
                // GATE: browse-and-exit must not push, because the push routes
                // through MSG_SAVE_SONG_HEADER and stops the server's sequencer
                // mid-song.
                gServerPairing.sendSongToServer("", &song);
                blockSettings.clearStructuralChange();
            }
            // A delete may have removed the pattern the engine was sitting on.
            // Clamp before any tracker (TrackerUI) code touches song.patterns[idx].
            if (engine.currentPattern() >= song.numPatterns) {
                engine.setPattern(song.numPatterns - 1);
            }
            // HOME tapped — return to tracker
            lastPage = Page::TRACKER;
            pageManager.goHome();
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Song save/load page ───────────────────────────────────────────────────
    if (songPageOpen) {
        SongPageResult res = songPage.poll();
        if (res == SongPageResult::HOME) {
            songPageOpen = false;
            gSongPageSaveFail = false;   // the banner was on screen until now
            display.clear();
            ui.drawAll();
            display.paintLater();
        } else if (res == SongPageResult::SONG_LOADED) {
            songPageOpen = false;
            if (gSongPageSaveFail &&
                millis() - gSongPageSaveFailMs < SAVE_FAIL_CARRY_MS) {
                showStatusNote("SAVE FAILED");
            }
            gSongPageSaveFail = false;
            engine.stop();
            ui.setSelected(0, 0);
            ui.setNoSong(false);
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    lastPage = pageManager.currentPage();

    // Skip tracker logic when not on the tracker page
    if (pageManager.currentPage() != Page::TRACKER) return;

    // ── Note editor popup — takes over all input while open ───────────────────
    if (noteEditor.isOpen()) {
        bool closed = noteEditor.pollTouch();
        // Sync any committed note (row navigation or OK) to server
        if (noteEditor.pendingSync() && gServerPairing.isPaired()) {
            uint8_t p = noteEditor.editPattern();
            uint8_t r = noteEditor.editRow();
            uint8_t c = noteEditor.editCol();
            gServerPairing.sendNoteSet(song, p, r, c);
            noteEditor.clearPendingSync();
        }
        if (closed) {
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;  // skip tracker input/tick while popup is open
    }

    // ── Server connection state ───────────────────────────────────────────────
    {
        bool paired = gServerPairing.isPaired();
        if (paired != ui.serverConnected()) {
            ui.setServerConnected(paired);
            if (!paired) ui.setServerPlaying(false);  // clear play state on disconnect
            needsFullRedraw = true;
        }
    }

    // ── Server play state ─────────────────────────────────────────────────────
    {
        bool playing = gServerPairing.serverPlaying();
        if (playing != ui.serverPlaying()) {
            ui.setServerPlaying(playing);
            needsFullRedraw = true;
        }
    }

    // ── Server position update ────────────────────────────────────────────────
    // Only follow server position while playing — when stopped the client owns
    // the view so the user can freely browse blocks for editing.
    {
        uint8_t rPat, rRow;
        if (gServerPairing.remoteSeqPos(&rPat, &rRow) &&
            gServerPairing.serverPlaying()) {
            engine.setPosition(rPat, rRow);
            needsGridRedraw   = true;
            needsHeaderRedraw = true;
            needsStatusRedraw = true;
        }
    }

    // ── Row-paste confirm modal (overlay over the grid) ───────────────────────
    if (pasteConfirmOpen) {
        if (pasteConfirm.poll()) {
            pasteConfirmOpen = false;
            if (pasteConfirm.confirmed()) applyRowPaste(gPasteRow, gPasteCol);
            // Selection deliberately KEPT — the same run is usually pasted to
            // several places.  Tap a selected cell's gap to clear it.
            display.clear();
            ui.drawAll();
            display.paintLater();
        }
        return;
    }

    // ── Handle touch ──────────────────────────────────────────────────────────
    TouchResult t = handler.poll();

    // ── Grid pause/unpause — finger press/release while server is playing ─────
    // Check isGridDown() AFTER poll() so state reflects the current frame.
    // PAUSE on grid press; UNPAUSE on grid release (unless note editor takes over).
    {
        bool gridDown = handler.isGridDown();
        if (gridDown && !gGridPaused && gServerPairing.isPaired() && gServerPairing.serverPlaying()) {
            gServerPairing.sendControl(MSG_PAUSE);
            gGridPaused = true;
        }
        // Unpause whenever the finger lifts — always, no exceptions.
        if (!gridDown && gGridPaused) {
            gServerPairing.sendControl(MSG_UNPAUSE);
            gGridPaused = false;
        }
    }

    // When no song is loaded, only allow song browser tap — skip everything else
    if (ui.noSong() && t.action != TouchAction::SONG_NAME_TAP
                     && t.action != TouchAction::MENU_TAP)
        t.action = TouchAction::NONE;

    switch (t.action) {

        case TouchAction::PLAY:
            if (gServerPairing.isPaired()) {
                gServerPairing.sendControl(MSG_PLAY);
            }
            break;

        case TouchAction::STOP:
            if (gServerPairing.isPaired()) {
                gServerPairing.sendControl(MSG_STOP);
                gGridPaused = false;
            }
            break;

        case TouchAction::BLOCK_PREV:
            if (engine.currentPattern() > 0) {
                engine.setPattern(engine.currentPattern() - 1);
                if (gServerPairing.isPaired())
                    gServerPairing.sendGoto(engine.currentPattern(), engine.currentRow());
                ui.setSelected(0, ui.selectedCol());
                needsHeaderRedraw = true;
                needsGridRedraw   = true;
                needsStatusRedraw = true;
            }
            break;

        case TouchAction::BLOCK_NEXT:
            if (engine.currentPattern() + 1 < song.numPatterns) {
                engine.setPattern(engine.currentPattern() + 1);
                if (gServerPairing.isPaired())
                    gServerPairing.sendGoto(engine.currentPattern(), engine.currentRow());
                ui.setSelected(0, ui.selectedCol());
                needsHeaderRedraw = true;
                needsGridRedraw   = true;
                needsStatusRedraw = true;
            }
            break;

        case TouchAction::CELL_SELECT:
            ui.setSelected(t.row, t.col);
            needsGridRedraw = true;
            // Scrub: sound the rows when paused (jammed) or stopped.  A drag
            // can move several rows between touch reads — send every row it
            // passed over, in order, or the notes on those rows are skipped.
            // A jump (the drag's first step) or a long fling sends just the
            // row it lands on.
            if (gServerPairing.isPaired() &&
                (gGridPaused || !gServerPairing.serverPlaying())) {
                const int SCRUB_MAX_ROWS = 16;
                uint8_t pat = engine.currentPattern();
                int from = t.fromRow, to = t.row;
                int span = from < 0 ? 0 : (to > from ? to - from : from - to);
                if (span < 2 || span > SCRUB_MAX_ROWS) {
                    gServerPairing.sendSeek(pat, (uint8_t)to, true);
                } else {
                    int dir = to > from ? 1 : -1;
                    for (int r = from + dir; r != to + dir; r += dir)
                        gServerPairing.sendSeek(pat, (uint8_t)r, true);
                }
            }
            break;

        case TouchAction::COL_SCROLL:
            needsFullRedraw = true;
            break;

        case TouchAction::SONG_NAME_TAP:
            songPageOpen = true;
            gSongPageSaveFail = false;
            songPage.open();
            display.clear();
            display.fillScreen(COL_WHITE);
            songPage.draw();
            display.paint();
            return;

        case TouchAction::BLOCK_LABEL_TAP:
            pageManager.goBlocks();
            return;

        case TouchAction::MENU_TAP:
            bootMenu.open(ui.noSong(), clientOnExternalAp());
            display.paintLater();
            return;

        case TouchAction::MUTE_TAP: {
            ColumnSettings& cs = song.columns[t.col];
            cs.mute = cs.mute ? 0 : 1;
            Serial.printf("[MUTE] col %d -> %s\n", t.col, cs.mute ? "MUTED" : "UNMUTED");
            // Redraw column headers to show updated icon
            ui.drawAll();
            display.paintLater();
            // Sync to server
            if (gServerPairing.isPaired()) {
                gServerPairing.sendSongPatch(song, &cs.mute, sizeof(cs.mute));
            }
            break;
        }

        case TouchAction::COLUMN_HEADER_TAP:
            columnEditorOpen = true;
            columnEditor.open(engine.currentPattern(), t.col);
            display.clear();
            columnEditor.draw();
            display.paint();
            return;

        case TouchAction::COLUMN_HEADER_HOLD:
            noteEditorPageOpen = true;
            noteEditorPage.open(engine.currentPattern(), t.col,
                                (uint8_t)ui.selectedRow());
            display.clear();
            noteEditorPage.draw();
            display.paint();
            return;

        case TouchAction::EDIT_MODE_TAP:
            ui.toggleEditMode();
            needsStatusRedraw = true;
            break;

        case TouchAction::STEP_ADVANCE_TAP:
            ui.cycleStepAdvance();
            needsStatusRedraw = true;
            break;

        case TouchAction::VEL_CAPTURE_TAP:
            ui.toggleVelCapture();
            needsStatusRedraw = true;
            break;

        case TouchAction::GAP_TAP:
            // Mark/extend the row selection (source of a copy).
            ui.rowSelGapTap(t.row, t.col);
            needsGridRedraw = true;
            break;

        case TouchAction::CELL_HOLD:
            // Long-press a cell with a selection active → confirm, then paste
            // the selected rows starting here.
            if (ui.hasRowSel()) {
                gPasteRow = t.row;
                gPasteCol = t.col;
                pasteConfirm.open("Paste selected rows?");
                pasteConfirm.draw();
                display.paintLater();
                pasteConfirmOpen = true;
            }
            return;

        case TouchAction::CELL_TAP:
            // Only open note editor when server is stopped — while playing, a tap
            // is purely a "pause while touching / unpause on release" gesture.
            if (gServerPairing.serverPlaying()) break;
            // Track last-edited output column for MIDI step-input
            if (t.col >= 1) {
                ui.setMidiInputCol((uint8_t)t.col);
                needsFullRedraw = true;  // redraw to update column header indicator
            }
            // Open note editor — clear first (page change)
            display.clear();
            noteEditor.open(&song, engine.currentPattern(), t.row, t.col);
            noteEditor.draw();
            display.paintLater();
            return;  // skip redraw logic below

        default:
            break;
    }

    // ── MIDI step-input: place note at selected column when stopped ───────────
    {
        uint8_t midiNote;
        uint8_t midiVelocity;
        if (!gServerPairing.serverPlaying() &&
            !ui.noSong() &&
            !ui.editMode() &&
            gServerPairing.pollMidiNoteIn(&midiNote, &midiVelocity))
        {
            // Not editing: an SFX column under the cursor still sounds the
            // played note (tune-by-ear without writing cells).
            int8_t sc = ui.selectedCol();
            if (sc >= 1 && sc < MAX_COLUMNS &&
                song.columns[sc].midiChannel == SFX_CHANNEL) {
                gServerPairing.sendAuditionRawNote(SFX_CHANNEL, midiNote,
                                                   midiVelocity ? midiVelocity : 100,
                                                   (uint8_t)sc);
            }
        }
        else if (!gServerPairing.serverPlaying() &&
            !ui.noSong() &&
            ui.editMode() &&
            gServerPairing.pollMidiNoteIn(&midiNote, &midiVelocity))
        {
            uint8_t col = ui.midiInputCol();
            uint8_t pat = engine.currentPattern();
            uint8_t row = (uint8_t)ui.selectedRow();
            Pattern& p  = song.patterns[pat];

            if (col >= 1 && col < MAX_COLUMNS && row < p.length) {
                NoteGrid grid(song.notePool, &song.noteFreeHead, &p.noteHead);
                bool handled = false;

                if (midiNote == 21) {
                    // A-0: delete note at current cell
                    grid.clear(row, col);
                    if (gServerPairing.isPaired())
                        gServerPairing.sendNoteSet(song, pat, row, col);
                    handled = true;
                } else if (midiNote == 22) {
                    // A#0: insert NOTE_OFF
                    Note n;
                    n.note      = NOTE_OFF;
                    n.velocity  = VEL_DEFAULT;
                    n.effect    = 0;
                    n.param     = 0;
                    grid.set(row, col, n);
                    if (gServerPairing.isPaired())
                        gServerPairing.sendNoteSet(song, pat, row, col);
                    handled = true;
                } else {
                    // Normal note — convert MIDI to tracker note
                    int trackerNote = (int)midiNote - TRACKER_TO_MIDI_OFFSET;
                    if (trackerNote >= 1 && trackerNote <= NOTE_MAX) {
                        Note existing = grid.get(row, col);
                        Note n;
                        n.note      = (uint8_t)trackerNote;
                        n.velocity  = ui.velCapture()
                                    ? midiVelocity
                                    : ((existing.note == NOTE_EMPTY) ? VEL_DEFAULT : existing.velocity);
                        n.effect    = existing.effect;
                        n.param     = existing.param;
                        grid.set(row, col, n);
                        if (gServerPairing.isPaired()) {
                            gServerPairing.sendNoteSet(song, pat, row, col);
                            // Sound the entered note on the column's channel so
                            // the person stepping it in can hear what they typed.
                            gServerPairing.sendAuditionNote(pat, row, col);
                        }
                        handled = true;
                    }
                }

                if (handled) {
                    // Clear skipped rows (between current and next) when step > 1
                    uint8_t step = ui.stepAdvance();
                    for (uint8_t s = 1; s < step; s++) {
                        uint8_t clearRow = (row + s) % p.length;
                        if (grid.has(clearRow, col)) {
                            grid.clear(clearRow, col);
                            if (gServerPairing.isPaired())
                                gServerPairing.sendNoteSet(song, pat, clearRow, col);
                        }
                    }

                    // Advance cursor by step amount
                    uint8_t nextRow = (row + step) % p.length;
                    ui.setSelected((int8_t)nextRow, ui.selectedCol());
                    needsGridRedraw = true;
                }
            }
        }
    }

    // ── Redraw changed regions ────────────────────────────────────────────────
    if (needsFullRedraw) {
        { uint32_t t0=millis(); ui.drawAll();         DBG("[TIMING] drawAll      %lums\n", millis()-t0); }
        { uint32_t t0=millis(); display.paintLater(); DBG("[TIMING] paintLater   %lums\n", millis()-t0); }
        needsFullRedraw   = false;
        needsHeaderRedraw = false;
        needsGridRedraw   = false;
        needsStatusRedraw = false;
        return;
    }

    bool painted = false;

    if (needsHeaderRedraw) {
        { uint32_t t0=millis(); ui.drawHeader();      DBG("[TIMING] drawHeader   %lums\n", millis()-t0); }
        needsHeaderRedraw = false;
        painted = true;
    }
    if (needsStatusRedraw) {
        { uint32_t t0=millis(); ui.drawStatusBar();   DBG("[TIMING] drawStatus   %lums\n", millis()-t0); }
        needsStatusRedraw = false;
        painted = true;
    }
    if (needsGridRedraw) {
        { uint32_t t0=millis(); ui.drawGrid();        DBG("[TIMING] drawGrid     %lums\n", millis()-t0); }
        needsGridRedraw = false;
        painted = true;
    }

    if (painted) {
        { uint32_t t0=millis(); display.paintLater(); DBG("[TIMING] paintLater   %lums\n", millis()-t0); }
    }

    // Yield so the idle task runs and the core drops into low-power WAITI
    // between passes instead of busy-spinning at 240 MHz.  Nothing time-critical
    // lives at the tail of loop(); UDP/playhead draining is event-driven above.
    vTaskDelay(1);
}
