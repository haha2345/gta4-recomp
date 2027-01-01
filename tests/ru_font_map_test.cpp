#include "../runtime/native_overrides/ru_font_map.h"
#include <array>
#include <cassert>
#include <cstdio>

int main() {
    // Construct a synthetic layout. No text, glyph images or font files needed.
    std::array<uint16_t, 12 * 256> map{};
    map.fill(253);
    for (int i = 0; i < 64; ++i) {
        map[110 + i] = (i < 3 ? 108 : 109) + i;
        for (int r = 9; r < 12; ++r) map[r * 256 + 110 + i] = 92 + i;
        if (i < 32) {
            for (int r = 3; r < 6; ++r) map[r * 256 + 110 + i] = (r == 5 ? 157 : 61) + i;
        }
    }
    const auto original = map;
    assert(gta4_ru::fix_maps(nullptr, map.size()) == -1);
    assert(gta4_ru::fix_maps(map.data(), map.size() - 1) == -1 && map == original);
    map[110] = 0;
    const auto unknown = map;
    assert(gta4_ru::fix_maps(map.data(), map.size()) == -1 && map == unknown);
    map = original;
    assert(gta4_ru::fix_maps(map.data(), map.size()) == 108);
    auto fixed = map;
    assert(gta4_ru::fix_maps(map.data(), map.size()) == 0 && map == fixed);
    for (int r = 0; r < 12; ++r) {
        for (int c = 32; c < 288; ++c) {
            int pos = r * 256 + c - 32;
            bool caps = r >= 3 && r <= 5;
            int expected = pos;
            if (caps && c >= 174 && c <= 205) expected -= 32;
            if ((caps || r >= 9) && (c == 247 || c == 248))
                expected = r * 256 + ((!caps && c == 247) ? 179 : 147) - 32;
            assert(map[pos] == original[expected]);
        }
    }
    map = original;
    map[3 * 256 + 142] = 42;
    assert(gta4_ru::fix_maps(map.data(), map.size()) == 107 && map[3 * 256 + 142] == 42);
    puts("Synthetic Cyrillic map: 108 repairs, idempotence and non-target layouts PASS");
}
