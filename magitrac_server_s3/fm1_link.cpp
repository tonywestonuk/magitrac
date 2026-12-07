// The USB-C link to the FM-1 (SPAMPY, Magitrac build: ~/spampy firmware/src/link.c).
//
// Our MIDI goes to the FM-1 at 4 Mbaud over a plain C-to-C cable, on the pads
// USB uses (GPIO20 = D+ our TX, GPIO19 = D- our RX, UART2), as well as on DIN
// — the Nord and the SAM2695 still read DIN, and DIN stays as it was.
//
//   USB     no SOF for 3 s after boot (1.5 s later on): no computer.  Take the
//           pads: RX on D- (pull-up), D+ only pulled up, not driven.
//   LISTEN  ask on DIN, F0 7D 4D 47 04 F7, while stopped: at once, then every
//           4 s for a minute (again after a song load, the setup SysEx, or a
//           drop).  The FM-1, unless a computer has its USB, detaches its USB
//           and sends ALIVE frames on its D-.  D- held low 2 s instead is a
//           computer's pull-downs: USB gets the pads back (looking again after
//           1.5 s, doubling to 10 minutes while no computer shows up; a song
//           load looks again at once).
//   UP      once DIN has been quiet 3 ms (the FM-1 mutes its jack at our first
//           frame: nothing still on its way there may be lost), drive D+ and
//           copy every DIN message here first (midiTx calls us before its own
//           FIFO wait).  ALIVE every 100 ms.  No frame from the FM-1 for 1.5 s:
//           stop driving, back to LISTEN (it went back to its jack after 0.4 s).
//
// DIVERT  the FM-1's ALIVE names the channels only its synth tracks play
//         (11-14).  While it reports itself UP and was heard in the last
//         300 ms, messages on those channels go over the link only — DIN
//         never carries them, so the Nord and the SAM2695 get the line to
//         themselves.  Whenever that set changes, the next DIN message sends
//         its status afresh (fm1LinkTick's return), so running status on DIN
//         never points at a channel DIN didn't see.
//
// Frames, both ways: F0 type payload c0 c1 c2 F7, every byte between F0 and F7
// 7-bit; c = CRC-16/CCITT (0x1021, init 0xFFFF) of type + payload in 7-bit
// groups, low first.  Type 1 MIDI (to the FM-1): one whole message, status
// with bit 7 clear (no running status), or 70 len bytes for one of our own
// SysEx (7D 4D 47 ...).  Type 2 ALIVE from the FM-1 (version 1, state, its
// channel mask in 3 7-bit groups, flags: bit 0 KEYS), type 3 ALIVE from us
// (version, state).
// Type 4 PATCH from the FM-1: a sound picked on its panel — channel (0-15),
// bank, program, as a Program Change after CC32 would select it there.
// Type 5 TEMPO from the FM-1: its tempo set on its panel, BPM in 2 7-bit
// groups.  Ours carries the live tempo the other way (ALIVE, BPM after state).
// Types 6 and 8-11, the SoundFonts on our card (soundfonts.cpp; the FM-1's side
// is its sfont.c): 6 SFREQ from the FM-1 — PREP n id / GET offset length /
// FILES f / NAMES n k; 8 SFSTAT, 9 SFDATA (96 image bytes packed 7 to 8),
// 10 SFFILES (~5 file names a frame) and 11 SFNAMES (up to 4 names) from us.
// Types 12-14, the SQ-80 engine's waves and programs (sq80_serve.cpp; the FM-1's
// side is its sq80/): 12 SQREQ from the FM-1 — INFO / GET file offset length;
// 13 SQINFO and 14 SQDATA (96 bytes packed 7 to 8, as SFDATA) from us.
// Type 15 KEYS from us, while the FM-1's ALIVE says KEYS (its REC lit): one
// channel message from our MIDI in (midi_player.cpp seqKeysRoute), as a MIDI
// frame's, that the FM-1 plays on its selected track whatever its channel.  A
// reply or a data frame goes out once a pass, only when the FIFO has room for
// all of it: the MIDI task never waits on them, and a MIDI message behind one
// waits at most the ~300 µs it takes to leave.
// Each end takes only the other's types — a line the far
// end isn't driving yet is only pulled up, and frames on its twisted-pair
// partner can come back on it whole.  Proven both ways at 4 Mbaud by the link
// test (link_test.cpp): about one bad byte in 1.5 MB, so the CRC.
#ifdef ARDUINO
#include <Arduino.h>
#include "fm1_link.h"
#include "link_test.h"
#include "debug_log.h"
#include "midi_player.h"
#include "soundfonts.h"
#include "sq80_serve.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "hal/uart_ll.h"
#include "soc/usb_serial_jtag_struct.h"

