#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <tuple>

class GradiusVuProfile {
    using Key = std::tuple<uint32_t, uint32_t, uint32_t>;
    std::map<Key, uint64_t> counts;
    FILE *file = nullptr;
    GradiusVuProfile() {
        if (const char *path = std::getenv("GRADIUS_VU_RECORD")) {
            file = std::fopen(path, "a");
            if (!file)
                std::perror("Opening VU profile");
        }
    }
    ~GradiusVuProfile() {
        if (!file)
            return;
        for (const auto &[key, n] : counts) {
            const auto [pc, lo, hi] = key;
            std::fprintf(file, "%x %x %x %llx\n", pc, lo, hi, static_cast<unsigned long long>(n));
        }
        std::fclose(file);
    }

  public:
    static void record(uint32_t pc, uint32_t lo, uint32_t hi) {
        static thread_local GradiusVuProfile profile;
        if (profile.file)
            ++profile.counts[{pc, lo, hi}];
    }
};
