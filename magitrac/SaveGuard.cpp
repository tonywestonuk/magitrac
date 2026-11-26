#include "SaveGuard.h"
#include "ServerPairing.h"
#include "SongDoc.h"
#include <string.h>

// The server answers a save within a second or two even on a busy channel;
// past this the link has gone and the save is reported as failed.
static const uint32_t SG_REPLY_MS = 10000;

static bool s_waiting = false;
bool SaveGuard::waiting() { return s_waiting; }

SaveGuard::SaveGuard(EPD_PainterAdafruit& d, GT911_Lite& touch, Song& song,
                     SaveGuardBackdrop backdrop, void* ctx)
    : _d(d), _song(song), _dialog(d, touch), _keyboard(d, touch),
      _backdrop(backdrop), _ctx(ctx) {}

// ── Starting ──────────────────────────────────────────────────────────────────

void SaveGuard::askSaveChanges() {
    const char* name = songOpenedFile()[0] ? songOpenedFile()
                     : _song.name[0]       ? _song.name : SONG_UNTITLED_NAME;
    char msg[48];
    snprintf(msg, sizeof(msg), "SAVE CHANGES TO %.*s?", (int)SONG_FILE_NAME_MAX, name);
    _dialog.open(msg, /*withCancel=*/true);
    _state = State::ASK_CHANGES;
    show();
}

void SaveGuard::save() {
    if (!songOpenedFile()[0]) { saveAs(); return; }
    strncpy(_name, songOpenedFile(), sizeof(_name) - 1);
    _name[sizeof(_name) - 1] = '\0';
    _renaming = false;
    _renamed  = false;
    send(/*replace=*/true);
}

void SaveGuard::saveAs() {
    memcpy(_prevName, _song.name, sizeof(_prevName));
    _renaming = true;
    _renamed  = false;
    // Start from the song's name (an untitled one starts blank), keeping only
    // what a file name may hold.
    _name[0] = '\0';
    if (strcmp(_song.name, SONG_UNTITLED_NAME) != 0) {
        size_t n = 0;
        for (const char* p = _song.name; *p && n < SONG_FILE_NAME_MAX; p++) {
            char c = *p;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == ' ' || c == '-' || c == '_')
                _name[n++] = c;
        }
        _name[n] = '\0';
    }
    openKeyboard();
}

void SaveGuard::openKeyboard() {
    _keyboard.open(_name, SONG_FILE_NAME_MAX + 1, /*fileName=*/true);
    _state = State::NAMING;
    show();
}

// ── Drawing ───────────────────────────────────────────────────────────────────

void SaveGuard::draw() {
    switch (_state) {
        case State::NAMING:
            _keyboard.draw();          // full screen
            break;
        case State::ASK_CHANGES:
        case State::ASK_REPLACE:
            if (_backdrop) _backdrop(_ctx);
            _dialog.draw();
            break;
        case State::WAITING: {
            if (_backdrop) _backdrop(_ctx);
            char msg[48];
            snprintf(msg, sizeof(msg), "Saving %s...", _name);
            const int w = 600, h = 120, x = (960 - w) / 2, y = (540 - h) / 2;
            _d.fillRect(x, y, w, h, COL_WHITE);
            _d.drawRect(x, y, w, h, COL_BLACK);
            _d.drawRect(x + 2, y + 2, w - 4, h - 4, COL_BLACK);
            _d.setTextSize(3);
            _d.setTextColor(COL_BLACK);
            _d.setCursor(x + (w - (int)strlen(msg) * 18) / 2, y + (h - 24) / 2);
            _d.print(msg);
            break;
        }
        default:
            break;
    }
}

void SaveGuard::show() {
    _d.fillScreen(COL_WHITE);
    draw();
    _d.paintLater();
}

// ── Saving ────────────────────────────────────────────────────────────────────

