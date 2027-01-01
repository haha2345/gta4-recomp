#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Opt-in PS 3.0 compatibility transforms, selected by length and fingerprint.
// All shader data comes from the caller.
namespace gta4_pixel {
struct Program {
    size_t start, words;
    uint32_t id;
};

template<class Word>
bool inspect(const Word *p, size_t n, Program &out) {
    static_assert(sizeof(Word) == 4);
    if (!p || n < 2 || p[0] != 0xffff0300u) return false;
    size_t start = 1;
    if ((p[1] & 0xffffu) == 0xfffeu) start = 2 + ((p[1] >> 16) & 0x7fffu);
    if (start >= n) return false;
    size_t end = start;
    for (;;) {
        if (end >= n || end - start >= 792) return false;
        const uint32_t op = p[end++];
        if (op == 0xffffu) break;
        if ((op & 0xffffu) == 0xfffeu) return false;
        end += (op >> 24) & 15u;
    }
    const auto *bytes = reinterpret_cast<const unsigned char *>(p + start);
    uint32_t id = 2166136261u;
    for (size_t i = 0; i < (end - start) * 4; ++i) id = (id ^ bytes[i]) * 16777619u;
    out = {start, end - start, id};
    return true;
}

inline bool is_cloud(Program s) {
    static constexpr struct { size_t words; uint32_t id; } variants[] = {
        {398,0x95b31800}, {434,0x0214f50d}, {111,0xc6963a09}, {625,0x0a2b9b0b},
        {433,0xe7bfe710}, {651,0xeb396c94}, {539,0xf453104a}, {440,0x44e90ff9},
        {404,0x48f9dab1}, {117,0xdfd9b541}, {766,0x28f7d9f0}, {581,0x12c23f8f},
        {792,0xe14cc1a9}
    };
    for (auto v : variants)
        if (v.words == s.words && v.id == s.id) return true;
    return false;
}

template<class Word>
void promote_destinations(std::vector<Word> &code, size_t start) {
    // Only destinations of known math and texture opcodes. For instance,
    // clearing a bit on an IFC source would corrupt its swizzle.
    for (size_t j = start; j + 1 < code.size(); j += 1 + ((code[j] >> 24) & 15)) {
        const unsigned args = (code[j] >> 24) & 15;
        if (!args) continue;
        switch (code[j] & 0xffffu) {
            case 1: case 2: case 4: case 5: case 8: case 10: case 18:
            case 36: case 66: case 88: case 91: case 92: case 93:
                code[j + 1] &= ~0x00200000u;  // D3DSPDM_PARTIALPRECISION
                break;
        }
    }
}

template<class Word>
void adapt(const Word *p, size_t n, bool clouds, bool trees, std::vector<Word> &out) {
    out.clear();
    Program s{};
    if ((!clouds && !trees) || !inspect(p, n, s)) return;
    if (clouds && is_cloud(s)) {
        out.assign(p, p + s.start + s.words);
        promote_destinations(out, s.start);
        return;
    }
    if (!trees) return;
    struct Tree {
        size_t words;
        uint32_t id;
        size_t pattern, kill;
        unsigned temp, constant;
    };
    // Do not match the shared cutout/depth pass or unrelated fence materials.
    static constexpr Tree variants[] = {
        {106, 0xa8634109u, 31, 85, 1, 0}, {587, 0x1ddabb7cu, 85, 143, 1, 1},
        {154, 0x326b772du, 81, 105, 20, 0}, {607, 0xb3376d53u, 116, 140, 20, 1}
    };
    for (const auto &v : variants) {
        if (v.words != s.words || v.id != s.id) continue;
        const size_t kill = s.start + v.kill;
        const Word dst = 0x800f0000u | v.temp;
        if (p[kill] != ((1u << 24) | 65u) || p[kill + 1] != dst) return;
        out.assign(p, p + s.start + v.pattern);
        // Emit one new ADD: diffuse alpha minus the existing threshold.
        // Preserve the input program's TEXKILL, lighting and fog.
        out.push_back((3u << 24) | 2u);
        out.push_back(dst);
        out.push_back(0x80ff0000u);             // r0.wwww
        out.push_back(0xa1ff0000u | v.constant); // -cN.wwww
        out.insert(out.end(), p + kill, p + s.start + s.words);
        return;
    }
}
} // namespace gta4_pixel
