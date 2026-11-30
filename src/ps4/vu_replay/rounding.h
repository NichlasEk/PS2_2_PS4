#pragma once
#include <xmmintrin.h>

// VU arithmetic uses round-toward-zero for both SIMD and x87 operations.
class ReplayRounding {
    unsigned mxcsr;
    unsigned short x87;
public:
    ReplayRounding() : mxcsr(_mm_getcsr()) {
        asm volatile("fnstcw %0" : "=m"(x87));
        const unsigned short truncate = x87 | 0x0c00;
        asm volatile("fldcw %0" :: "m"(truncate));
        _mm_setcsr(mxcsr | _MM_ROUND_TOWARD_ZERO);
    }
    ~ReplayRounding() {
        _mm_setcsr(mxcsr);
        asm volatile("fldcw %0" :: "m"(x87));
    }
};
