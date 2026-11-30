#include "ps4/vif1_worker.h"

#include <cassert>
#include <stdexcept>

namespace gfx = GradiusGraphics;

int main() {
    for (unsigned pass = 0; pass < 2; ++pass) {
        gfx::start();
        unsigned received = 0;
        for (unsigned i = 0; i < 128; ++i) {
            auto bytes = gfx::takeBuffer();
            bytes.assign(32, static_cast<uint8_t>(i));
            auto *storage = bytes.data();
            gfx::submit([&, storage, i](gfx::Buffer &owned) {
                assert(gfx::onWorker() && gfx::isolatedVu());
                assert(owned.data() == storage && owned[0] == i);
                assert(received++ == i);
                gfx::wait();
            }, std::move(bytes), true);
        }
        gfx::runAndWait([&](gfx::Buffer &) {
            assert(!gfx::isolatedVu() && received == 128);
        });
        gfx::finish();
        assert(!gfx::active());
    }

    gfx::start();
    gfx::submit([](gfx::Buffer &) { throw std::runtime_error("test"); });
    try {
        gfx::finish();
        return 1;
    } catch (const std::runtime_error &) {
        assert(!gfx::active());
    }
}
