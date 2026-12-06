#include "SongPage.h"
#include "ServerPairing.h"
#include "SongDoc.h"
#include <Arduino.h>
#include <string.h>
#include <stdio.h>

// Header-bar banner: a load was asked for with no link, or the link dropped
// while it was awaited.  (A failed save shows the guard's failText().)
static const char* const NOT_CONNECTED_TITLE = "NOT CONNECTED";

// File stem ("<name>", no ".mgt") of the song push the server last completed;
// "" when it reports no file.  Copied out at once — the pairing layer rewrites
// its buffer on the link task when the next push lands.
static void pushedSongStem(char* out, size_t outSize) {
    const char* f = gServerPairing.pushedSongFile();
    strncpy(out, f ? f : "", outSize - 1);
    out[outSize - 1] = '\0';
    size_t n = strlen(out);
    if (n >= 4 && strcasecmp(out + n - 4, ".mgt") == 0) out[n - 4] = '\0';
}

// ── Constructor ───────────────────────────────────────────────────────────────

SongPage::SongPage(EPD_PainterAdafruit& display, GT911_Lite& touch, Song& song)
    : _d(display)
    , _touch(touch)
    , _song(song)
    , _dialog(display, touch)
    , _guard(display, touch, song, &SongPage::guardBackdrop, this)
    , _browser(display, touch)
    , _versions(display, touch)
    , _state(State::NOT_CONNECTED)
    , _wasDown(false)
    , _srvPage(0)
    , _srvListDrawn(false)
{
    _loadedFilename[0]       = '\0';
    _srvPendingDeleteName[0] = '\0';
    _srvRequestedName[0]     = '\0';
}

// ── open() ────────────────────────────────────────────────────────────────────

void SongPage::open() {
    _wasDown = _touch.isTouched;
    // Do NOT clear _loadedFilename — preserves current file across opens.
    _srvAwaitingSong     = false;     // no load of this page's is in flight
    _srvReceivingShown   = false;
    _srvRerequested      = false;
    _srvRequestedName[0] = '\0';

    if (gServerPairing.isPaired()) {
        // Connected to server — open server browser directly.  The server list
        // is a drag-scroll list that accumulates every page into one list.
        gServerPairing.resetBrowse();
        gServerPairing.clearLoadFail();   // a stale failure isn't this page's
        gServerPairing.requestSongList(0);
        _srvPage      = 0;
        _srvListDrawn = false;
        _state = State::SERVER_BROWSE;
        _browser.open();
        _browser.setTitle("SERVER");
        _browser.setLoadedName(songOpenedFile());
        _browser.clearItems();
        _browser.setStatusText("Loading...");
    } else {
        // Not connected — the client is server-only, so there's nothing to
        // browse locally.  Show a notice prompting the user to pair.
        _state = State::NOT_CONNECTED;
    }
}

// ── draw() ────────────────────────────────────────────────────────────────────

void SongPage::draw() {
    switch (_state) {
        case State::SERVER_BROWSE:
            _browser.draw();
            break;
        case State::GUARD:
            _guard.draw();
            break;
        case State::CONFIRM_DELETE_SRV:
            _browser.draw();
            _dialog.draw();
            break;
        case State::VERSIONS:
            _browser.draw();
            _versions.draw();
            break;
        case State::NOT_CONNECTED: {
            drawHeader("SONGS", 50);
            _d.setTextSize(3);
            _d.setTextColor(COL_BLACK);
            const char* l1 = "Not connected.";
            const char* l2 = "Pair to a server to load songs.";
            _d.setCursor((960 - (int)strlen(l1) * 18) / 2, 210);
            _d.print(l1);
            _d.setCursor((960 - (int)strlen(l2) * 18) / 2, 260);
            _d.print(l2);
            uiButton(_d, 0, 483, 160, 57, "BACK", COL_BLACK, COL_WHITE, 3);
            break;
        }
    }
}

// ── poll() ────────────────────────────────────────────────────────────────────

