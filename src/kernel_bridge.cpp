#include "ps2_runtime.h"
#include <cstring>
#include <stdexcept>

extern "C" void runtime_syscall(unsigned pc, void *registers, unsigned char *memory) {
    static PS2Runtime runtime;
    auto& cpu = runtime.cpu();
    static_assert(sizeof(cpu.r) == 32 * 16);
    std::memcpy(cpu.r, registers, sizeof(cpu.r));
    cpu.pc = pc;
    runtime.handleSyscall(memory, &cpu);
    if (getRegU32(&cpu, 3) == 0x3d &&
        (runtime.guestHeapBase() != 0x004bf780 || runtime.guestHeapLimit() != 0x01f00000))
        throw std::runtime_error("Unexpected configured guest heap");
    std::memcpy(registers, cpu.r, sizeof(cpu.r));
}
