#include "gow2_spr.h"
#include <array>
#include <cassert>

int main() {
    std::array<uint8_t, 16384> spr{};
    std::array<uint8_t, 512> ram{};
    auto put = [&](unsigned pos, unsigned kind, unsigned count, unsigned dest) {
        uint64_t tag = (uint64_t(dest) << 32) | (kind << 28) | count;
        std::memcpy(spr.data() + pos, &tag, sizeof(tag));
    };
    uint32_t next = 0, madr = 0, tag = 0, copied = 0;
    auto run = [&](uint32_t start) {
        return gow2_spr_chain(spr.data(), start, ram.size(),
            [&](uint32_t dst, const uint8_t *src, uint32_t n) {
                ++copied;
                std::memcpy(ram.data() + dst, src, n);
            }, next, madr, tag);
    };
    put(0, 1, 4, 192);
    put(80, 1, 8, 384);
    put(224, 7, 0, 0);
    spr[16] = 4;
    spr[79] = 5;
    spr[96] = 8;
    spr[223] = 9;
    assert(run(0) && copied == 2 && next == 240 && madr == 0 && tag == 0x70000000);
    assert(ram[192] == 4 && ram[255] == 5 && ram[384] == 8 && ram[511] == 9);
    copied = 0;
    put(80, 1, 8, 400);
    assert(!run(0) && !copied);
    put(80, 1, 4, 1);
    assert(!run(0) && !copied);
    put(80, 3, 0, 0);
    assert(!run(0) && !copied);
    put(16368, 1, 0, 0);
    assert(!run(16368) && !copied);
    put(16368, 7, 1, 0);
    assert(!run(16368) && !copied);
    put(16368, 7, 0, 0);
    assert(run(16368) && !copied && next == 0);
    assert(!run(1) && !run(16384));
}
