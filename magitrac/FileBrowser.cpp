#include "FileBrowser.h"
#include "Constants.h"   // INERTIA_DECAY, INERTIA_MIN_VEL
#include <Arduino.h>     // millis, abs
#include <string.h>
#include <stdio.h>
#include <math.h>

// ── Constructor ───────────────────────────────────────────────────────────────

FileBrowser::FileBrowser(EPD_PainterAdafruit& d, GT911_Lite& touch)
    : _d(d), _touch(touch)
    , _wasDown(false)
    , _itemCount(0)
    , _hiddenCount(0), _hiddenScroll(0)
    , _scroll(0)
    , _dragStartY(0), _dragStartScroll(0)
    , _scrollF(0.0f), _inertiaVel(0.0f), _inertiaActive(false), _inertiaMs(0)
    , _velSampleY(0), _velSampleMs(0), _suppressTap(false)
    , _dragStartX(0), _gestureDir(0), _pressRow(-1), _pressMs(0), _swipeItem(-1)
{
    _title[0]      = '\0';
    _loadedName[0] = '\0';
    _statusText[0] = '\0';
}

// ── Configuration ─────────────────────────────────────────────────────────────

void FileBrowser::open() {
    if (!_items) {
        size_t bytes = (size_t)FB_MAX_ITEMS * STORAGE_FILENAME_MAX;
        _items = (char (*)[STORAGE_FILENAME_MAX])ps_malloc(bytes);
        if (!_items) _items = (char (*)[STORAGE_FILENAME_MAX])malloc(bytes);
        if (!_items) Serial.println("[FB] item list alloc FAILED — list will be empty");
    }
    _wasDown   = _touch.isTouched;
    _scroll    = 0;
    _scrollF   = 0.0f;
    _inertiaVel = 0.0f;
    _inertiaActive = false;
    _suppressTap = false;
    _gestureDir = 0;
    _swipeItem  = -1;
}

void FileBrowser::setTitle(const char* title) {
    strncpy(_title, title, sizeof(_title) - 1);
    _title[sizeof(_title) - 1] = '\0';
}

void FileBrowser::setLoadedName(const char* name) {
    strncpy(_loadedName, name, sizeof(_loadedName) - 1);
    _loadedName[sizeof(_loadedName) - 1] = '\0';
}

void FileBrowser::setStatusText(const char* text) {
    strncpy(_statusText, text, sizeof(_statusText) - 1);
    _statusText[sizeof(_statusText) - 1] = '\0';
}

void FileBrowser::clearItems() {
    _itemCount   = 0;
    _hiddenCount = 0;
}

void FileBrowser::hideItems() {
    if (_itemCount > 0) {
        _hiddenCount  = _itemCount;
        _hiddenScroll = _scroll;
        _itemCount    = 0;
    }
    _swipeItem     = -1;
    _inertiaActive = false;
}

void FileBrowser::restoreItems() {
    if (_hiddenCount <= 0) return;
    _itemCount     = _hiddenCount;
    _hiddenCount   = 0;
    _scroll        = _hiddenScroll;
    _scrollF       = (float)_scroll;
    _inertiaActive = false;
    _swipeItem     = -1;
}

void FileBrowser::addItem(const char* name) {
    if (!_items || _itemCount >= FB_MAX_ITEMS) return;
    _hiddenCount = 0;   // a new list replaces whatever hideItems() set aside
    strncpy(_items[_itemCount], name, STORAGE_FILENAME_MAX - 1);
    _items[_itemCount][STORAGE_FILENAME_MAX - 1] = '\0';
    _itemCount++;
}

// ── Draw ──────────────────────────────────────────────────────────────────────

void FileBrowser::drawHeader() {
    _d.fillRect(0, 0, 960, FB_HDR_H, COL_BLACK);
    _d.setTextSize(3);
    _d.setTextColor(COL_WHITE);
    int tw = (int)strlen(_title) * 18;
    _d.setCursor((960 - tw) / 2, (FB_HDR_H - 24) / 2);
    _d.print(_title);

    // Right: HOME (exit).  Deleting is a per-row swipe — no header DEL button.
    uiButton(_d, FB_HOME_X, 0, FB_HOME_W, FB_HDR_H, "HOME", COL_BLACK, COL_WHITE, 3);
}

