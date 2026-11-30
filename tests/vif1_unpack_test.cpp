#include "ps4/vif1_unpack.h"
#include <array>
#include <cassert>
#include <random>
#include <vector>

template<unsigned Components>
static void compare(std::mt19937 &rng) {
    std::array<uint32_t, 4096> expected;
    uint32_t row[4], col[4];
    for (auto &x : expected) x = rng();
    for (auto &x : row) x = rng();
    for (auto &x : col) x = rng();
    auto actual = expected;
    for (unsigned trial = 0; trial < 512; ++trial) {
        const unsigned mask = rng();
        const unsigned cycleLength = 1 + rng() % 255;
        const unsigned count = 1 + rng() % 256;
        const unsigned address = trial % 2 ? 1023 : rng() % 1024;
        std::vector<uint32_t> input(count * Components);
        for (auto &x : input) x = rng();
        unpackMasked32<Components>(reinterpret_cast<uint8_t *>(actual.data()), address,
                                   reinterpret_cast<const uint8_t *>(input.data()),
                                   count, cycleLength, mask, row, col);
        for (unsigned i = 0; i < count; ++i) {
            unsigned c = std::min(i % cycleLength, 3u);
            for (unsigned lane = 0; lane < 4; ++lane) {
                unsigned select = (mask >> (8 * c + 2 * lane)) & 3u;
                auto &out = expected[((address + i) % 1024) * 4 + lane];
                if (select == 0 && lane < Components) out = input[i * Components + lane];
                if (select == 1) out = row[lane];
                if (select == 2) out = col[c];
            }
        }
        assert(actual == expected);
    }
}

int main() {
    std::mt19937 rng(37);
    compare<2>(rng);
    compare<3>(rng);
}
