#include "SongDoc.h"
#include "ServerPairing.h"
#include <Arduino.h>
#include <string.h>

static bool     sDirty       = false;
static bool     sAutosaveDue = false;
static uint32_t sLastEditMs  = 0;
static char     sOpenedFile[SRV_NAME_MAX] = {};

void markSongDirty() {
    sDirty       = true;
    sAutosaveDue = true;
    sLastEditMs  = millis();
}

void markSongClean() {
    sDirty       = false;
    sAutosaveDue = false;
}

bool songIsDirty() { return sDirty; }

bool songAutosaveDue(uint32_t now, uint32_t delayMs) {
    return sAutosaveDue && now - sLastEditMs >= delayMs;
}

void songAutosaveSent()       { sAutosaveDue = false; }
void songAutosaveRetryLater() {
    if (sDirty) sAutosaveDue = true;    // a failed draft; not if saved meanwhile
    sLastEditMs = millis();
}

const char* songOpenedFile() { return sOpenedFile; }

void songSetOpenedFile(const char* stem) {
    strncpy(sOpenedFile, stem ? stem : "", sizeof(sOpenedFile) - 1);
    sOpenedFile[sizeof(sOpenedFile) - 1] = '\0';
}

void songAdoptPushed() {
    char stem[SRV_NAME_MAX];
    const char* f = gServerPairing.pushedSongFile();
    strncpy(stem, f ? f : "", sizeof(stem) - 1);
    stem[sizeof(stem) - 1] = '\0';
    size_t n = strlen(stem);
    if (n >= 4 && strcasecmp(stem + n - 4, ".mgt") == 0) stem[n - 4] = '\0';
    songSetOpenedFile(stem);
    if (gServerPairing.pushedSongDirty()) markSongDirty();
    else                                  markSongClean();
}