static const int      FL_UART           = 2;
static const int      FL_PIN_TX         = 20;     // D+
static const int      FL_PIN_RX         = 19;     // D-
static const uint32_t FL_BAUD           = 4000000;
static const uint32_t FL_BOOT_WAIT_MS   = 3000;
static const uint32_t FL_NO_SOF_MS      = 1500;
static const uint32_t FL_BACKOFF_MAX_MS = 600000;   // (a song load looks again at once)
static const uint32_t FL_HOST_LOW_MS    = 2000;
static const uint32_t FL_ALIVE_MS       = 100;
static const uint32_t FL_LOST_MS        = 1500;
static const uint32_t FL_DIN_QUIET_MS   = 3;
static const uint32_t FL_DIVERT_HOLD_MS = 300;    // the FM-1 quiet this long: its channels back on DIN
static const uint8_t  FL_FM1_UP         = 2;      // (link.c LK_UP)
static const uint32_t FL_HELLO_EVERY_MS = 4000;   // (the FM-1 waits 3 s for us once asked)
static const uint32_t FL_HELLO_FOR_MS   = 60000;
static const uint8_t  FL_VERSION        = 1;
static const uint8_t  FL_SX_MAX         = 58;     // the FM-1's frame buffer is 64

enum { FL_USB, FL_LISTEN, FL_WAIT_DIN, FL_UP };
static uint8_t  sState      = FL_USB;
static uint32_t sSofIdx     = 0, sSofMs = 0, sSofCheckMs = 0;
static uint32_t sUsbWaitMs  = FL_BOOT_WAIT_MS;    // no SOF this long: take the pads
static uint32_t sBackoffMs  = FL_NO_SOF_MS;       // the next wait, after giving the pads back
static uint32_t sHighMs     = 0;                  // D- last read high
static uint32_t sHeardMs    = 0;                  // the FM-1's last good frame
static uint32_t sDinBusyMs  = 0;
static uint32_t sAliveMs    = 0;
static uint32_t sHelloMs    = 0, sHelloUntil = 0;
static bool     sHelloNow   = false;
static volatile bool sPoke  = false;
static bool     sConfigured = false;
static uint32_t sGood = 0, sBad = 0, sEcho = 0, sSent = 0;
static uint8_t  sFm1State   = 0;                  // from its last ALIVE
static uint16_t sFm1Mask    = 0;
static bool     sFm1Keys    = false;              // its ALIVE: KEYS (REC lit on the FM-1)
static uint16_t sDivMask    = 0;                  // channels DIN doesn't get now
static bool     sDivert     = false;              // the message in progress is one of them

static uint8_t  sRx[128];                         // (our own SFDATA / SQDATA can come back whole: an echo, not bad)
static int      sRxN  = 0;
static bool     sRxIn = false;

// DIN parser: running status in, whole messages out.
static uint8_t  sSt = 0, sNeed = 0, sHave = 0, sD0 = 0;
static bool     sSx = false, sSxLong = false;
static uint8_t  sSxBuf[FL_SX_MAX];
static uint8_t  sSxN = 0;

// The FM-1's PATCH reports, for midi_player (same task).
static const uint8_t FL_PATCH_Q = 8;
static struct { uint8_t ch, bank, prog; } sPatch[FL_PATCH_Q];
static uint8_t  sPatchR = 0, sPatchN = 0;

// The FM-1's newest TEMPO, for the loop task: the count says a new one came.
static volatile uint16_t sTempoBpm = 0;
static volatile uint8_t  sTempoSeq = 0;

static uart_dev_t* flHw() { return UART_LL_GET_HW(FL_UART); }

