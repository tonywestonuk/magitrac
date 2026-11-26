#pragma once
#include <Arduino.h>
#include "EPD_Painter_Adafruit.h"
#include "gt911_lite.h"
#include "TrackerData.h"
#include "SongStorage.h"
#include "SaveGuard.h"
#include "ConfirmDialog.h"
#include "UIHelpers.h"
#include "ServerPairing.h"
#include "FileBrowser.h"

// ── Layout (960×540) ──────────────────────────────────────────────────────────
//
// SERVER BROWSER — FileBrowser (see FileBrowser.h for constants):
//   y=  0  ┌─ Header (50px): title / status banner ........ [HOME x=830,w=130]┐
//   y= 50  ├─ Toolbar (55px): "1-7 of N (drag scroll - swipe left to delete)" ┤
//   y=105  ├─ 7 full-width song rows (378px), drag-scroll with inertia;
//          │  swipe a row left to reveal its DEL button ──────────────────────┤
//   y=483  ├─ [NEW][SAVE name][SAVE AS] footer (57px) ─────────────────────────┤
//   y=540  └──────────────────────────────────────────────────────────────────┘
//
// NOT CONNECTED (unpaired): header "SONGS", a two-line notice, [BACK] at
// bottom-left.  The save prompts (save changes? / SAVE AS name / replace? /
// saving) are a SaveGuard; the delete confirm is a ConfirmDialog.
//
// Files work like a PC application's.  The song has an "opened file": the
// one it was loaded from or last saved as (none after NEW).  NEW wipes the
// song to "Untitled" and writes nothing.  SAVE writes the opened file, or
// asks for a name like SAVE AS when there is none.  SAVE AS asks for a name,
// renames the song to it, saves it under that name (asking before replacing
// another song) and makes that the opened file.  Leaving unsaved edits for
// another song or NEW asks to save them first.  The opened file and the
// unsaved state live in SongDoc.

// ── Result ────────────────────────────────────────────────────────────────────

enum class SongPageResult : uint8_t {
    NONE,
    HOME,
    SONG_LOADED,
};

// ── SongPage ──────────────────────────────────────────────────────────────────

class SongPage {
public:
    SongPage(EPD_PainterAdafruit& display, GT911_Lite& touch, Song& song);

    void open();
    void draw();
    SongPageResult poll();

    // Still used by the setlist's (legacy) local-load path; harmless server-side.
    void clearLoadedFile() { _loadedFilename[0] = '\0'; }

private:
    EPD_PainterAdafruit& _d;
    GT911_Lite&          _touch;
    Song&                _song;
    ConfirmDialog        _dialog;
    FileBrowser          _browser;

    enum class State : uint8_t {
        SERVER_BROWSE,         // browsing server song list
        GUARD,                 // a SaveGuard prompt is up (see _after)
        CONFIRM_DELETE_SRV,    // confirm dialog before deleting server song
        NOT_CONNECTED,         // unpaired — client is server-only; show "pair" notice
    };

    State    _state;
    bool     _wasDown;

    char _loadedFilename[STORAGE_FILENAME_MAX];   // legacy: kept for setlist clearLoadedFile()
    int      _srvPage;          // next server list page to request while accumulating
    bool     _srvListDrawn;     // per-page latch: false = next list page not yet appended
    char     _srvPendingDeleteName[SRV_NAME_MAX];  // server song pending delete confirm
    uint32_t _srvLoadStartMs = 0;    // millis() when startServerLoad() last requested a song
    bool     _srvLoadSlow = false;   // slow-link notice already shown for this load
    // The load this page has in flight (startServerLoad → song / failure / link drop).
    bool     _srvAwaitingSong   = false;  // requested, no result yet
    bool     _srvReceivingShown = false;  // "Receiving song..." is standing in for the list
    bool     _srvRerequested    = false;  // already re-issued once after a wrong song landed
    char     _srvRequestedName[SRV_NAME_MAX];  // name asked for; "" = asked by list index
    SaveGuard _guard;
    // What waits on the guard: a load or NEW, once the edits are saved or let go.
    enum class After : uint8_t { NOTHING, LOAD, NEW };
    After    _after = After::NOTHING;
    int      _pendingLoadAbsIdx = 0; // server-list index tapped (After::LOAD)

    // Drawing
    void drawHeader(const char* title, int h);

    // Restart the server list: clear accumulated items and re-request from
    // page 0, showing `status` until the list arrives.
    void restartServerList(const char* status);
    // Request the server song at absolute list index, showing "Receiving...".
    // With no link it requests nothing and shows NOT CONNECTED over the list.
    void startServerLoad(int absIdx);
    // Repaint the browser with `title` in the header bar (the banner slot).
    void showListBanner(const char* title);
    // NEW: wipe the song (client and server) to an untitled one with no file.
    // False, with nothing changed, if the server can't be told.
    bool newSong();
    SongPageResult newSongOrBanner();   // NEW, or NOT CONNECTED if it can't be
    // Redraw the browser alone (a keyboard or dialog has closed).
    void showBrowser();
    static void guardBackdrop(void* ctx);

    void rawToScreen(int rx, int ry, int& sx, int& sy) const;
};