void FileBrowser::drawFooter() {
    _d.drawFastHLine(0, FB_FOOT_Y, 960, COL_BLACK);

    // With no opened file SAVE still works: it asks for a name, as SAVE AS.
    char saveLabel[32] = "SAVE";
    if (_loadedName[0] != '\0')
        snprintf(saveLabel, sizeof(saveLabel), "SAVE %s", _loadedName);

    uiButton(_d, FB_NEW_X,    FB_FBTN_Y, FB_NEW_W,    FB_FBTN_H,
             "NEW",     COL_WHITE, COL_BLACK, 3);
    // A long name drops to the small font (12 px a character, not 18).
    uint8_t saveSize = (int)strlen(saveLabel) * 18 <= FB_SAVE_W - 16 ? 3 : 2;
    uiButton(_d, FB_SAVE_X,   FB_FBTN_Y, FB_SAVE_W,   FB_FBTN_H,
             saveLabel, COL_WHITE, COL_BLACK, saveSize);
    uiButton(_d, FB_SAVEAS_X, FB_FBTN_Y, FB_SAVEAS_W, FB_FBTN_H,
             "SAVE AS", COL_WHITE, COL_BLACK, 3);
}

void FileBrowser::draw() {
    drawHeader();
    drawListToolbar();
    drawList();
    drawFooter();
}

// ── Item list (drag-scroll, single column) ──────────────────────────────────

int FileBrowser::maxScroll() const {
    int m = _itemCount - FB_LIST_ROWS;
    return m > 0 ? m : 0;
}

void FileBrowser::drawListToolbar() {
    _d.fillRect(0, FB_HDR_H, 960, FB_TOOL_H, COL_WHITE);
    _d.drawFastHLine(0, FB_HDR_H + FB_TOOL_H - 1, 960, COL_BLACK);
    if (_itemCount == 0) return;   // body shows the status / empty message
    int first = _scroll + 1;
    int last  = _scroll + FB_LIST_ROWS;
    if (last > _itemCount) last = _itemCount;
    char hint[96];
    snprintf(hint, sizeof(hint),
             "%d-%d of %d  (drag scroll - swipe left to delete - hold for versions)",
             first, last, _itemCount);
    _d.setTextSize(2);
    _d.setTextColor(COL_BLACK);
    int tw = (int)strlen(hint) * 12;
    _d.setCursor((960 - tw) / 2, FB_HDR_H + (FB_TOOL_H - 16) / 2);
    _d.print(hint);
}

void FileBrowser::drawList() {
    _d.fillRect(0, FB_LIST_Y, 960, FB_FOOT_Y - FB_LIST_Y, COL_WHITE);

    if (_itemCount == 0) {
        const char* msg = _statusText[0] ? _statusText : "No songs";
        int y = FB_LIST_Y + (FB_LIST_ROWS / 2) * FB_LROW_H;
        _d.setTextSize(3);
        _d.setTextColor(COL_BLACK);
        _d.setCursor(20, y + (FB_LROW_H - 24) / 2);
        _d.print(msg);
        return;
    }

    for (int vi = 0; vi < FB_LIST_ROWS; vi++) {
        int idx = _scroll + vi;
        if (idx >= _itemCount) break;
        int y = FB_LIST_Y + vi * FB_LROW_H;

        bool isLoaded = (_loadedName[0] != '\0' &&
                         strcmp(_items[idx], _loadedName) == 0);

        _d.fillRect(8, y + 2, 944, FB_LROW_H - 4, COL_WHITE);
        _d.drawRect(8, y + 2, 944, FB_LROW_H - 4, COL_BLACK);

        _d.setTextSize(3);
        _d.setTextColor(COL_BLACK);
        _d.setCursor(24, y + (FB_LROW_H - 24) / 2);
        _d.print(_items[idx]);
        if (isLoaded) {  // bold simulation
            _d.setCursor(25, y + (FB_LROW_H - 24) / 2);
            _d.print(_items[idx]);
        }

        // Swipe-revealed DEL button on this row (drawn over the right edge).
        if (idx == _swipeItem) {
            int dxL = 952 - FB_ROWDEL_W;
            _d.fillRect(dxL, y + 2, FB_ROWDEL_W - 2, FB_LROW_H - 4, COL_BLACK);
            _d.setTextColor(COL_WHITE);
            _d.setCursor(dxL + (FB_ROWDEL_W - 3 * 18) / 2, y + (FB_LROW_H - 24) / 2);
            _d.print("DEL");
        }
    }
}

