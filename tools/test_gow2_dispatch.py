"""Check Linux direct dispatch against the complete generated EE page table."""
from pathlib import Path
import re
import subprocess
import tempfile


def check_handoff(source, generated):
    """Compare the Linux and original switch destinations with stub handlers."""
    selector = source.index("    const int verify_first_vif =")
    first = source.index("    case ", selector)
    default = source.index("    default:", first)
    body = source.index("        unsigned syscall_pc", default)
    cases = re.findall(r"^    case (0x[0-9a-f]+):", source[first:default], re.M)
    assert cases and "0x18ae28" in cases and "0x0" not in cases
    dispatch = source[selector:first] + "".join(
        f"    case {pc}: return {pc};\n" for pc in cases
    ) + source[default:body] + "        return 0;\n    }\n    }\n}\n"
    code = """
#include <stdio.h>
static unsigned started, initial_handoff_complete;
static unsigned gow2_dma_starts(void) { return started; }
#undef GOW2_WAYLAND
static unsigned original(unsigned pc) {
""" + dispatch + """
#define GOW2_WAYLAND
static unsigned linux_step(unsigned pc) {
""" + dispatch + """
int main(void) {
    const unsigned addresses[] = {
""" + (generated / "constructor_addresses.inc").read_text() + ",".join(cases) + """
    };
    unsigned n = 0;
    for (started = 0; started <= 1; ++started)
        for (initial_handoff_complete = 0; initial_handoff_complete <= 1; ++initial_handoff_complete)
            for (unsigned i = 0; i < sizeof(addresses)/sizeof(addresses[0]); ++i) {
                if (original(addresses[i]) != linux_step(addresses[i])) return 1;
                ++n;
            }
    printf("%u bootstrap dispatch choices matched\\n", n);
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "handoff"
        subprocess.run(["clang", "-std=c11", "-O2", "-x", "c", "-", "-o", exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)


def main():
    root = Path(__file__).resolve().parents[1]
    generated = root / "build/gow2"
    source = (root / "src/gow2_probe.c").read_text()
    check_handoff(source, generated)
    kernel = (root / "src/gow2_kernel.cpp").read_text()
    first = source.index("unsigned gow2_geometry_step(")
    last = source.index("\n#endif", first)
    # Block-specific hooks need the full dispatch path. Flag new hooks
    # inside this range for review when changing the kernel.
    hooks = re.findall(r"\b0x17[0-9a-fA-F]{4}[uU]?\b", kernel + source[last:])
    if hooks:
        raise RuntimeError(f"Check kernel hooks in the direct dispatch range {hooks}")
    # A chained block cannot make a syscall or bypass an entry hook.
    # Compile the actual eligibility predicate against generated addresses.
    predicate = kernel.split("auto ordinary = [](unsigned pc) {", 1)[1].split("};", 1)[0]
    hooks = re.findall(r"entry\s*==\s*(0x[0-9a-fA-F]+)", kernel)
    syscalls = []
    for page in (generated / "ee-pages").glob("page_*.c"):
        syscalls.extend(re.findall(r"\*syscall_pc = (0x[0-9a-fA-F]+)", page.read_text()))
    if not hooks or not syscalls:
        raise RuntimeError("Missing EE hooks or generated system calls")
    checks = "constexpr bool ordinary(unsigned pc) {" + predicate + "}\n"
    checks += "".join(f"static_assert(!ordinary({pc}));\n" for pc in set(hooks + syscalls))
    subprocess.run(["clang++", "-std=c++20", "-fsyntax-only", "-x", "c++", "-"],
                   input=checks, text=True, check=True)
    entries = (generated / "constructor_addresses.inc").read_text()
    pages = (generated / "constructor.inc").read_text()
    # Unique page tags let the test exercise every slot without executing
    # an arbitrary block with uninitialized game memory.
    tags = re.findall(r"^unsigned (page_([0-9a-f]+))\(", pages, re.M)
    stubs = "".join(
        f"unsigned {name}(unsigned pc, unsigned *s, unsigned *u) "
        f"{{ return pc ^ (0x{tag}u << 16); }}\n" for name, tag in tags
    )
    code = """
#include <stdio.h>
#include <stdlib.h>
typedef struct { unsigned long long low, high; } Reg;
static Reg boot_regs[32], *r = boot_regs;
static unsigned current_block_pc, unsupported_instruction_pc;
static unsigned char *ram;
static void runtime_syscall(unsigned pc, Reg *regs, unsigned char *memory) { abort(); }
""" + pages + stubs + source[first:last] + """
int main(void) {
    unsigned addresses[] = {
""" + entries + """
    };
    Reg regs[32] = {0};
    unsigned checked = 0;
    for (size_t i = 0; i < sizeof(addresses)/sizeof(addresses[0]); ++i) {
        const unsigned pc = addresses[i];
        if ((pc >> 16) != 0x17) continue;
        unsigned syscall = 0, unknown = 0;
        regs[0].low = regs[0].high = 1;
        if (gow2_geometry_step(pc, regs) != constructor_block(pc, &syscall, &unknown) ||
            unknown || syscall || current_block_pc != pc || r != boot_regs ||
            regs[0].low || regs[0].high || unsupported_instruction_pc)
            return 1;
        ++checked;
    }
    printf("%u EE page targets matched\\n", checked);
    return checked == 0;
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "dispatch"
        subprocess.run(["clang", "-std=c11", "-x", "c", "-", "-o", exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
