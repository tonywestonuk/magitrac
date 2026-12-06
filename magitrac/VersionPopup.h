#pragma once
#include <Arduino.h>
#include "EPD_Painter_Adafruit.h"
#include "gt911_lite.h"
#include "MagiMsg.h"      // MsgSongVersions, SV_MAX
#include "UIHelpers.h"

// ── VersionPopup — pick one of a song's saved versions (960×540) ────────────
//
// The server never saves over a song: each save adds a version (Song.mgt,
// Song.2.mgt, ...) and a load takes the latest.  Holding a song in the song
// browser opens this over the list: its versions newest first, six a page,
// each with its note count.  Tap one to load it; CANCEL or a tap outside the
// box closes it.
//
//   y= 30  ┌─ box (620×480) at x=170 ── title bar: "<song> VERSIONS" ─────────┐
//   y= 90  │  6 rows × 56: [ VERSION 3  LATEST                  412 notes ]   │
//   y=436  │  [ < ]            [ CANCEL ]            [ > ]   (arrows: >1 page)│
//   y=510  └─────────────────────────────────────────────────────────────────┘

static const int VP_BOX_X   = 170;
static const int VP_BOX_Y   = 30;
static const int VP_BOX_W   = 620;
static const int VP_BOX_H   = 480;
static const int VP_TITLE_H = 50;
static const int VP_ROW_X   = VP_BOX_X + 20;        // = 190
static const int VP_ROW_W   = VP_BOX_W - 40;        // = 580
static const int VP_ROW_Y   = VP_BOX_Y + VP_TITLE_H + 10;   // = 90
static const int VP_ROW_H   = 56;
static const int VP_ROWS    = 6;
static const int VP_BTN_Y   = VP_ROW_Y + VP_ROWS * VP_ROW_H + 10;  // = 436
static const int VP_BTN_H   = 60;
static const int VP_ARROW_W = 120;
static const int VP_PREV_X  = VP_ROW_X;                              // = 190
static const int VP_NEXT_X  = VP_ROW_X + VP_ROW_W - VP_ARROW_W;     // = 650
static const int VP_CANCEL_W = 260;
static const int VP_CANCEL_X = VP_BOX_X + (VP_BOX_W - VP_CANCEL_W) / 2;   // = 350

class VersionPopup {
public:
    enum class Result : uint8_t { NONE, PICKED, CANCELLED };

    VersionPopup(EPD_PainterAdafruit& display, GT911_Lite& touch);

    // Open for song `name`, showing "Loading..." until setVersions().  A
    // finger still on the glass (the hold that opened it) has its lift
    // swallowed, as in ConfirmDialog.
    void open(const char* name);
    // The server's answer, or a message in place of the list.  Both repaint.
    void setVersions(const MsgSongVersions& m);
    void setStatus(const char* text);

    bool        isOpen() const { return _open; }
    const char* name()   const { return _name; }
    uint16_t    picked() const { return _picked; }   // after Result::PICKED

    void   draw();     // the whole popup, over whatever is on screen
    Result poll();

private:
    EPD_PainterAdafruit& _d;
    GT911_Lite&          _touch;

    char            _name[SL_NAME_LEN];
    char            _status[32];     // shown instead of rows when no list
    SongVersionInfo _v[SV_MAX];
    int             _count;
    int             _page;
    uint16_t        _picked;
    bool            _open;
    bool            _wasDown;
    bool            _swallowLift;

    int  pages() const { return _count > 0 ? (_count + VP_ROWS - 1) / VP_ROWS : 1; }
    void drawRows();
    void drawButtons();
    int  hitRow(int sx, int sy) const;    // index into _v, or -1
    static bool hit(int sx, int sy, int x, int y, int w, int h);
    static void rawToScreen(int rx, int ry, int& sx, int& sy);
};