void SaveGuard::send(bool replace) {
    if (_renaming && strcmp(_song.name, _name) != 0) {
        // The saved file carries the new name, so the server's copy takes it
        // first (it already has every other edit).
        strncpy(_song.name, _name, sizeof(_song.name) - 1);
        _song.name[sizeof(_song.name) - 1] = '\0';
        gServerPairing.sendSongPatch(_song, _song.name, sizeof(_song.name));
        _renamed = true;
    }
    if (!gServerPairing.sendSaveActive(_name, /*isAutosave=*/false, replace)) {
        finish(Result::FAILED, "NOT CONNECTED");
        return;
    }
    _sentMs   = millis();
    _state    = State::WAITING;
    s_waiting = true;
    show();
}

SaveGuard::Result SaveGuard::finish(Result r, const char* why) {
    if ((r == Result::FAILED || r == Result::CANCELLED) && _renamed) {
        // Not saved under the new name: the song keeps its old one, so a
        // later SAVE can't write the opened file under a name it isn't.
        memcpy(_song.name, _prevName, sizeof(_prevName));
        gServerPairing.sendSongPatch(_song, _song.name, sizeof(_song.name));
    }
    _renamed  = false;
    s_waiting = false;
    _state    = State::IDLE;
    strncpy(_fail, why ? why : "", sizeof(_fail) - 1);
    _fail[sizeof(_fail) - 1] = '\0';
    return r;
}

// ── Poll ──────────────────────────────────────────────────────────────────────

SaveGuard::Result SaveGuard::poll() {
    switch (_state) {
    case State::IDLE:
        return Result::CANCELLED;

    case State::ASK_CHANGES:
        if (!_dialog.poll()) return Result::BUSY;
        if (_dialog.cancelled()) return finish(Result::CANCELLED);
        if (!_dialog.confirmed()) return finish(Result::DISCARDED);
        save();
        return _state == State::IDLE ? Result::FAILED : Result::BUSY;   // send() finished it

    case State::NAMING: {
        if (!_keyboard.poll()) return Result::BUSY;
        if (!_keyboard.isDone()) return finish(Result::CANCELLED);
        // FAT drops leading / trailing spaces from a file name: so do we.
        char* s = _name;
        while (*s == ' ') s++;
        memmove(_name, s, strlen(s) + 1);
        size_t n = strlen(_name);
        while (n > 0 && _name[n - 1] == ' ') _name[--n] = '\0';
        if (!n) return finish(Result::CANCELLED);
        send(/*replace=*/false);
        return _state == State::IDLE ? Result::FAILED : Result::BUSY;   // send() finished it
    }

    case State::ASK_REPLACE:
        if (!_dialog.poll()) return Result::BUSY;
        if (_dialog.confirmed()) {
            send(/*replace=*/true);
            return _state == State::IDLE ? Result::FAILED : Result::BUSY;   // send() finished it
        }
        openKeyboard();                 // NO: pick another name
        return Result::BUSY;

    case State::WAITING:
        if (gServerPairing.saveResultPending()) {
            bool autosave = gServerPairing.saveResultIsAutosave();
            bool ours = !autosave && strcasecmp(gServerPairing.saveResultName(), _name) == 0;
            bool ok     = gServerPairing.saveResultOk();
            bool exists = gServerPairing.saveResultExists();
            gServerPairing.clearSaveResult();
            if (!ours) {                             // an autosave's answer
                if (autosave && !ok) songAutosaveRetryLater();
                return Result::BUSY;
            }
            s_waiting = false;
            if (ok) {
                markSongClean();
                songSetOpenedFile(_name);
                _renamed = false;                    // it stands
                return finish(Result::SAVED);
            }
            if (exists) {
                char msg[48];
                snprintf(msg, sizeof(msg), "REPLACE %s?", _name);
                _dialog.open(msg);
                _state = State::ASK_REPLACE;
                show();
                return Result::BUSY;
            }
            return finish(Result::FAILED, "SAVE FAILED");
        }
        if (millis() - _sentMs > SG_REPLY_MS) return finish(Result::FAILED, "SAVE FAILED - NO REPLY");
        return Result::BUSY;
    }
    return Result::BUSY;
}
