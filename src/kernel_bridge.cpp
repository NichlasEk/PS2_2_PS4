#include "ps2_runtime.h"
#include <cstring>
#include <stdexcept>

static PS2Runtime& kernel() {
    static PS2Runtime runtime;
    return runtime;
}

extern "C" void init_kernel_memory(unsigned char *memory) {
    kernel().initializeEeKernelState(memory);
}

extern "C" unsigned registered_handler(unsigned number) {
    uint32_t address = 0;
    if (!kernel().findEeSyscallOverride(number, address))
        throw std::runtime_error("Missing guest syscall handler");
    return address;
}

extern "C" void runtime_syscall(unsigned pc, void *registers, unsigned char *memory) {
    auto& runtime = kernel();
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

extern "C" unsigned read_timer_mode() {
    return kernel().memory().read32(0x10001810u);
}

extern "C" void set_timer_compare_for_test() {
    kernel().memory().write32(0x10001810u, 1u << 8);
}
