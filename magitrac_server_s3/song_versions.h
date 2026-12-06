#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

// Song versions (the owner's rule, 2026-12-06): a save never overwrites a
// song.  Saving one that has a file writes its next version — Song.mgt, then
// Song.2.mgt, Song.3.mgt — and the highest is the song: lists show one row per
// song and a load takes its latest version.  Everywhere else (lists, the
// client, setlists, srvActiveName) a song is named by its base file, Song.mgt.
// The card work is in commands_server.ino; these are the naming rules alone.

static const int SONG_VERSION_MAX = 9999;   // four digits: see songVersionSplit

// Splits a song file name: "Song.3.mgt" → stem "Song", version 3; "Song.mgt"
// → "Song", 1.  A trailing ".N" is a version only for N 2..9999 written
// without a leading zero, so "Take.1.mgt" and "Mix.02.mgt" are songs of their
// own.  False for a dot-file (a macOS "._" sidecar), anything not .mgt, or a
// stem that doesn't fit stemCap.
inline bool songVersionSplit(const char* file, char* stem, size_t stemCap, int* version) {
    size_t n = strlen(file);
    if (file[0] == '.' || n < 5 || strcasecmp(file + n - 4, ".mgt") != 0) return false;
    n -= 4;                                          // the stem, with any version
    int ver = 1;
    size_t d = n;
    while (d > 0 && file[d - 1] >= '0' && file[d - 1] <= '9') d--;
    if (d < n && n - d <= 4 && d >= 2 && file[d - 1] == '.' && file[d] != '0') {   // ≤ SONG_VERSION_MAX
        int v = 0;
        for (size_t i = d; i < n; i++) v = v * 10 + (file[i] - '0');
        if (v >= 2) { ver = v; n = d - 1; }
    }
    if (n == 0 || n >= stemCap) return false;
    memcpy(stem, file, n);
    stem[n] = '\0';
    *version = ver;
    return true;
}

// Adds `version` to `list` (`*count` entries, newest first), keeping only the
// newest `max` — a song's versions gathered in one pass over the directory.
inline void songVersionKeepNewest(uint16_t* list, int* count, int max, int version) {
    int pos = *count;
    while (pos > 0 && list[pos - 1] < version) pos--;
    if (pos >= max) return;
    int end = *count < max ? *count : max - 1;   // the last slot still kept after the shift
    memmove(list + pos + 1, list + pos, (size_t)(end - pos) * sizeof(*list));
    list[pos] = (uint16_t)version;
    if (*count < max) (*count)++;
}

// Version `version` of song `stem` as a file name: 1 is "Song.mgt".
inline void songVersionFile(const char* stem, int version, char* out, size_t cap) {
    if (version <= 1) snprintf(out, cap, "%s.mgt", stem);
    else              snprintf(out, cap, "%s.%d.mgt", stem, version);
}
