#pragma once
#include <Arduino.h>
#include "EPD_Painter_Adafruit.h"
#include "gt911_lite.h"
#include "TrackerData.h"
#include "MagiMsg.h"
#include "ConfirmDialog.h"
#include "KeyboardPopup.h"

// The longest song name: a song-list entry carries "<name>.mgt" whole in
// SL_NAME_LEN bytes, and the save / push messages hold it too.
static const uint8_t SONG_FILE_NAME_MAX = SL_NAME_LEN - 5;   // 19

// Draws the owning page under the guard's dialog / "Saving..." box.
typedef void (*SaveGuardBackdrop)(void* ctx);

// ── SaveGuard ────────────────────────────────────────────────────────────────
//
// The save prompts of the pages that save the song or replace it in memory
// (the Songs page, the setlists), so they behave the same everywhere:
//   askSaveChanges() — "SAVE CHANGES TO x?"  YES saves (as save()), NO lets
//                      the edits go, CANCEL leaves everything as it is.
//   save()           — write the opened file, or as saveAs() if there is none.
//   saveAs()         — type a name; the song is renamed to it and saved under
//                      it.  The server refuses a name another song has, and
//                      "REPLACE x?" asks before overwriting it.
// A save is only SAVED once the server says the file is written and verified,
// so a page never replaces a song whose save failed.
//
// While isOpen() the page passes poll() on and lets draw() paint (the guard
// paints its own changes, calling the backdrop to put the page underneath).

class SaveGuard {
public:
    enum class Result : uint8_t {
        BUSY,        // still open
        SAVED,       // written and verified; the opened file is now that name
        DISCARDED,   // NO to "save changes?": the edits may be replaced
        CANCELLED,   // nothing changed
        FAILED,      // not saved (failText() says why); song and name as they were
    };

    SaveGuard(EPD_PainterAdafruit& d, GT911_Lite& touch, Song& song,
              SaveGuardBackdrop backdrop, void* ctx);

    void askSaveChanges();
    void save();
    void saveAs();

    bool        isOpen()   const { return _state != State::IDLE; }
    void        draw();
    Result      poll();
    const char* failText() const { return _fail; }

    // A guard is waiting for the server's MSG_SAVE_RESULT: the main loop leaves
    // that result to it.
    static bool waiting();

private:
    enum class State : uint8_t { IDLE, ASK_CHANGES, NAMING, ASK_REPLACE, WAITING };

    EPD_PainterAdafruit& _d;
    Song&                _song;
    ConfirmDialog        _dialog;
    KeyboardPopup        _keyboard;
    SaveGuardBackdrop    _backdrop;
    void*                _ctx;

    State    _state = State::IDLE;
    char     _name[SRV_NAME_MAX] = {};       // the file to write (the keyboard edits it)
    char     _prevName[sizeof(((Song*)0)->name)] = {};   // song name before a SAVE AS renamed it
    bool     _renaming = false;              // a SAVE AS: the song takes the name
    bool     _renamed  = false;              // ...and has been sent it
    uint32_t _sentMs   = 0;
    char     _fail[24] = {};

    void   show();                 // repaint everything for the current state
    void   openKeyboard();
    void   send(bool replace);
    Result finish(Result r, const char* why = nullptr);
};
