// USB-C link test: a fast two-way UART to the FM-1 on its USB-C data lines.
//
// The CoreS3's USB-C is GPIO19 (D-) / GPIO20 (D+).  Flashing and the serial
// log need them as USB, so they are only taken once no computer is attached
// (the host's 1 ms start-of-frame count has stopped).  Then the USB pads go
// off and UART2 (UART1 is MIDI) takes them: TX on D+, RX on D-.  The FM-1 is
// told to listen with F0 7D 4D 47 03 <s> F7 on MIDI, repeated in case its
// cable goes in late (it refuses while a computer has its USB).  Frames, both
// ways, all 7-bit between F0 and F7:
//   F0 s0 s1 s2 code p0..p55 F7     s = 21-bit frame number, p = a sequence
//                                   from it (seed 0x5BD1E995 here, 0x1B873593
//                                   from the FM-1, as linktest.c)
// Here code = baud (1..3); the FM-1's adds the pad set-up it tried << 4.  We
// stream at 1, 2 and 4 Mbaud in turn; the FM-1 answers at the same baud while
// it is locked on.  At the end the counts stay on the bench screen until its
// RESTART (USB comes back as at power-on).
#include <Arduino.h>
#include "link_test.h"
#include "midi_player.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "hal/uart_ll.h"
#include "soc/usb_serial_jtag_struct.h"

static const int      LT_UART       = 2;
static const int      LT_PIN_DP     = 20;       // TX
static const int      LT_PIN_DM     = 19;       // RX
static const uint32_t LT_ARM_MS     = 120000;   // give up waiting for the unplug
static const uint32_t LT_SLOT_MS    = 8000;     // per baud
static const int      LT_SLOTS      = 9;        // 1M 2M 4M, three times: 72 s
static const uint8_t  LT_FM1_SECS   = 80;       // the FM-1's own end
static const uint32_t LT_RESEND_MS  = 4000;     // SysEx 03 again, for the first 32 s
static const uint32_t LT_RESEND_FOR = 32000;
static const int      LT_PAY        = 56;

static volatile uint8_t  sState  = LINK_TEST_IDLE;
static volatile uint8_t  sBaud   = 0;
static volatile uint32_t sRunEnd = 0;

// The FM-1's frames on D-.
static volatile uint32_t sBackGood[3][2], sBackBad[3], sBackLost[3];
static uint8_t  sRx[64];
static int      sRxN      = 0;
static bool     sRxIn     = false;
static bool     sRxHave   = false;
static uint32_t sRxLast   = 0;
static uint32_t sRxGoodMs = 0;

static bool hostGone() {
    // The SOF index moves every 1 ms while a host drives the bus.
    uint32_t last = USB_SERIAL_JTAG.fram_num.sof_frame_index;
    for (int i = 0; i < 10; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
        uint32_t now = USB_SERIAL_JTAG.fram_num.sof_frame_index;
        if (now != last) return false;
    }
    return true;
}

