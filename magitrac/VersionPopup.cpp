#include "VersionPopup.h"
#include <string.h>
#include <stdio.h>

VersionPopup::VersionPopup(EPD_PainterAdafruit& display, GT911_Lite& touch)
    : _d(display), _touch(touch)
    , _count(0), _page(0), _picked(0)
    , _open(false), _wasDown(false), _swallowLift(false)
{
    _name[0]   = '\0';
    _status[0] = '\0';
}

void VersionPopup::open(const char* name) {
    strncpy(_name, name ? name : "", sizeof(_name) - 1);
    _name[sizeof(_name) - 1] = '\0';
    strncpy(_status, "Loading...", sizeof(_status) - 1);
    _status[sizeof(_status) - 1] = '\0';
    _count       = 0;
    _page        = 0;
    _picked      = 0;
    _open        = true;
    _wasDown     = _touch.isTouched;
    _swallowLift = _touch.isTouched;
}

void VersionPopup::setVersions(const MsgSongVersions& m) {
    _count = m.count <= SV_MAX ? m.count : SV_MAX;
    memcpy(_v, m.v, sizeof(_v[0]) * _count);
    _page = 0;
    if (_count == 0) setStatus("No versions on the server");
    else { draw(); _d.paintLater(); }
}

void VersionPopup::setStatus(const char* text) {
    strncpy(_status, text, sizeof(_status) - 1);
    _status[sizeof(_status) - 1] = '\0';
    _count = 0;
    draw();
    _d.paintLater();
}

// ── Drawing ───────────────────────────────────────────────────────────────────

void VersionPopup::draw() {
    _d.fillRect(VP_BOX_X, VP_BOX_Y, VP_BOX_W, VP_BOX_H, COL_WHITE);
    _d.drawRect(VP_BOX_X, VP_BOX_Y, VP_BOX_W, VP_BOX_H, COL_BLACK);
    _d.drawRect(VP_BOX_X + 2, VP_BOX_Y + 2, VP_BOX_W - 4, VP_BOX_H - 4, COL_BLACK);

    _d.fillRect(VP_BOX_X, VP_BOX_Y, VP_BOX_W, VP_TITLE_H, COL_BLACK);
    char title[48];
    snprintf(title, sizeof(title), "%s VERSIONS", _name);
    _d.setTextSize(3);
    _d.setTextColor(COL_WHITE);
    _d.setCursor(VP_BOX_X + (VP_BOX_W - (int)strlen(title) * 18) / 2,
                 VP_BOX_Y + (VP_TITLE_H - 24) / 2);
    _d.print(title);

    drawRows();
    drawButtons();
}

void VersionPopup::drawRows() {
    _d.fillRect(VP_ROW_X, VP_ROW_Y, VP_ROW_W, VP_ROWS * VP_ROW_H, COL_WHITE);
    _d.setTextColor(COL_BLACK);
    if (_count == 0) {
        _d.setTextSize(3);
        _d.setCursor(VP_BOX_X + (VP_BOX_W - (int)strlen(_status) * 18) / 2,
                     VP_ROW_Y + (VP_ROWS * VP_ROW_H - 24) / 2);
        _d.print(_status);
        return;
    }
    for (int r = 0; r < VP_ROWS; r++) {
        int i = _page * VP_ROWS + r;
        if (i >= _count) break;
        int y = VP_ROW_Y + r * VP_ROW_H;
        _d.drawRect(VP_ROW_X, y + 3, VP_ROW_W, VP_ROW_H - 6, COL_BLACK);

        char left[24];
        snprintf(left, sizeof(left), i == 0 ? "VERSION %u  LATEST" : "VERSION %u",
                 (unsigned)_v[i].version);
        _d.setTextSize(3);
        _d.setCursor(VP_ROW_X + 16, y + (VP_ROW_H - 24) / 2);
        _d.print(left);

        char right[16];
        snprintf(right, sizeof(right), "%u notes", (unsigned)_v[i].notes);
        _d.setTextSize(2);
        _d.setCursor(VP_ROW_X + VP_ROW_W - 16 - (int)strlen(right) * 12,
                     y + (VP_ROW_H - 16) / 2);
        _d.print(right);
    }
}

void VersionPopup::drawButtons() {
    _d.fillRect(VP_ROW_X, VP_BTN_Y, VP_ROW_W, VP_BTN_H, COL_WHITE);
    uiButton(_d, VP_CANCEL_X, VP_BTN_Y, VP_CANCEL_W, VP_BTN_H, "CANCEL",
             COL_WHITE, COL_BLACK, 3);
    if (pages() <= 1) return;
    // Disabled = white with dark grey text (the panel's rule).
    bool prev = _page > 0, next = _page + 1 < pages();
    uiButton(_d, VP_PREV_X, VP_BTN_Y, VP_ARROW_W, VP_BTN_H, "<",
             COL_WHITE, prev ? COL_BLACK : COL_DKGREY, 3);
    uiButton(_d, VP_NEXT_X, VP_BTN_Y, VP_ARROW_W, VP_BTN_H, ">",
             COL_WHITE, next ? COL_BLACK : COL_DKGREY, 3);
}

// ── Touch ─────────────────────────────────────────────────────────────────────

VersionPopup::Result VersionPopup::poll() {
    if (!_open || !_touch.read()) return Result::NONE;
    bool down = _touch.isTouched;
    int sx, sy;
    rawToScreen(_touch.x, _touch.y, sx, sy);

    if (down) {
        _wasDown = true;
        return Result::NONE;
    }
    if (!_wasDown) return Result::NONE;
    _wasDown = false;
    if (_swallowLift) { _swallowLift = false; return Result::NONE; }

    int row = hitRow(sx, sy);
    if (row >= 0) {
        _picked = _v[row].version;
        _open   = false;
        return Result::PICKED;
    }
    if (pages() > 1 && hit(sx, sy, VP_PREV_X, VP_BTN_Y, VP_ARROW_W, VP_BTN_H)) {
        if (_page > 0) { _page--; drawRows(); drawButtons(); _d.paintLater(); }
        return Result::NONE;
    }
    if (pages() > 1 && hit(sx, sy, VP_NEXT_X, VP_BTN_Y, VP_ARROW_W, VP_BTN_H)) {
        if (_page + 1 < pages()) { _page++; drawRows(); drawButtons(); _d.paintLater(); }
        return Result::NONE;
    }
    if (hit(sx, sy, VP_CANCEL_X, VP_BTN_Y, VP_CANCEL_W, VP_BTN_H) ||
        !hit(sx, sy, VP_BOX_X, VP_BOX_Y, VP_BOX_W, VP_BOX_H)) {
        _open = false;
        return Result::CANCELLED;
    }
    return Result::NONE;
}

int VersionPopup::hitRow(int sx, int sy) const {
    if (_count == 0 || !hit(sx, sy, VP_ROW_X, VP_ROW_Y, VP_ROW_W, VP_ROWS * VP_ROW_H))
        return -1;
    int i = _page * VP_ROWS + (sy - VP_ROW_Y) / VP_ROW_H;
    return i < _count ? i : -1;
}

bool VersionPopup::hit(int sx, int sy, int x, int y, int w, int h) {
    return sx >= x && sx < x + w && sy >= y && sy < y + h;
}

void VersionPopup::rawToScreen(int rx, int ry, int& sx, int& sy) {
    sx = ry;
    sy = 540 - rx;
}