SongPageResult SongPage::poll() {

    // ── NOT_CONNECTED — server-only notice; the BACK button returns home ──────
    if (_state == State::NOT_CONNECTED) {
        if (_touch.read()) {
            bool down = _touch.isTouched;
            int sx, sy;
            rawToScreen(_touch.x, _touch.y, sx, sy);
            if (!down && _wasDown) {
                _wasDown = false;
                if (sx >= 0 && sx < 160 && sy >= 483) return SongPageResult::HOME;
            } else if (down && !_wasDown) {
                _wasDown = true;
            }
        }
        return SongPageResult::NONE;
    }

    // ── CONFIRM_DELETE_SRV ────────────────────────────────────────────────────
    if (_state == State::CONFIRM_DELETE_SRV) {
        if (_dialog.poll()) {
            if (_dialog.confirmed() && _srvPendingDeleteName[0] != '\0') {
                const char* name = _srvPendingDeleteName;
                gServerPairing.deleteSongOnServer(name);
                if (strcasecmp(name, songOpenedFile()) == 0) songSetOpenedFile("");
                _srvPendingDeleteName[0] = '\0';
                restartServerList("Loading...");
            }
            _state = State::SERVER_BROWSE;
            _d.fillScreen(COL_WHITE);
            _browser.draw();
            _d.paintLater();
        }
        return SongPageResult::NONE;
    }

    // ── VERSIONS — a held song's saved versions; tap one to load it ──────────
    if (_state == State::VERSIONS) {
        if (gServerPairing.songVersionsPending()) {
            const MsgSongVersions& m = gServerPairing.songVersions();
            if (!_versionsAnswered && strcasecmp(m.name, _versions.name()) == 0) {
                _versionsAnswered = true;
                _versions.setVersions(m);
            }
            gServerPairing.clearSongVersions();
        } else if (!_versionsAnswered && !_versionsWaitShown) {
            // A late answer still fills the list in.
            if (!gServerPairing.isPaired()) {
                _versionsWaitShown = true;
                _versions.setStatus("Not connected");
            } else if (millis() - _versionsAskMs > 5000) {
                _versionsWaitShown = true;
                _versions.setStatus("No answer yet...");
            }
        }
        VersionPopup::Result v = _versions.poll();
        if (v == VersionPopup::Result::NONE) return SongPageResult::NONE;
        _state = State::SERVER_BROWSE;
        if (v == VersionPopup::Result::PICKED) {
            if (!songIsDirty()) {
                startServerLoad(_versionsIdx, _versions.picked());
                return SongPageResult::NONE;
            }
            _pendingLoadAbsIdx  = _versionsIdx;
            _pendingLoadVersion = _versions.picked();
            _after = After::LOAD;
            _state = State::GUARD;
            _guard.askSaveChanges();
            return SongPageResult::NONE;
        }
        showBrowser();
        return SongPageResult::NONE;
    }

    // ── GUARD — a save prompt (save changes? / name / replace / saving) ──────
    // When it ends, carry on with what was waiting on it: a NEW or a load goes
    // ahead once the edits are saved or let go, never after a failed save.
    if (_state == State::GUARD) {
        SaveGuard::Result g = _guard.poll();
        if (g == SaveGuard::Result::BUSY) return SongPageResult::NONE;
        After a = _after;
        _after = After::NOTHING;
        _state = State::SERVER_BROWSE;
        _browser.setLoadedName(songOpenedFile());
        if (g == SaveGuard::Result::SAVED || g == SaveGuard::Result::DISCARDED) {
            _browser.setTitle("SERVER");
            if (a == After::NEW) return newSongOrBanner();
            if (a == After::LOAD) {
                startServerLoad(_pendingLoadAbsIdx, _pendingLoadVersion);
                return SongPageResult::NONE;
            }
            if (g == SaveGuard::Result::SAVED) restartServerList("Loading...");   // a new file shows
        } else if (g == SaveGuard::Result::FAILED) {
            _browser.setTitle(_guard.failText());
        }
        showBrowser();
        return SongPageResult::NONE;
    }

    // ── SERVER_BROWSE ─────────────────────────────────────────────────────────
    if (_state == State::SERVER_BROWSE) {
        BrowseState bs = gServerPairing.browseState();

        // A song push completed.
        if (bs == BrowseState::SONG_READY) {
            char stem[SRV_NAME_MAX];
            pushedSongStem(stem, sizeof(stem));
            if (_srvAwaitingSong && !_srvRerequested &&
                _srvRequestedName[0] != '\0' &&
                strcasecmp(stem, _srvRequestedName) != 0) {
                // Not the song this page asked for — e.g. the reconnect pull
                // of the previous song landing ahead of our reply.  Take
                // nothing from it; ask again and keep waiting.  Once only:
                // whatever arrives after the re-request is accepted, so two
                // sides that disagree about a name cannot loop.
                Serial.printf("[SongPage] got '%s' while waiting for '%s' — re-requesting\n",
                              stem, _srvRequestedName);
                _srvRerequested = true;
                gServerPairing.requestSongLoadByName(_srvRequestedName, _srvRequestedVersion);
                _srvLoadStartMs = millis();
            } else if (gServerPairing.copySong(&_song)) {
                _loadedFilename[0] = '\0';
                // Identity is the FILE the server read, not the name field
                // inside it (which can be blank or out of step with the file);
                // the server says whether it has unsaved changes.
                songAdoptPushed();
                _srvAwaitingSong   = false;
                _srvReceivingShown = false;
                gServerPairing.resetBrowse();
                return SongPageResult::SONG_LOADED;
            } else {
                // Corrupt data — show the list again
                _srvAwaitingSong = false;
                restartServerList("Loading...");
            }
        }

        // The server answered the load with a failure (file missing, SD read
        // error, not a song…).  It kept its previous song and so do we — just
        // bring the list back straight away.  The reason goes in the header
        // bar, which stays put once the list has redrawn over the status line.
        if (gServerPairing.loadFailPending()) {
            char title[24];
            snprintf(title, sizeof(title), "LOAD FAILED - %s",
                     gServerPairing.loadFailText());
            gServerPairing.clearLoadFail();
            Serial.printf("[SongPage] %s\n", title);
            _browser.setTitle(title);
            _srvAwaitingSong = false;         // that was the answer
            _srvLoadSlow = true;              // not a slow link — no second notice
            restartServerList("Load failed on server");
            _d.fillScreen(COL_WHITE);
            _browser.draw();
            _d.paintLater();
        }

        // The load in flight ended with neither a song nor a failure report:
        // the link dropped (the pairing layer resets the browse state when it
        // does).  Nothing more will arrive for that request, so give up on it
        // and bring the list back rather than sit on "Receiving song...".
        if (_srvAwaitingSong &&
            (!gServerPairing.isPaired() ||
             (_srvReceivingShown && bs != BrowseState::WAITING_SONG &&
                                    bs != BrowseState::SONG_READY))) {
            Serial.println("[SongPage] link dropped while waiting for a song");
            _srvAwaitingSong = false;
            if (_srvReceivingShown) {
                _srvReceivingShown = false;
                _browser.restoreItems();
            }
            if (_browser.itemCount() == 0) _browser.setStatusText("Not connected");
            showListBanner(NOT_CONNECTED_TITLE);
        }

        // A list page arrived — append its entries, then request the next page
        // until the whole (server-sorted) list is accumulated, then draw.
        if (bs == BrowseState::LIST_READY && !_srvListDrawn) {
            _srvListDrawn = true;   // this page consumed
            int c = gServerPairing.listCount();
            for (int i = 0; i < c; i++) _browser.addItem(gServerPairing.listName(i));

            if (_srvPage + 1 < gServerPairing.listTotalPages()) {
                _srvPage++;
                _srvListDrawn = false;            // expect the next page
                gServerPairing.requestSongList(_srvPage);
            } else {
                _browser.setLoadedName(songOpenedFile());
                _browser.setStatusText("");
                _d.fillScreen(COL_WHITE);
                _browser.draw();
                _d.paintLater();
            }
        }

        // Slow load (8 s) — bring the list back so the page stays usable, but
        // do NOT resetBrowse(): that zeroes the receive counters under a
        // stream that is still arriving, so a song that lands at 9 s could
        // never complete.  On a crowded 2.4 GHz channel TCP finishes late,
        // not never — the SONG_READY check above still loads it whenever it
        // lands.  If the socket really died, the reconnect pull recovers.
        if (_srvAwaitingSong && bs == BrowseState::WAITING_SONG && !_srvLoadSlow &&
            millis() - _srvLoadStartMs > 8000) {
            _srvLoadSlow = true;
            Serial.println("[SongPage] slow server load — keeping the stream, showing list");
            restartServerList("Slow link - still receiving...");
        }

        FileBrowserResult r = _browser.poll();
        switch (r.event) {

        case FileBrowserEvent::HOME:
            gServerPairing.resetBrowse();
            return SongPageResult::HOME;

        case FileBrowserEvent::NEW:
            if (!songIsDirty()) return newSongOrBanner();
            _after = After::NEW;
            _state = State::GUARD;
            _guard.askSaveChanges();
            break;

        case FileBrowserEvent::SAVE:
            _after = After::NOTHING;
            _state = State::GUARD;
            _guard.save();              // a song with no file asks for a name
            if (!_guard.isOpen()) {     // never left: the link is down
                _state = State::SERVER_BROWSE;
                showListBanner(_guard.failText());
            }
            break;

        case FileBrowserEvent::SAVE_AS:
            _after = After::NOTHING;
            _state = State::GUARD;
            _guard.saveAs();
            break;

        case FileBrowserEvent::ITEM_TAP:
            // Unsaved edits: offer to save them before the tapped song
            // replaces them.
            if (!songIsDirty()) { startServerLoad(r.index, 0); break; }
            _pendingLoadAbsIdx  = r.index;
            _pendingLoadVersion = 0;
            _after = After::LOAD;
            _state = State::GUARD;
            _guard.askSaveChanges();
            break;

        case FileBrowserEvent::ITEM_HOLD:
            // The song's saved versions, to load an older one.  Opened even
            // with no link (it says so), so it always takes the hold's lift.
            _versionsIdx       = r.index;
            _versionsAnswered  = false;
            _versionsWaitShown = false;
            _versionsAskMs     = millis();
            _versions.open(_browser.itemName(r.index));
            gServerPairing.requestSongVersions(_browser.itemName(r.index));
            _state = State::VERSIONS;
            _d.fillScreen(COL_WHITE);
            _browser.draw();
            _versions.draw();
            _d.paintLater();
            break;

        case FileBrowserEvent::ITEM_DELETE:
            strncpy(_srvPendingDeleteName, _browser.itemName(r.index),
                    sizeof(_srvPendingDeleteName) - 1);
            _srvPendingDeleteName[sizeof(_srvPendingDeleteName) - 1] = '\0';
            _dialog.open("DELETE SERVER FILE?");
            _state = State::CONFIRM_DELETE_SRV;
            _d.fillScreen(COL_WHITE);
            _browser.draw();
            _dialog.draw();
            _d.paintLater();
            break;

        default:
            break;
        }
        return SongPageResult::NONE;
    }

    return SongPageResult::NONE;
}

