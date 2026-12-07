// The SQ-80 engine's data on the card, for the FM-1's SQ-80 engine (its side: ~/spampy firmware/src/sq80/;
// frames: fm1_link.cpp types 12-14).  /sq80 holds waverom.bin (the 256 KB wave ROM), banks.bin (540-byte program
// records) and names.txt (a name a line), written by ~/spampy tools/sq80/gen_sd.py from an SQ8L checkout.  That data
// is SQ8L's and has no licence: it lives on the card only, never in a repository (~/spampy
// firmware/src/sq80/PROVENANCE.md).
#pragma once
#include <stdint.h>

#ifdef ARDUINO
void sq80Init();                                  // setup(): the files into PSRAM (missing: the FM-1 is told so)
// The MIDI task's side (fm1_link.cpp):
void sq80LinkRequest(const uint8_t* p, int n);    // an SQREQ frame's payload (after the type byte)
bool sq80LinkReply(uint8_t* f, int* n);           // an SQINFO to send: type + payload
bool sq80LinkData(uint8_t* f, int* n);            // the next SQDATA of a GET: type + payload, <= 115 bytes
void sq80LinkUp(bool up);                         // the link came up / went: GETs dropped
#endif
