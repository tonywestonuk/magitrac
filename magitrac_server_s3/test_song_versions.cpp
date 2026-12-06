// Host test for song_versions.h (the song file versioning rules):
//   cd /Users/tonyweston/magitrac/magitrac_server_s3
//   g++ -std=c++11 -Wall test_song_versions.cpp -o test_song_versions && ./test_song_versions
#include <stdio.h>
#include "song_versions.h"

static int sPass = 0, sFail = 0;
#define CHECK(c, what) do { if (c) { sPass++; printf("  PASS  %s\n", what); } \
                            else   { sFail++; printf("  FAIL  %s\n", what); } } while (0)

static bool split(const char* f, const char* stem, int ver) {
    char s[24];
    int v = 0;
    return songVersionSplit(f, s, sizeof s, &v) && strcmp(s, stem) == 0 && v == ver;
}

static bool notSong(const char* f) {
    char s[24];
    int v;
    return !songVersionSplit(f, s, sizeof s, &v);
}

int main() {
    printf("test_song_versions\n");
    CHECK(split("Song.mgt", "Song", 1),               "Song.mgt is version 1");
    CHECK(split("Song.2.mgt", "Song", 2),             "Song.2.mgt is version 2");
    CHECK(split("Song.37.MGT", "Song", 37),           "any case of .mgt");
    CHECK(split("Mr. Blue Sky.mgt", "Mr. Blue Sky", 1), "dots inside a name are kept");
    CHECK(split("Mr. Blue Sky.4.mgt", "Mr. Blue Sky", 4), "...and its versions split off");
    CHECK(split("Take.1.mgt", "Take.1", 1),           ".1 is not a version (song.mgt is 1)");
    CHECK(split("Mix.02.mgt", "Mix.02", 1),           "a leading zero is not a version");
    CHECK(split("Mix.12345.mgt", "Mix.12345", 1),     "five digits is not a version");
    CHECK(split("Opus 9.mgt", "Opus 9", 1),           "a number without a dot is the name");
    CHECK(split("7.mgt", "7", 1),                     "a name that is only digits");
    CHECK(split("1.5.mgt", "1", 5),                   "a one-character stem with a version");
    CHECK(notSong("._Song.mgt"),                      "macOS sidecar is not a song");
    CHECK(notSong("_restore.tmp"),                    "the restore temp is not a song");
    CHECK(notSong("Song.mgt.bak"),                    "a save's .bak is not a song");
    CHECK(notSong(".mgt"),                            "no stem");
    CHECK(notSong(".2.mgt"),                          "a dot-file with a version");
    {
        char s[8];
        int v;
        CHECK(!songVersionSplit("Longer than eight.mgt", s, sizeof s, &v), "a stem too long for the buffer");
        CHECK(songVersionSplit("Seven77.9.mgt", s, sizeof s, &v) && v == 9, "the version doesn't count against it");
    }
    char f[40];
    songVersionFile("Song", 1, f, sizeof f);
    CHECK(strcmp(f, "Song.mgt") == 0,                 "version 1 is the plain name");
    songVersionFile("Song", 3, f, sizeof f);
    CHECK(strcmp(f, "Song.3.mgt") == 0,               "version 3 is Song.3.mgt");
    songVersionFile("Mr. Blue Sky", 12, f, sizeof f);
    CHECK(split(f, "Mr. Blue Sky", 12),               "a written name splits back the same");
    {
        // Directory order is arbitrary; the list comes out newest first.
        uint16_t l[4];
        int n = 0;
        const int seen[] = {3, 1, 7, 2, 5, 6};
        for (int v : seen) songVersionKeepNewest(l, &n, 4, v);
        CHECK(n == 4 && l[0] == 7 && l[1] == 6 && l[2] == 5 && l[3] == 3,
              "keeps the newest four, newest first");
        uint16_t m[8];
        int k = 0;
        songVersionKeepNewest(m, &k, 8, 2);
        songVersionKeepNewest(m, &k, 8, 9);
        songVersionKeepNewest(m, &k, 8, 1);
        CHECK(k == 3 && m[0] == 9 && m[1] == 2 && m[2] == 1, "short list, any order in");
        uint16_t o[2] = {0, 0};
        int j = 0;
        songVersionKeepNewest(o, &j, 2, 4);
        songVersionKeepNewest(o, &j, 2, 8);
        songVersionKeepNewest(o, &j, 2, 1);
        CHECK(j == 2 && o[0] == 8 && o[1] == 4, "an older one than a full list holds is left out");
    }
    printf("\n%d passed, %d failed\n", sPass, sFail);
    return sFail ? 1 : 0;
}
