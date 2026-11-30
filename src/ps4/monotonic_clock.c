#include <time.h>

int __real_clock_gettime(clockid_t clock_id, struct timespec *value);

// OpenOrbis musl uses the Linux ID for CLOCK_MONOTONIC. The PS4 kernel
// interprets that ID as CLOCK_VIRTUAL (process user CPU time).
int __wrap_clock_gettime(clockid_t clock_id, struct timespec *value) {
    enum { orbis_clock_monotonic = 4 };
    return __real_clock_gettime(clock_id == CLOCK_MONOTONIC ? orbis_clock_monotonic : clock_id,
                                value);
}
