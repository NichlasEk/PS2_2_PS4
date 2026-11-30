#include "runtime/ps2_vu1.h"
#include "replay_io.h"
#ifdef GRADIUS_VU_VIDEO
#include "preview.h"
#endif
#include <array>
#include <cstring>
#include <ctime>
#include <memory>

struct Sample {
    VU1State state;
    uint32_t start, top, itop, budget;
    std::array<uint8_t, 16384> code, data;
};
static_assert(sizeof(Sample) == 33448, "Stage 1 replay layout mismatch");
static uint64_t digest = 1;
static unsigned packets;
static bool verify;

static void hash(const void *p, size_t n) {
    auto bytes = static_cast<const uint8_t *>(p);
    while (n--) digest = (digest ^ *bytes++) * 1099511628211ULL;
}

void replay_packet(const uint8_t *p, uint32_t bytes) {
    if (verify) {
#ifdef GRADIUS_VU_VIDEO
        preview_packet(p, bytes);
#endif
        ++packets;
        hash(&bytes, sizeof(bytes));
        hash(p, bytes);
    }
}

static uint64_t nanoseconds() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) std::abort();
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

int main(int argc, char **argv) {
#ifdef __ORBIS__
    const char *path = "/app0/stage.bin";
    FILE *log = fopen("/data/gradius-vu-replay.log", "w");
    if (!log) log = stdout;
#else
    if (argc != 2) return 1;
    const char *path = argv[1];
    FILE *log = stdout;
#endif
    auto samples = std::make_unique<Sample[]>(256);
    FILE *f = fopen(path, "rb");
    if (!f || fread(samples.get(), sizeof(Sample), 256, f) != 256 || fgetc(f) != EOF || ferror(f)) {
        fprintf(log, "Invalid 256-call VU1 capture at %s\n", path);
        return 1;
    }
    fclose(f);
    static VU1Interpreter vu;
    static std::array<uint8_t, 16384> code{}, data{};
    PS2Memory mem;
    mem.code = code.data();
    GS gs;
    uint64_t elapsed = 0;
    for (unsigned round = 0; round < 16; ++round) {
        verify = round == 0;
        for (unsigned j = 0; j < 256; ++j) {
#ifdef GRADIUS_VU_VIDEO
            if (verify) preview_begin_sample();
#endif
            const Sample &s = samples[j];
            if (code != s.code) { code = s.code; ++mem.generation; }
            data = s.data;
            vu.state() = s.state;
            const uint64_t start = nanoseconds();
            vu.execute(code.data(), code.size(), data.data(), data.size(), gs, &mem,
                       s.start, s.top, s.itop, s.budget);
            if (verify) {
                hash(&vu.state(), sizeof(VU1State));
                hash(data.data(), data.size());
            } else elapsed += nanoseconds() - start;
        }
    }
    fprintf(log, "calls=256 packets=%u hash=%016llx timed_passes=15 total_us=%llu\n",
            packets, (unsigned long long)digest, (unsigned long long)(elapsed / 1000));
    bool passed = true;
#ifdef __ORBIS__
    unsigned expected_packets;
    unsigned long long expected_hash;
    FILE *reference = fopen("/app0/host-reference.txt", "r");
    passed = reference && fscanf(reference, "calls=256 packets=%u hash=%llx",
                                 &expected_packets, &expected_hash) == 2 &&
             expected_packets == packets && expected_hash == digest;
    if (reference) fclose(reference);
    fprintf(log, "Jaguar host reference: %s\n", passed ? "PASS" : "FAIL");
#endif
#ifdef GRADIUS_VU_VIDEO
    passed = preview_present(log) && passed;
#endif
    fflush(log);
    if (log != stdout) fclose(log);
    return passed ? 0 : 2;
}