static uint16_t flCrc(const uint8_t* p, int n) {
    uint32_t c = 0xFFFF;
    for (int i = 0; i < n; i++) {
        c ^= (uint32_t)p[i] << 8;
        for (int k = 0; k < 8; k++) c = (c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1;
        c &= 0xFFFF;
    }
    return (uint16_t)c;
}

// One frame of type + payload.  The FIFO is 128 bytes and empties in 320 µs:
// a wait for room is a few µs at most.
static void flSend(const uint8_t* p, int n) {
    uint8_t f[128];                                // (n <= 123: SFDATA is 114, SQDATA 115)
    uint16_t c = flCrc(p, n);
    int k = 0;
    f[k++] = 0xF0;
    memcpy(f + k, p, n);
    k += n;
    f[k++] = c & 0x7F;
    f[k++] = (c >> 7) & 0x7F;
    f[k++] = c >> 14;
    f[k++] = 0xF7;
    uart_dev_t* hw = flHw();
    for (int at = 0; at < k;) {
        uint32_t room = uart_ll_get_txfifo_len(hw);
        if (!room) continue;
        uint32_t m = room < (uint32_t)(k - at) ? room : (uint32_t)(k - at);
        uart_ll_write_txfifo(hw, f + at, m);
        at += m;
    }
    sSent++;
}

// A soundfont or SQ-80 answer, else the next frame of a GET: only if it fits in the FIFO now.
static void flSfTick() {
    static uint8_t pend[128];
    static int     pendN = 0;
    uart_dev_t* hw = flHw();
    if (!pendN && !sfLinkReply(pend, &pendN)) sq80LinkReply(pend, &pendN);
    if (pendN) {
        if (uart_ll_get_txfifo_len(hw) >= (uint32_t)pendN + 5) {
            flSend(pend, pendN);
            pendN = 0;
        }
        return;
    }
    if (uart_ll_get_txfifo_len(hw) >= 115 + 5) {
        uint8_t f[115];
        int n;
        if (sfLinkData(f, &n) || sq80LinkData(f, &n)) flSend(f, n);
    }
}

static void flSendAlive(uint32_t now) {
    uint16_t bpm = sequencerCurrentBPM();
    const uint8_t a[] = { 3, FL_VERSION, (uint8_t)sState,
                          (uint8_t)(bpm & 0x7F), (uint8_t)((bpm >> 7) & 0x7F) };
    flSend(a, sizeof a);
    sAliveMs = now;
}

static void flRxFrame(uint32_t now) {
    if (sRxN < 4) { sBad++; return; }
    int n = sRxN - 3;
    uint16_t c = flCrc(sRx, n);
    if (sRx[n] != (c & 0x7F) || sRx[n + 1] != ((c >> 7) & 0x7F) || sRx[n + 2] != (c >> 14)) { sBad++; return; }
    if (sRx[0] == 1 || sRx[0] == 3 || (sRx[0] >= 8 && sRx[0] <= 11) || (sRx[0] >= 13 && sRx[0] <= 15)) {
        sEcho++;                                          // ours, coming back
        return;
    }
    sGood++;
    sHeardMs  = now;
    if (sRx[0] == 6) {
        sfLinkRequest(sRx + 1, n - 1);
        return;
    }
    if (sRx[0] == 12) {
        sq80LinkRequest(sRx + 1, n - 1);
        return;
    }
    if (sRx[0] == 5) {
        if (n >= 3) {
            sTempoBpm = (uint16_t)(sRx[1] | sRx[2] << 7);
            __sync_synchronize();
            sTempoSeq++;
        }
        return;
    }
    if (sRx[0] == 4) {
        if (n >= 4 && sPatchN < FL_PATCH_Q) {
            uint8_t i = (uint8_t)((sPatchR + sPatchN) % FL_PATCH_Q);
            sPatch[i].ch   = sRx[1] & 15;
            sPatch[i].bank = sRx[2];
            sPatch[i].prog = sRx[3];
            sPatchN++;
        }
        return;
    }
    if (sRx[0] != 2) return;                              // (types to come: heard, nothing more)
    sFm1State = n >= 3 ? sRx[2] : 0;
    sFm1Mask  = n >= 6 ? (uint16_t)(sRx[3] | sRx[4] << 7 | sRx[5] << 14) : 0;
    bool keys = n >= 7 && (sRx[6] & 1);
    if (keys != sFm1Keys) {
        sFm1Keys = keys;
        debugPrintf("[FM1LINK] KEYS %s: the keyboard plays %s\n", keys ? "on" : "off",
                    keys ? "the FM-1's selected track" : "the server again");
    }
    if (sState == FL_LISTEN) {
        sState     = FL_WAIT_DIN;
        sDinBusyMs = now;
    }
}

static void flRxByte(uint8_t b, uint32_t now) {
    if (b == 0xF0)                        { sRxIn = true; sRxN = 0; }
    else if (!sRxIn)                      {}
    else if (b == 0xF7)                   { sRxIn = false; flRxFrame(now); }
    else if (b & 0x80 || sRxN >= (int)sizeof sRx) { sRxIn = false; sBad++; }
    else                                  sRx[sRxN++] = b;
}

static void flTake(uint32_t now) {
    USB_SERIAL_JTAG.conf0.pad_pull_override = 1;   // no D+ pull-up: detached
    USB_SERIAL_JTAG.conf0.dp_pullup   = 0;
    USB_SERIAL_JTAG.conf0.dp_pulldown = 0;
    USB_SERIAL_JTAG.conf0.dm_pullup   = 0;
    USB_SERIAL_JTAG.conf0.dm_pulldown = 0;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;      // the pads are plain GPIO now
    if (!sConfigured) {
        uart_config_t cfg = {};
        cfg.baud_rate  = FL_BAUD;
        cfg.data_bits  = UART_DATA_8_BITS;
        cfg.parity     = UART_PARITY_DISABLE;
        cfg.stop_bits  = UART_STOP_BITS_1;
        cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
        cfg.source_clk = UART_SCLK_APB;             // 80 MHz: 4 Mbaud = /20 exactly
        uart_param_config((uart_port_t)FL_UART, &cfg);
        sConfigured = true;
    }
    // D+ not driven until the FM-1 has answered, only held high (it reads it
    // once it has detached its USB; a 45k pull-up into it switched off is µA).
    gpio_set_direction((gpio_num_t)FL_PIN_TX, GPIO_MODE_INPUT);
    gpio_pulldown_dis((gpio_num_t)FL_PIN_TX);
    gpio_pullup_en((gpio_num_t)FL_PIN_TX);
    uart_set_pin((uart_port_t)FL_UART, UART_PIN_NO_CHANGE, FL_PIN_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_pulldown_dis((gpio_num_t)FL_PIN_RX);
    gpio_pullup_en((gpio_num_t)FL_PIN_RX);         // idle high while the FM-1 isn't sending
    uart_ll_rxfifo_rst(flHw());
    sState      = FL_LISTEN;
    sHighMs     = now;
    sRxIn       = false;
    sHelloUntil = now + FL_HELLO_FOR_MS;
    sHelloNow   = true;
    debugPrintf("[FM1LINK] no computer on USB-C: listening for the FM-1\n");
}

static void flRelease(uint32_t now) {
    gpio_set_direction((gpio_num_t)FL_PIN_TX, GPIO_MODE_DISABLE);
    gpio_set_direction((gpio_num_t)FL_PIN_RX, GPIO_MODE_DISABLE);
    gpio_pullup_dis((gpio_num_t)FL_PIN_TX);
    gpio_pullup_dis((gpio_num_t)FL_PIN_RX);
    USB_SERIAL_JTAG.conf0.usb_pad_enable    = 1;
    USB_SERIAL_JTAG.conf0.pad_pull_override = 0;   // the controller's own D+ pull-up: attached
    sState     = FL_USB;
    sSofMs     = now;
    sUsbWaitMs = sBackoffMs;
    sBackoffMs = sBackoffMs * 2 < FL_BACKOFF_MAX_MS ? sBackoffMs * 2 : FL_BACKOFF_MAX_MS;
}

bool fm1LinkTick(bool dinIdle) {
    uint32_t now = millis();

    // The bench link test (link_test.cpp) has the pads to itself: back to USB,
    // where it takes them from, and off them till its restart.
    if (linkTestState() != LINK_TEST_IDLE) {
        if (sState != FL_USB) flRelease(now);
        sSofMs = now;
        bool hadDiv = sDivMask != 0;
        sDivMask = 0;
        return hadDiv;
    }

    bool resend = false;

    if (sPoke) {
        sPoke       = false;
        sHelloUntil = now + FL_HELLO_FOR_MS;
        sHelloNow   = true;
        sBackoffMs  = FL_NO_SOF_MS;
        if (sState == FL_USB && sUsbWaitMs > FL_NO_SOF_MS) sUsbWaitMs = FL_NO_SOF_MS;
    }

    if (sState != FL_USB) {
        uart_dev_t* hw = flHw();
        uint8_t buf[32];
        uint32_t n;
        while ((n = uart_ll_get_rxfifo_len(hw)) > 0) {
            if (n > sizeof buf) n = sizeof buf;
            uart_ll_read_rxfifo(hw, buf, n);
            for (uint32_t i = 0; i < n; i++) flRxByte(buf[i], now);
            sHighMs = now;                          // bytes arriving: not a computer's pull-downs
        }
    }

    switch (sState) {
    case FL_USB:
        if (now - sSofCheckMs >= 100) {
            sSofCheckMs = now;
            uint32_t f = USB_SERIAL_JTAG.fram_num.sof_frame_index;
            if (f != sSofIdx) {                     // a computer drives the bus
                sSofIdx    = f;
                sSofMs     = now;
                sUsbWaitMs = FL_NO_SOF_MS;
                sBackoffMs = FL_NO_SOF_MS;
            }
        }
        if (now >= FL_BOOT_WAIT_MS && now - sSofMs >= sUsbWaitMs) flTake(now);
        break;

    case FL_LISTEN:
        if (gpio_get_level((gpio_num_t)FL_PIN_RX)) sHighMs = now;
        else if (now - sHighMs >= FL_HOST_LOW_MS) {
            flRelease(now);
            debugPrintf("[FM1LINK] D- held low (a computer?): USB has the pads, next look in %u s\n",
                        (unsigned)(sUsbWaitMs / 1000));
        }
        break;

    case FL_WAIT_DIN:
        if (!dinIdle) sDinBusyMs = now;
        if (now - sHeardMs >= FL_LOST_MS) { sState = FL_LISTEN; sHighMs = now; break; }
        if (now - sDinBusyMs >= FL_DIN_QUIET_MS) {
            uart_set_pin((uart_port_t)FL_UART, FL_PIN_TX, UART_PIN_NO_CHANGE,
                         UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
            gpio_pullup_dis((gpio_num_t)FL_PIN_TX);
            sState = FL_UP;                         // (the parser has run all along: running status holds)
            flSendAlive(now);
            debugPrintf("[FM1LINK] up: the FM-1's MIDI goes over USB-C (good %u bad %u echo %u)\n",
                        (unsigned)sGood, (unsigned)sBad, (unsigned)sEcho);
        }
        break;

    case FL_UP:
        if (now - sHeardMs >= FL_LOST_MS) {
            gpio_set_direction((gpio_num_t)FL_PIN_TX, GPIO_MODE_INPUT);
            gpio_pullup_en((gpio_num_t)FL_PIN_TX);
            sState      = FL_LISTEN;
            sHighMs     = now;
            sHelloUntil = now + FL_HELLO_FOR_MS;
            sHelloNow   = true;
            debugPrintf("[FM1LINK] lost: the FM-1 is on DIN (sent %u, good %u bad %u echo %u)\n",
                        (unsigned)sSent, (unsigned)sGood, (unsigned)sBad, (unsigned)sEcho);
        } else if (now - sAliveMs >= FL_ALIVE_MS) {
            flSendAlive(now);
        } else {
            flSfTick();
        }
        break;
    }

    static bool sWasUp = false;
    if ((sState == FL_UP) != sWasUp) {
        sWasUp = sState == FL_UP;
        sfLinkUp(sWasUp);
        sq80LinkUp(sWasUp);
    }

    uint16_t div = (sState == FL_UP && sFm1State == FL_FM1_UP && now - sHeardMs < FL_DIVERT_HOLD_MS)
                 ? sFm1Mask : 0;
    if (div != sDivMask) {
        sDivMask = div;
        resend   = true;
        debugPrintf("[FM1LINK] channels on the link only: mask %04x\n", (unsigned)div);
    }
    return resend;
}

bool fm1LinkMidiByte(uint8_t b) {
    if (b >= 0xF8) {                                // realtime: running status untouched
        if (sState == FL_UP) {
            const uint8_t m[] = { 1, (uint8_t)(b & 0x7F) };
            flSend(m, sizeof m);
        }
        return true;
    }
    if (b & 0x80) {
        if (b == 0xF7 && sSx && !sSxLong && sSxN >= 3 && sState == FL_UP &&
            sSxBuf[0] == 0x7D && sSxBuf[1] == 0x4D && sSxBuf[2] == 0x47) {
            uint8_t m[3 + FL_SX_MAX];
            m[0] = 1;
            m[1] = 0x70;
            m[2] = sSxN;
            memcpy(m + 3, sSxBuf, sSxN);
            flSend(m, 3 + sSxN);
        }
        sSx     = b == 0xF0;
        sSxN    = 0;
        sSxLong = false;
        sSt     = b < 0xF0 ? b : 0;                 // system common / SysEx cancel running status
        sNeed   = (b & 0xE0) == 0xC0 ? 1 : 2;       // program change, channel pressure: one data byte
        sHave   = 0;
        sDivert = sSt && ((sDivMask >> (sSt & 15)) & 1);
        return !sDivert;
    }
    if (sSx) {
        if (sSxN < FL_SX_MAX) sSxBuf[sSxN++] = b;
        else sSxLong = true;
        return true;
    }
    if (!sSt) return true;
    bool din = !sDivert;
    if (sNeed == 2 && !sHave) { sD0 = b; sHave = 1; return din; }
    sHave = 0;
    if (sState != FL_UP) return din;
    const uint8_t m[] = { 1, (uint8_t)(sSt & 0x7F), sNeed == 2 ? sD0 : b, b };
    flSend(m, sNeed == 2 ? 4 : 3);
    return din;
}

bool fm1LinkHelloDue() {
    uint32_t now = millis();
    if (sState != FL_LISTEN || (int32_t)(now - sHelloUntil) >= 0) return false;
    if (!sHelloNow && now - sHelloMs < FL_HELLO_EVERY_MS) return false;
    sHelloNow = false;
    sHelloMs  = now;
    return true;
}

bool fm1LinkTakePatch(uint8_t* ch, uint8_t* bank, uint8_t* prog) {
    if (!sPatchN) return false;
    *ch   = sPatch[sPatchR].ch;
    *bank = sPatch[sPatchR].bank;
    *prog = sPatch[sPatchR].prog;
    sPatchR = (uint8_t)((sPatchR + 1) % FL_PATCH_Q);
    sPatchN--;
    return true;
}

bool fm1LinkTakeTempo(uint16_t* bpm) {
    static uint8_t seen = 0;
    uint8_t s = sTempoSeq;
    if (s == seen) return false;
    seen = s;
    __sync_synchronize();
    *bpm = sTempoBpm;
    return true;
}

void fm1LinkPoke() { sPoke = true; }

bool fm1LinkUp() { return sState == FL_UP; }

bool fm1LinkKeysOn() {
    return sFm1Keys && sState == FL_UP && sFm1State == FL_FM1_UP && millis() - sHeardMs < FL_DIVERT_HOLD_MS;
}

bool fm1LinkKeys(uint8_t st, uint8_t d1, uint8_t d2) {
    if (sState != FL_UP || st < 0x80 || st >= 0xF0) return false;
    const uint8_t m[] = { 15, (uint8_t)(st & 0x7F), (uint8_t)(d1 & 0x7F), (uint8_t)(d2 & 0x7F) };
    flSend(m, (st & 0xE0) == 0xC0 ? 3 : 4);      // (program change, pressure: one data byte)
    return true;
}
#endif