bool FileBrowser::hitRowDel(int sx, int sy) const {
    if (_swipeItem < 0) return false;
    int vi = _swipeItem - _scroll;
    if (vi < 0 || vi >= FB_LIST_ROWS) return false;
    int y = FB_LIST_Y + vi * FB_LROW_H;
    return (sy >= y && sy < y + FB_LROW_H &&
            sx >= 952 - FB_ROWDEL_W && sx < 952);
}

int FileBrowser::hitListItem(int sx, int sy) const {
    if (sx < 8 || sx >= 952) return -1;
    if (sy < FB_LIST_Y || sy >= FB_FOOT_Y) return -1;
    int vi  = (sy - FB_LIST_Y) / FB_LROW_H;
    int idx = _scroll + vi;
    return (idx >= 0 && idx < _itemCount) ? idx : -1;
}

// ── Poll ──────────────────────────────────────────────────────────────────────

// Advance the fling one tick — called on finger-up frames.  Row-granular on
// e-paper (each integer step is a repaint), fractional truth in _scrollF.
void FileBrowser::coastInertia() {
    if (!_inertiaActive) return;
    uint32_t now = millis();
    float dt = (float)(now - _inertiaMs) / 1000.0f;
    if (dt <= 0.0f) return;
    _inertiaMs = now;

    _scrollF   += _inertiaVel * dt;
    _inertiaVel *= expf(-INERTIA_DECAY * dt);

    int mx = maxScroll();
    if (_scrollF < 0.0f)      { _scrollF = 0.0f;      _inertiaVel = 0.0f; }
    if (_scrollF > (float)mx) { _scrollF = (float)mx; _inertiaVel = 0.0f; }

    int ns = (int)(_scrollF + 0.5f);
    if (ns != _scroll) {
        _scroll = ns;
        drawListToolbar();
        drawList();
        _d.paintLater();
    }
    if (fabsf(_inertiaVel) < INERTIA_MIN_VEL) _inertiaActive = false;
}