// ── Drawing ───────────────────────────────────────────────────────────────────

void SongPage::drawHeader(const char* title, int h) {
    _d.fillRect(0, 0, 960, h, COL_BLACK);
    _d.setTextSize(3);
    _d.setTextColor(COL_WHITE);
    int tw = (int)strlen(title) * 18;
    _d.setCursor((960 - tw) / 2, (h - 24) / 2);
    _d.print(title);
}

// Restart the server list: clear accumulated items and re-request from page 0.
void SongPage::restartServerList(const char* status) {
    _srvPage      = 0;
    _srvListDrawn = false;
    _srvReceivingShown = false;   // the list is on its way back in
    _browser.clearItems();
    _browser.setStatusText(status);
    gServerPairing.requestSongList(0);
}

// Request the server song at absolute list index and show "Receiving song...".
// Asked for by name where the list entry is known to be whole; otherwise by
// the flat list index mapped to the server's page/index (same sorted order).
void SongPage::startServerLoad(int absIdx, uint16_t version) {
    if (!gServerPairing.isPaired()) {
        // No link: the request would go nowhere and "Receiving song..." would
        // never end.  Keep the list and say why nothing happened.
        showListBanner(NOT_CONNECTED_TITLE);
        return;
    }
    // Ask by name: an index only means something against the directory scan
    // the server made for the list, and it rescans for the load — a scan that
    // comes back different (or short) would fetch the wrong song, or none.
    // A list entry carries SL_NAME_LEN - 1 chars of "<name>.mgt", so a name of
    // up to SL_NAME_LEN - 5 chars is known to be whole; a longer one may be
    // truncated, and only the index can still identify that file.  (Names are
    // at most SONG_FILE_NAME_MAX = SL_NAME_LEN - 5, so a version always goes
    // by name.)
    const char* nm = _browser.itemName(absIdx);
    _srvRequestedName[0] = '\0';
    _srvRequestedVersion = version;
    if (nm[0] != '\0' && strlen(nm) <= SL_NAME_LEN - 5) {
        // Remembered so a different song landing first is not taken for it.
        strncpy(_srvRequestedName, nm, sizeof(_srvRequestedName) - 1);
        _srvRequestedName[sizeof(_srvRequestedName) - 1] = '\0';
        gServerPairing.requestSongLoadByName(_srvRequestedName, version);
    } else {
        // By index (always the latest): no name to check the reply against —
        // accept what comes.
        gServerPairing.requestSongLoad((uint8_t)(absIdx / SL_PER_PKT),
                                       (uint8_t)(absIdx % SL_PER_PKT));
    }
    _srvAwaitingSong   = true;
    _srvReceivingShown = true;
    _srvRerequested    = false;
    _browser.setTitle("SERVER");       // drop any earlier banner
    _srvLoadStartMs = millis();
    _srvLoadSlow    = false;
    _srvListDrawn   = false;
    // Set the list aside rather than clear it: if the link drops, it comes
    // straight back (there would be no way to fetch it again).
    _browser.hideItems();
    _browser.setStatusText("Receiving song...");
    _d.fillScreen(COL_WHITE);
    _browser.draw();
    _d.paintLater();
}

void SongPage::showListBanner(const char* title) {
    _browser.setTitle(title);
    showBrowser();
}

void SongPage::showBrowser() {
    _d.fillScreen(COL_WHITE);
    _browser.draw();
    _d.paintLater();
}

bool SongPage::newSong() {
    if (!gServerPairing.sendNewSong()) return false;   // server first: never out of step
    initSong(&_song);
    strncpy(_song.name, SONG_UNTITLED_NAME, sizeof(_song.name) - 1);   // as the server does
    songSetOpenedFile("");          // no file until a SAVE AS names one
    _srvAwaitingSong   = false;     // any load in flight is moot now
    _srvReceivingShown = false;
    markSongClean();
    return true;
}

SongPageResult SongPage::newSongOrBanner() {
    if (newSong()) return SongPageResult::SONG_LOADED;
    showListBanner(NOT_CONNECTED_TITLE);
    return SongPageResult::NONE;
}

void SongPage::guardBackdrop(void* ctx) {
    static_cast<SongPage*>(ctx)->_browser.draw();
}

// ── Helpers ───────────────────────────────────────────────────────────────────

void SongPage::rawToScreen(int rx, int ry, int& sx, int& sy) const {
    sx = ry;
    sy = 540 - rx;
}