static void takePins() {
    USB_SERIAL_JTAG.conf0.pad_pull_override = 1;   // no D+ pull-up: detached
    USB_SERIAL_JTAG.conf0.dp_pullup   = 0;
    USB_SERIAL_JTAG.conf0.dp_pulldown = 0;
    USB_SERIAL_JTAG.conf0.dm_pullup   = 0;
    USB_SERIAL_JTAG.conf0.dm_pulldown = 0;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;      // the pads are plain GPIO now

    uart_config_t cfg = {};
    cfg.baud_rate  = 1000000;
    cfg.data_bits  = UART_DATA_8_BITS;
    cfg.parity     = UART_PARITY_DISABLE;
    cfg.stop_bits  = UART_STOP_BITS_1;
    cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_APB;                // 80 MHz: 4 Mbaud = /20 exactly
    uart_param_config((uart_port_t)LT_UART, &cfg);
    uart_set_pin((uart_port_t)LT_UART, LT_PIN_DP, LT_PIN_DM,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_pullup_en((gpio_num_t)LT_PIN_DM);         // idle high while the FM-1 isn't sending
    uart_ll_rxfifo_rst(UART_LL_GET_HW(LT_UART));
}

static void backBad(int b) {
    // As on the FM-1: a broken frame counts only while frames are arriving.
    if (millis() - sRxGoodMs <= 3) sBackBad[b]++;
}

static void backFrame(int b) {
    if (sRxN != 4 + LT_PAY) { backBad(b); return; }
    uint32_t seq = sRx[0] | (uint32_t)sRx[1] << 7 | (uint32_t)sRx[2] << 14;
    uint32_t x = seq * 2654435761u ^ 0x1B873593u;
    for (int i = 0; i < LT_PAY; i++) {
        x = x * 1103515245u + 12345u;
        if (sRx[4 + i] != ((x >> 16) & 0x7F)) { backBad(b); return; }
    }
    int setup = ((sRx[3] >> 4) & 3) == 2 ? 1 : 0;
    sBackGood[b][setup]++;
    if (sRxHave && seq > sRxLast && seq - sRxLast < 100000) sBackLost[b] += seq - sRxLast - 1;
    sRxLast   = seq;
    sRxHave   = true;
    sRxGoodMs = millis();
}

static void pollRx(uart_dev_t* hw, int b) {
    uint8_t buf[64];
    uint32_t n;
    while ((n = uart_ll_get_rxfifo_len(hw)) > 0) {
        if (n > sizeof(buf)) n = sizeof(buf);
        uart_ll_read_rxfifo(hw, buf, n);
        for (uint32_t i = 0; i < n; i++) {
            uint8_t c = buf[i];
            if (c == 0xF0)                   { sRxIn = true; sRxN = 0; }
            else if (!sRxIn)                 { }
            else if (c == 0xF7)              { sRxIn = false; backFrame(b); }
            else if (c >= 0x80 || sRxN >= (int)sizeof(sRx)) { sRxIn = false; backBad(b); }
            else                             sRx[sRxN++] = c;
        }
    }
}

static void pauseMs(uart_dev_t* hw, int b, uint32_t ms) {
    uint32_t t0 = millis();
    while (millis() - t0 < ms) { pollRx(hw, b); vTaskDelay(1); }
}

static int buildFrame(uint8_t* f, uint32_t seq, uint8_t baudCode) {
    int n = 0;
    f[n++] = 0xF0;
    f[n++] = seq & 0x7F;
    f[n++] = (seq >> 7) & 0x7F;
    f[n++] = (seq >> 14) & 0x7F;
    f[n++] = baudCode;
    uint32_t x = seq * 2654435761u ^ 0x5BD1E995u;
    for (int i = 0; i < LT_PAY; i++) {
        x = x * 1103515245u + 12345u;
        f[n++] = (x >> 16) & 0x7F;
    }
    f[n++] = 0xF7;
    return n;
}

static void linkTask(void*) {
    uart_dev_t* hw = UART_LL_GET_HW(LT_UART);
    uint32_t t0 = millis();
    while (!hostGone()) {
        if (millis() - t0 > LT_ARM_MS) {
            Serial.println("[LINK] not started: the computer is still attached. Disarmed.");
            sState = LINK_TEST_IDLE;
            vTaskDelete(nullptr);
        }
    }
    vTaskDelay(pdMS_TO_TICKS(1500));
    takePins();

    static const uint32_t BAUD[3] = { 1000000, 2000000, 4000000 };
    uint8_t frame[64];
    uint32_t seq = 0, start = millis(), lastResend = 0, lastYield = millis();
    bool sent = false;
    sRunEnd = start + LT_SLOTS * (LT_SLOT_MS + 50);
    sState  = LINK_TEST_RUNNING;
    for (int slot = 0; slot < LT_SLOTS; slot++) {
        int b = slot % 3;
        while (!uart_ll_is_tx_idle(hw)) vTaskDelay(1);
        pauseMs(hw, (b + 2) % 3, 50);              // a quiet line between bauds
        uart_set_baudrate((uart_port_t)LT_UART, BAUD[b]);
        uart_ll_rxfifo_rst(hw);
        sRxIn = false;
        sRxHave = false;
        sBaud = (uint8_t)(b + 1);
        uint32_t slotEnd = millis() + LT_SLOT_MS;
        while ((int32_t)(millis() - slotEnd) < 0) {
            uint32_t now = millis();
            if (now - start < LT_RESEND_FOR && (!sent || now - lastResend >= LT_RESEND_MS)) {
                sequencerSendLinkTestNow(LT_FM1_SECS);
                lastResend = now;
                sent = true;
            }
            int n = buildFrame(frame, seq++ & 0x1FFFFF, (uint8_t)(b + 1)), at = 0;
            while (at < n) {
                pollRx(hw, b);
                uint32_t room = uart_ll_get_txfifo_len(hw);
                if (room) {
                    uint32_t k = (uint32_t)(n - at) < room ? (uint32_t)(n - at) : room;
                    uart_ll_write_txfifo(hw, frame + at, k);
                    at += k;
                } else if (millis() - lastYield >= 4) {
                    vTaskDelay(1);                 // let the idle task (and its watchdog) run
                    lastYield = millis();
                }
            }
        }
    }
    pauseMs(hw, (LT_SLOTS - 1) % 3, 200);          // the FM-1's last answers
    sState = LINK_TEST_DONE;                       // the bench screen's RESTART ends it
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
}

uint8_t linkTestState()    { return sState; }
uint8_t linkTestBaudCode() { return sBaud; }
uint32_t linkTestSecondsLeft() {
    int32_t ms = (int32_t)(sRunEnd - millis());
    return sState == LINK_TEST_RUNNING && ms > 0 ? (uint32_t)(ms + 999) / 1000 : 0;
}
uint32_t linkTestBackGood(int b, int s) { return (b >= 0 && b < 3 && s >= 0 && s < 2) ? sBackGood[b][s] : 0; }
uint32_t linkTestBackBad(int b)         { return (b >= 0 && b < 3) ? sBackBad[b] : 0; }
uint32_t linkTestBackLost(int b)        { return (b >= 0 && b < 3) ? sBackLost[b] : 0; }

bool linkTestArm() {
    if (sState != LINK_TEST_IDLE) return false;
    sState = LINK_TEST_WAIT_HOST;
    xTaskCreatePinnedToCore(linkTask, "linktest", 3072, nullptr, 1, nullptr, 0);
    return true;
}
