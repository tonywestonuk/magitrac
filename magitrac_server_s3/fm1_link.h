// The USB-C link to the FM-1: our MIDI at 4 Mbaud over a plain C-to-C cable
// (see fm1_link.cpp).  Every call is the MIDI task's.
#pragma once
#include <stdint.h>

#ifdef ARDUINO
bool fm1LinkTick(bool dinIdle);    // each pass; true = DIN's next message must send its status afresh
bool fm1LinkMidiByte(uint8_t b);   // every byte midiTx sends; false = not on DIN (the FM-1's own channels, link up)
bool fm1LinkHelloDue();            // time to ask the FM-1 (the caller sends F0 7D 4D 47 04 F7 on DIN)
void fm1LinkPoke();                // a song / setup went out: ask again for a while (any task)
bool fm1LinkTakePatch(uint8_t* ch, uint8_t* bank, uint8_t* prog);   // a sound picked on the FM-1's panel
bool fm1LinkTakeTempo(uint16_t* bpm);   // a tempo set on the FM-1's panel (the loop task's: the one exception)
bool fm1LinkUp();
bool fm1LinkKeysOn();              // the FM-1 has KEYS on (its REC lit) and the link is up
bool fm1LinkKeys(uint8_t st, uint8_t d1, uint8_t d2);   // one message for its selected track (false: no link)
#else
inline bool fm1LinkTick(bool) { return false; }
inline bool fm1LinkMidiByte(uint8_t) { return true; }
inline bool fm1LinkHelloDue() { return false; }
inline void fm1LinkPoke() {}
inline bool fm1LinkTakePatch(uint8_t*, uint8_t*, uint8_t*) { return false; }
inline bool fm1LinkTakeTempo(uint16_t*) { return false; }
inline bool fm1LinkUp() { return false; }
inline bool fm1LinkKeysOn() { return false; }
inline bool fm1LinkKeys(uint8_t, uint8_t, uint8_t) { return false; }
#endif