FileBrowserResult FileBrowser::poll() {
    FileBrowserResult r { FileBrowserEvent::NONE, -1 };

    bool ev   = _touch.read();
    bool down = ev ? _touch.isTouched : _wasDown;   // no event → state unchanged
    int sx, sy;
    rawToScreen(_touch.x, _touch.y, sx, sy);

    // Finger up and the release already processed → coast the fling.
    if (!down && !_wasDown) {
        coastInertia();
        return r;
    }

    if (down && !_wasDown) {
        // ── Press ── stop any coast; begin a gesture.
        _wasDown         = true;
        _dragStartX      = sx;
        _dragStartY      = sy;
        _dragStartScroll = _scroll;
        _gestureDir      = 0;
        _pressRow        = hitListItem(sx, sy);
        _pressMs         = millis();
        _velSampleY      = sy;
        _velSampleMs     = millis();
        _suppressTap     = _inertiaActive;   // a coast was running → tap only stops it
        _inertiaActive   = false;
        _inertiaVel      = 0.0f;
        _scrollF         = (float)_scroll;
        return r;
    }

    if (down && _wasDown) {
        // ── Hold ── a row pressed and kept still.  This runs on idle frames
        // too (no new event while the finger rests), so it gates on the
        // panel's current finger-down: a slow loop must never turn a tap into
        // a hold.  The finger is still down as the caller's popup opens, so
        // this gesture ends here — the popup swallows its lift.
        if (_gestureDir == 0 && _pressRow >= 0 && _pressRow < _itemCount &&
            _swipeItem < 0 && _touch.isTouched && millis() - _pressMs >= FB_HOLD_MS) {
            _wasDown     = false;
            _suppressTap = false;
            r.event = FileBrowserEvent::ITEM_HOLD;
            r.index = _pressRow;
            return r;
        }

        // ── Move ── decide gesture direction, then scroll or reveal.
        int dx = sx - _dragStartX;
        int dy = sy - _dragStartY;

        if (_gestureDir == 0) {
            if (abs(dy) >= FB_LIST_DRAG_THRESH && abs(dy) >= abs(dx)) {
                _gestureDir = 1;                          // vertical scroll
                if (_swipeItem >= 0) { _swipeItem = -1; drawList(); _d.paintLater(); }
            } else if (abs(dx) >= FB_SWIPE_THRESH && abs(dx) > abs(dy)) {
                _gestureDir = 2;                          // horizontal swipe
            }
        }

        if (_gestureDir == 1) {
            int rowDelta  = -dy / FB_LROW_H;
            int newScroll = _dragStartScroll + rowDelta;
            if (newScroll < 0)           newScroll = 0;
            if (newScroll > maxScroll()) newScroll = maxScroll();
            if (newScroll != _scroll) {
                _scroll  = newScroll;
                _scrollF = (float)newScroll;
                drawListToolbar();
                drawList();
                _d.paintLater();
            }
            // Sample velocity (rows/sec of scroll) for the fling; a pause before
            // release naturally decays it to ~0 (no fling).
            uint32_t now = millis();
            uint32_t sdt = now - _velSampleMs;
            if (sdt >= 15) {
                _inertiaVel  = -(float)(sy - _velSampleY) * 1000.0f
                             / (float)FB_LROW_H / (float)sdt;
                _velSampleY  = sy;
                _velSampleMs = now;
            }
        } else if (_gestureDir == 2) {
            // Reveal DEL on a left-swipe of the pressed row; a right-swipe hides.
            int want = (dx <= -FB_SWIPE_THRESH && _pressRow >= 0 &&
                        _pressRow < _itemCount) ? _pressRow : -1;
            if (want != _swipeItem) {
                _swipeItem = want;
                drawList();
                _d.paintLater();
            }
        }
        return r;
    }

    // ── Release ──
    _wasDown = false;

    if (_gestureDir == 1) {                       // end of a scroll → maybe fling
        _gestureDir = 0;
        if (fabsf(_inertiaVel) >= INERTIA_MIN_VEL) {
            _inertiaActive = true;
            _inertiaMs     = millis();
            _scrollF       = (float)_scroll;
        }
        return r;                                 // swallow tap
    }
    if (_gestureDir == 2) { _gestureDir = 0; return r; }   // swipe handled

    // A tap.  If a DEL is revealed: its button deletes, anywhere else dismisses.
    if (_swipeItem >= 0) {
        if (hitRowDel(sx, sy)) {
            r.event = FileBrowserEvent::ITEM_DELETE;
            r.index = _swipeItem;                 // caller shows the confirm
        }
        _swipeItem = -1;
        drawList();
        _d.paintLater();
        return r;                                 // never also loads
    }
    if (_suppressTap) { _suppressTap = false; return r; }  // tap only stopped a coast

    if (hitHome(sx, sy)) {
        r.event = FileBrowserEvent::HOME;
    } else if (hitNew(sx, sy)) {
        r.event = FileBrowserEvent::NEW;
    } else if (hitSave(sx, sy)) {
        r.event = FileBrowserEvent::SAVE;
    } else if (hitSaveAs(sx, sy)) {
        r.event = FileBrowserEvent::SAVE_AS;
    } else {
        int idx = hitListItem(sx, sy);
        if (idx >= 0) { r.event = FileBrowserEvent::ITEM_TAP; r.index = idx; }
    }
    return r;
}

// ── Hit tests ─────────────────────────────────────────────────────────────────

bool FileBrowser::hitHome(int sx, int sy) const {
    return sx >= FB_HOME_X && sx < FB_HOME_X + FB_HOME_W &&
           sy >= 0         && sy < FB_HDR_H;
}
bool FileBrowser::hitNew(int sx, int sy) const {
    return sx >= FB_NEW_X   && sx < FB_NEW_X   + FB_NEW_W &&
           sy >= FB_FBTN_Y  && sy < FB_FBTN_Y  + FB_FBTN_H;
}
bool FileBrowser::hitSave(int sx, int sy) const {
    return sx >= FB_SAVE_X  && sx < FB_SAVE_X  + FB_SAVE_W &&
           sy >= FB_FBTN_Y  && sy < FB_FBTN_Y  + FB_FBTN_H;
}
bool FileBrowser::hitSaveAs(int sx, int sy) const {
    return sx >= FB_SAVEAS_X && sx < FB_SAVEAS_X + FB_SAVEAS_W &&
           sy >= FB_FBTN_Y   && sy < FB_FBTN_Y   + FB_FBTN_H;
}

void FileBrowser::rawToScreen(int rx, int ry, int& sx, int& sy) {
    sx = ry;
    sy = 540 - rx;
}
