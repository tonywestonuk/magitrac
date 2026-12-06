#pragma once
#include <stdint.h>

// USB-C link test (bench only): a plain two-way serial link to the FM-1 over
// the USB-C data lines, no USB.  Started from the bench screen
// (LINK_TEST_SCREEN in the .ino) or by an 'L' on the USB serial; nothing
// happens while a computer is attached.  See link_test.cpp.
bool linkTestArm();          // false: already armed

enum : uint8_t { LINK_TEST_IDLE = 0, LINK_TEST_WAIT_HOST = 1, LINK_TEST_RUNNING = 2,
                 LINK_TEST_DONE = 3 };
uint8_t  linkTestState();
uint8_t  linkTestBaudCode();      // while running: 1 = 1, 2 = 2, 3 = 4 Mbaud
uint32_t linkTestSecondsLeft();

// What came back from the FM-1 on D-, per baud (0 = 1M, 1 = 2M, 2 = 4M) and
// per pad set-up the FM-1 tried (0 = A, 1 = B).
uint32_t linkTestBackGood(int baud, int setup);
uint32_t linkTestBackBad(int baud);
uint32_t linkTestBackLost(int baud);
