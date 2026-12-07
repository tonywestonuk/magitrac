// The SoundFonts in /soundfonts on the card, for the FM-1's PRESETS knob
// (its side: ~/spampy firmware/src/sfont.c; frames: fm1_link.cpp types 6, 8-11).
#pragma once
#include <stdint.h>

#ifdef ARDUINO
void soundfontsInit();                          // setup(): the worker task and its queues
// The MIDI task's side (fm1_link.cpp):
void sfLinkRequest(const uint8_t* p, int n);    // an SFREQ frame's payload (after the type byte)
bool sfLinkReply(uint8_t* f, int* n);           // an SFFILES / SFNAMES / SFSTAT to send: type + payload, <= 111 bytes
bool sfLinkData(uint8_t* f, int* n);            // the next SFDATA of a GET: type + payload, <= 114 bytes
void sfLinkUp(bool up);                         // the link came up (the card is listed afresh) / went
#endif
