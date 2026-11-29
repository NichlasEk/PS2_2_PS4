#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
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


extern "C" unsigned guest_irq_status() { return kernel().cpu().cop0_status; }
extern "C" void guest_set_eie(int enabled) {
    auto& status = kernel().cpu().cop0_status;
    status = (status & ~0x10000u) | (enabled ? 0x10000u : 0u);
}
extern "C" unsigned timer2_read(unsigned addr) { return kernel().memory().read32(addr); }
extern "C" void timer2_write(unsigned addr, unsigned value) { kernel().memory().write32(addr, value); }

extern "C" unsigned run_guest_irq11(void *regs);
extern "C" unsigned resume_guest_main(void *regs);
static bool returned_irq, resumed_main;
static decltype(R5900Context::r) interrupted_regs;
static uint32_t callback_stack_top;
static void timer_callback(uint8_t *, R5900Context *ctx, PS2Runtime *runtime) {
    if (ctx->pc != 0x10ac40 || getRegU32(ctx, 4) != 11 ||
        !callback_stack_top || getRegU32(ctx, 29) != callback_stack_top ||
        !(runtime->memory().read32(0x10001010) & 0x400))
        throw std::runtime_error("Unexpected timer callback context");
    ctx->pc = run_guest_irq11(ctx->r);
    if (ctx->pc != 0 || getRegU32(ctx, 29) != callback_stack_top || getRegU32(ctx, 2) != 0)
        throw std::runtime_error("IRQ handler did not return with restored stack");
    returned_irq = true;
}
static void resume_main(uint8_t *, R5900Context *ctx, PS2Runtime *runtime) {
    auto& scheduler = runtime->eeScheduler();
    if (!returned_irq || ctx->pc != 0x10a070 || scheduler.currentThreadId() != EeScheduler::kMainThreadId ||
        !scheduler.currentThread()->invocations.empty() ||
        std::memcmp(ctx->r, interrupted_regs, sizeof(interrupted_regs)) != 0)
        throw std::runtime_error("Interrupted main-thread state was not restored");
    ctx->pc = resume_guest_main(ctx->r);
    resumed_main = true;
    scheduler.requestStop();
}
extern "C" unsigned long long deliver_timer2(void *regs) {
    auto& runtime = kernel();
    auto& scheduler = runtime.eeScheduler();
    if (!runtime.registerFunction(0x10ac40, timer_callback) ||
        !runtime.registerFunction(0x10a070, resume_main))
        throw std::runtime_error("Cannot bind timer probe functions");
    std::memcpy(interrupted_regs, regs, sizeof(interrupted_regs));
    std::memcpy(scheduler.currentContext()->r, regs, sizeof(interrupted_regs));
    scheduler.currentContext()->pc = 0x10a070;
    const auto cycles = runtime.memory().cyclesUntilNextEeTimerInterrupt();
    if (!cycles || cycles > UINT32_MAX) throw std::runtime_error("No bounded timer event");
    if (cycles > 1) scheduler.accountCycles(static_cast<uint32_t>(cycles - 1));
    if (runtime.memory().read32(0x10001010) & 0x400)
        throw std::runtime_error("Timer compare fired early");
    scheduler.accountCycles(1);
    scheduler.run();
    if (!resumed_main) throw std::runtime_error("Main thread did not resume");
    return cycles;
}

// The game reserves the full top MiB for its main stack. Keep the upstream
// allocation policy first, then use a guest-heap block owned by this one-run probe.
extern "C" uint32_t __real__ZN10PS2Runtime25reserveAsyncCallbackStackEjj(
    PS2Runtime *, uint32_t, uint32_t);
extern "C" uint32_t __wrap__ZN10PS2Runtime25reserveAsyncCallbackStackEjj(
    PS2Runtime *runtime, uint32_t size, uint32_t alignment) {
    auto top = __real__ZN10PS2Runtime25reserveAsyncCallbackStackEjj(runtime, size, alignment);
    if (top) { callback_stack_top = top; return top; }
    if (size != 0x4000 || alignment != 16) return top;
    const auto base = runtime->guestMalloc(size, alignment);
    if (!base || base < runtime->guestHeapBase() ||
        base + size > runtime->guestHeapLimit()) return 0;
    callback_stack_top = base + size - 16;
    return callback_stack_top;
}
