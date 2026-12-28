#include "../runtime/d3d9_bridge/pixel_compat.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

using Words = std::vector<uint32_t>;
int main(int argc, char **argv) {
    // Synthetic comment, MOV and IFC. Change only the MOV destination.
    constexpr uint32_t pp = 1u << 21;
    Words mock = {0xffff0300u, 0x0001fffe, 7, (2u << 24) | 1u, pp, pp,
                  (2u << 24) | 41u, pp, pp, 65535u};
    gta4_pixel::Program info{};
    assert(!gta4_pixel::inspect<uint32_t>(nullptr, 1, info));
    for (size_t i = 0; i < mock.size(); ++i)
        assert(!gta4_pixel::inspect(mock.data(), i, info));
    assert(gta4_pixel::inspect(mock.data(), mock.size(), info));
    assert(info.start == 3 && info.words == 7);
    Words out{123};
    gta4_pixel::adapt(mock.data(), mock.size(), true, true, out);
    assert(out.empty());
    Words copy = mock;
    gta4_pixel::promote_destinations(copy, info.start);
    mock[4] = 0;
    assert(copy == mock);
    puts("Synthetic PS: bounds, unknown program and operand selection PASS");

    // Optional: read individual local effect files. No program data is printed.
    unsigned programs = 0, clouds = 0, trees = 0;
    for (int arg = 1; arg < argc; ++arg) {
        std::ifstream file(argv[arg], std::ios::binary);
        assert(file.good());
        std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
        unsigned c = 0, t = 0;
        for (size_t i = 0; i + 8 <= bytes.size(); ++i) {
            uint32_t version;
            memcpy(&version, bytes.data() + i, 4);
            if (version != 0xffff0300u) continue;
            Words p(std::min<size_t>(4096, (bytes.size() - i) / 4));
            memcpy(p.data(), bytes.data() + i, p.size() * 4);
            if (!gta4_pixel::inspect(p.data(), p.size(), info)) continue;
            ++programs;
            gta4_pixel::adapt(p.data(), p.size(), true, true, out);
            if (out.empty()) continue;
            const bool cloud = gta4_pixel::is_cloud(info);
            const size_t length = info.start + info.words;
            assert(out.back() == 65535u);
            if (cloud) {
                ++c;
                assert(out.size() == length && !std::equal(out.begin(), out.end(), p.begin()));
                for (size_t j = 0; j < length; ++j)
                    if (out[j] != p[j]) assert((out[j] ^ p[j]) == pp && !(out[j] & pp));
            } else {
                ++t;
                gta4_pixel::Program modified{};
                assert(out.size() < length && gta4_pixel::inspect(out.data(), out.size(), modified));
                unsigned kills = 0;
                for (size_t j = info.start; j < out.size() - 1; j += 1 + ((out[j] >> 24) & 15))
                    if ((out[j] & 65535u) == 65) {
                        assert(j >= 4 && (out[j - 4] & 65535u) == 2 && out[j - 3] == out[j + 1]);
                        ++kills;
                    }
                assert(kills == 1);
            }
            Words result;
            gta4_pixel::adapt(p.data(), p.size(), false, false, result);
            assert(result.empty());
            gta4_pixel::adapt(p.data(), p.size(), !cloud, cloud, result);
            assert(result.empty());
            gta4_pixel::adapt(p.data(), length, cloud, !cloud, result);
            assert(result == out);
            Words stripped{version};
            stripped.insert(stripped.end(), p.begin() + info.start, p.begin() + length);
            gta4_pixel::adapt(stripped.data(), stripped.size(), cloud, !cloud, result);
            assert(result.size() == out.size() - info.start + 1 && result[0] == version);
            assert(std::equal(result.begin() + 1, result.end(), out.begin() + info.start));
            for (size_t j = 0; j < length; ++j) {
                gta4_pixel::adapt(p.data(), j, true, true, result);
                assert(result.empty());
            }
            p[info.start + 1] ^= 1;
            gta4_pixel::adapt(p.data(), p.size(), true, true, result);
            assert(result.empty());
        }
        const char *name = std::strrchr(argv[arg], '/');
        name = name ? name + 1 : argv[arg];
        assert(c == (std::strcmp(name, "gta_atmoscatt_clouds.fxc") == 0 ? 7u : 0u));
        assert(t == (std::strcmp(name, "gta_trees.fxc") == 0 ? 2u : 0u));
        clouds += c;
        trees += t;
    }
    if (argc > 1) printf("Programs: %u, cloud: %u, tree: %u\n", programs, clouds, trees);
}
