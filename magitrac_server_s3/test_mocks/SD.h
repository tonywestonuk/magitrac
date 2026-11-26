#pragma once
// Host stub for test_seq.cpp: just enough of File for SongMigration.h to read
// a song from a file on the Mac.
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
class File {
public:
    FILE* fp = nullptr;
    int read(uint8_t* b, size_t n) { return fp ? (int)fread(b, 1, n, fp) : -1; }
    size_t write(const uint8_t* b, size_t n) { return fp ? fwrite(b, 1, n, fp) : 0; }
    size_t write(uint8_t b) { return write(&b, 1); }
    operator bool() const { return fp != nullptr; }
};
