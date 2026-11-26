#pragma once
#include <Arduino.h>
#include "EPD_Painter_Adafruit.h"
#include "gt911_lite.h"
#include "UIHelpers.h"

// ── ConfirmDialog — reusable YES/NO overlay (960×540) ────────────────────────
//
// Draws a centred dialog box on top of whatever is already on screen.
// Call draw() once after open(), then poll() each loop until poll() returns true.
//
//   y=160  ┌─ dialog box (700×220) centred at x=130 ────────────────────────┐
//          │  [message — one centred line of textSize 3]                      │
//          │                                                                   │
//          │  [YES  x=210,w=200,h=60]        [NO  x=550,w=200,h=60]          │
//   y=380  └───────────────────────────────────────────────────────────────────┘

static const int CD_BOX_X   = 130;
static const int CD_BOX_Y   = 160;
static const int CD_BOX_W   = 700;
static const int CD_BOX_H   = 220;
static const int CD_BTN_H   = 60;
static const int CD_BTN_Y   = CD_BOX_Y + CD_BOX_H - CD_BTN_H - 16;  // = 304
static const int CD_YES_X   = CD_BOX_X + 80;    // = 210
static const int CD_YES_W   = 200;
static const int CD_NO_X    = CD_BOX_X + 420;   // = 550
static const int CD_NO_W    = 200;
// With CANCEL: three 180px buttons.
static const int CD_W3      = 180;
static const int CD_YES3_X  = CD_BOX_X + 40;    // = 170
static const int CD_NO3_X   = CD_BOX_X + 260;   // = 390
static const int CD_CAN3_X  = CD_BOX_X + 480;   // = 610

class ConfirmDialog {
public:
    ConfirmDialog(EPD_PainterAdafruit& display, GT911_Lite& touch);

    // Show dialog with a short message (keep it under ~28 chars for textSize 3).
    // If a finger is still on the glass when this is called (e.g. opened from
    // a long-press), that finger's lift is swallowed — only a fresh tap can
    // answer the dialog.  withCancel adds a CANCEL button (YES / NO / CANCEL).
    void open(const char* message, bool withCancel = false);

    bool isOpen()     const { return _open; }
    bool confirmed()  const { return _confirmed; }
    bool cancelled()  const { return _cancelled; }   // CANCEL (neither YES nor NO)

    // Full draw of the dialog overlay — call once after open().
    void draw();

    // Poll touch.  Returns true when YES, NO or CANCEL pressed.
    bool poll();

private:
    EPD_PainterAdafruit& _d;
    GT911_Lite&          _touch;

    char _message[64];
    bool _open;
    bool _confirmed;
    bool _cancelled;
    bool _withCancel;
    bool _wasDown;
    bool _swallowLift;   // ignore the first lift: it belongs to the opening press

    bool hitYes(int sx, int sy) const;
    bool hitNo (int sx, int sy) const;
    bool hitCancel(int sx, int sy) const;
    void rawToScreen(int rx, int ry, int& sx, int& sy) const;
};
