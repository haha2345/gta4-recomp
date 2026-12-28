#pragma once
#include <cstdint>
#include <cstddef>

namespace gta4_ru {
// The 1C PC font mapping is indexed by code unit minus space. Each of
// four styles has three independent 256-entry maps. 253 means no glyph.
inline int fix_maps(uint16_t *map, size_t cells) {
    if (!map || cells < 12*256) return -1;
    auto at = [map](unsigned row, unsigned ch) -> uint16_t& {
        return map[row*256 + ch - 32];
    };
    // Recognize the Russian face by its *entire* upper-case run and the
    // two alphabets in the normal face. No reliance on the menu language.
    for (unsigned i=0; i<32; ++i) {
        // In the 1C normal face cell 111 interrupts the run after В.
        if (at(0,142+i) != (i<3 ? 108 : 109)+i || at(0,174+i) != 141+i ||
            at(3,142+i) != 61+i || at(4,142+i) != 61+i ||
            at(5,142+i) != 157+i) return -1;
    }
    int changed = 0;
    auto fill = [&](unsigned row, unsigned ch, unsigned from) {
        auto& dst = at(row,ch);
        if (dst == 253 && at(row,from)<208) {
            dst = at(row,from);
            ++changed;
        }
    };
    for (unsigned row=3; row<=5; ++row) {
        for (unsigned i=0; i<32; ++i) fill(row,174+i,142+i);
        fill(row,247,147); // no Yo in this caps-only face
        fill(row,248,147);
    }
    for (unsigned row=9; row<=11; ++row) {
        if (at(row,147)==97 && at(row,179)==129) {
            fill(row,247,179);
            fill(row,248,147);
        }
    }
    return changed;
}
}
