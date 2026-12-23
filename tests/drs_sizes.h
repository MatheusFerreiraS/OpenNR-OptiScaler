// Dynamic resolution for the NGX smokes: frames before <from> render at the small size (the one the feature is made
// with), then the size goes up and down between it and the kit's, the first step already past the small one.
#pragma once
#include <cstdint>

struct DrsSizes
{
    uint32_t w = 0, h = 0;
    int from = 0;

    bool starts(int f) const { return w && f == from; }
    void at(int f, uint32_t fullW, uint32_t fullH, uint32_t& rw, uint32_t& rh) const
    {
        static const int steps[] = { 1, 3, 2, 4, 0, 4, 1, 4 };
        const int s = !w ? 4 : f < from ? 0 : steps[(f - from) % 8];
        const uint32_t sw = w ? w : fullW, sh = w ? h : fullH;
        rw = sw + (fullW - sw) * s / 4;
        rh = sh + (fullH - sh) * s / 4;
    }
};
