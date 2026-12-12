"""Generate bounded startup blocks for the US God of War II kernel probe."""
import argparse
import hashlib
from itertools import groupby
import struct

from dispatch import reachable_blocks
from startup import Disc, ROOT, emit_block, statement


def generate_constructor(elf, offset, base, out):
    # The boot ELF hash is checked before decoding. Follow direct calls and
    # branches across its EE text; jump tables below supply indirect roots.
    def allowed(pc):
        return 0x100008 <= pc < 0x2d7724 and not pc % 4

    def word(pc):
        return struct.unpack_from("<I", elf, offset + pc - base)[0]

    roots = [
        0x11d7f8, 0x11e280, 0x11e9a0, 0x11ede0, 0x11f240, 0x11f488, 0x120898,
        0x121788, 0x127718, 0x127b80, 0x13bc80, 0x13f1e0, 0x140128, 0x140248,
        0x140a98, 0x142058, 0x142888, 0x142b58, 0x145e98, 0x1463d4, 0x14bc20,
        0x14c658, 0x14d538, 0x14d6b0, 0x14dfa8, 0x14fb00, 0x158d20, 0x159068,
        0x15a8f4, 0x15a960, 0x15fc68, 0x15fde0, 0x160bc8, 0x160c10, 0x1615b0,
        0x162138, 0x162fa0, 0x162fe8, 0x163328, 0x1654d0, 0x16bc58, 0x16bd38,
        0x16bf58, 0x16c198, 0x177210, 0x17ede0, 0x17ff38, 0x1816c8, 0x181860,
        0x185748, 0x185968, 0x185978, 0x1859f0, 0x185a78, 0x185b40, 0x185bc8,
        0x185be0, 0x186784, 0x186b50, 0x187048, 0x187808, 0x187848, 0x187a58,
        0x187aa0, 0x18a278, 0x18a3c8, 0x18ae88, 0x18cb68, 0x18cbe0, 0x18d9a0,
        0x18ed38, 0x18fb70, 0x192fb8, 0x1dd5e8, 0x1de248, 0x1efa60, 0x25a2d8,
        0x26a350, 0x26a6e0, 0x2709b0, 0x270b08, 0x272110, 0x2721a0, 0x272fd8,
        0x273290, 0x277118, 0x2786c8, 0x27bac0, 0x27bb10, 0x27ca28, 0x27ce10,
        0x27d570, 0x27db58, 0x27f420, 0x27f820, 0x27f920, 0x27f9b0, 0x27f9f0,
        0x288468, 0x288498, 0x2884a8, 0x288b08, 0x288b10, 0x28b6e8, 0x28b6f0,
        0x28bce8, 0x28bcf0, 0x291288, 0x291818, 0x291938, 0x2a773c, 0x2b8cc0,
        0x2bf7f4, 0x2c6d2c, 0x2cf968, 0x2d2028, 0x2d25b8, 0x2d2ab0,
    ]
    # Callbacks assigned in code need not appear in a static method table.
    # Include aligned stack-frame allocations from the checked ELF's text.
    for pc in range(0x100008, 0x2d7724, 4):
        op = word(pc)
        if op >> 16 == 0x27bd and op & 0x8000 and op & 7 == 0:
            roots.append(pc)
        # A LUI followed by ADDIU or ORI can materialize a callback pointer.
        if op >> 26 == 15 and 0x10 <= (op & 0xffff) <= 0x2e:
            reg = (op >> 16) & 31
            high = (op & 0xffff) << 16
            for pos in range(pc + 4, min(pc + 36, 0x2d7724), 4):
                use = word(pos)
                if (use >> 21) & 31 != reg:
                    continue
                low = use & 0xffff
                if use >> 26 == 9:
                    target = high + ((low ^ 0x8000) - 0x8000)
                elif use >> 26 == 13:
                    target = high | low
                else:
                    continue
                if allowed(target):
                    roots.append(target)
    # libmpeg selects its luma/chroma motion routines from a table in .data.
    roots.extend(word(pos) for pos in range(0x2d9448, 0x2d9488, 4))
    # Switches, virtual calls and server callbacks take destinations from
    # .data and .rodata. A candidate only executes if the guest actually branches to it.
    for pos in range(0x2d7724, 0x2fbda8, 4):
        target = word(pos)
        if allowed(target):
            roots.append(target)

    def game_statement(instruction, pc):
        if instruction & ~(31 << 16) == 0x40004800:  # MFC0 Count
            rt = (instruction >> 16) & 31
            return f'r[{rt}].low = sx32(gow2_read_count());' if rt else ';'
        if instruction & ~(31 << 16) == 0x4840e800:  # CFC2 VPU_STAT
            rt = (instruction >> 16) & 31
            return f'r[{rt}].low = sx32(gow2_vpu_stat());' if rt else ';'
        if instruction & 0xffe0003f == 0x46000016:  # RSQRT.S fd, fs, ft
            fd, fs, ft = ((instruction >> shift) & 31 for shift in (6, 11, 16))
            return f'f[{fd}] = gow2_frsqrt(f[{fs}], f[{ft}]);'
        return statement(instruction, pc)

    blocks = reachable_blocks(roots, word, allowed, game_statement)
    page_dir = out / "ee-pages"
    page_dir.mkdir(exist_ok=True)
    pages = []
    args = "unsigned pc, unsigned *syscall_pc, unsigned *unknown_pc"
    for page, entries in groupby(sorted(blocks), key=lambda pc: pc >> 13):
        pages.append(page)
        with (page_dir / f"page_{page:x}.c").open("w") as code:
            print('#include "dispatch_state.h"', file=code)
            print("unsigned gow2_read_count(void);", file=code)
            print("unsigned gow2_vpu_stat(void);", file=code)
            print(f"unsigned page_{page:x}({args}) {{\nswitch (pc) {{", file=code)
            for pc in entries:
                print(f"case 0x{pc:x}: {{", *blocks[pc], "}", sep="\n", file=code)
            print("default: *unknown_pc = pc; return pc;\n}\n}", file=code)
    (page_dir / "pages.list").write_text("".join(f"page_{p:x}\n" for p in pages))
    with (out / "constructor.inc").open("w") as code:
        for page in pages:
            print(f"unsigned page_{page:x}({args});", file=code)
        print(f"static unsigned constructor_block({args}) {{\nswitch (pc >> 13) {{", file=code)
        for page in pages:
            print(f"case 0x{page:x}: return page_{page:x}(pc, syscall_pc, unknown_pc);", file=code)
        print("default: *unknown_pc = pc; return pc;\n}\n}", file=code)
    with (out / "constructor_addresses.inc").open("w") as addresses:
        for pc in sorted(blocks):
            print(f"0x{pc:x}u,", file=addresses)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=argparse.FileType("rb"))
    with parser.parse_args().iso as image:
        disc = Disc(image)
        boot = next(line.split("=", 1)[1].strip() for line in
                    disc.lookup("SYSTEM.CNF").decode("ascii").splitlines() if line.startswith("BOOT2"))
        if boot != r"cdrom0:\SCUS_974.81;1":
            parser.error("Unexpected DVD boot path")
        elf = disc.lookup(boot.split(":", 1)[1])
        layer1_pvd, = struct.unpack_from("<I", disc.read(16, 2048), 80)
        if layer1_pvd <= 16 or disc.read(layer1_pvd, 2048)[:7] != b"\x01CD001\x01":
            parser.error("Missing second DVD volume")
        toc_sector, toc_length = disc.locate("GODOFWAR.TOC")
        disc_bytes = image.seek(0, 2)
        if disc.stride != 2048 or disc_bytes % 2048:
            parser.error("Expected a complete cooked DVD track")
        iop_sector, iop_length = disc.locate("IOPRP300.IMG")
    if hashlib.sha256(elf).hexdigest() != "fd403603be46dea70d130695820d28b3f31de6d7e48484a5f006398a605f7dd6":
        parser.error("Unexpected SCUS_974.81 boot ELF")
    out = ROOT / "build/gow2"
    out.mkdir(parents=True, exist_ok=True)
    (out / "disc_layout.h").write_text(
        f"#define DVD_SECTORS {disc_bytes // 2048}u\n"
        f"#define TOC_SECTOR {toc_sector}u\n#define TOC_SIZE {toc_length}u\n"
        f"#define DVD_LAYER1_BASE {layer1_pvd - 16}u\n"
        f"#define IOP_IMAGE_SECTOR {iop_sector}u\n#define IOP_IMAGE_SIZE {iop_length}u\n")
    phoff, = struct.unpack_from("<I", elf, 28)
    _, offset, base, _, size, _, _, _ = struct.unpack_from("<8I", elf, phoff)
    generate_constructor(elf, offset, base, out)
    (out / "load.bin").write_bytes(elf[offset:offset + size])
    with (out / "blocks.inc").open("w") as code:
        for name, start, end, calls, exits in [
            ("create_sema", 0x2cf920, 0x2cf930, {}, ()),
            ("init_semas", 0x2d4e00, 0x2d4e60, {0x2cf920: "create_sema"}, ()),
            ("set_handler", 0x2d4ff8, 0x2d5008, {}, ()),
            ("search_handler", 0x2d4ea0, 0x2d4ee0, {}, ()),
            ("search_wrapper", 0x2d4ee0, 0x2d4ef0, {}, ()),
            ("install_handlers", 0x2d4ef8, 0x2d4ff4,
             {0x2d4ff8: "set_handler", 0x2d4ee0: "search_wrapper"}, ()),
            ("timer_set_handler", 0x2d5248, 0x2d5258, {}, ()),
            ("copy_wrapper", 0x2d5258, 0x2d5268, {}, ()),
            ("copy_handler", 0x2d5268, 0x2d52a0, {}, ()),
            ("lookup_wrapper", 0x2d52a0, 0x2d52b0, {}, ()),
            ("flush_cache", 0x2cfba0, 0x2cfbb0, {}, ()),
            ("timer_init", 0x2d52b0, 0x2d5384,
             {0x2d5248: "timer_set_handler", 0x2d5258: "copy_wrapper",
              0x2d52a0: "lookup_wrapper", 0x2cfba0: "flush_cache"}, ()),
            ("clear_pool", 0x2c6c74, 0x2c6d2c, {}, ()),
            ("small_pool", 0x2d5f60, 0x2d5fac, {}, ()),
            ("add_irq", 0x2cf610, 0x2cf620, {}, ()),
            ("timer2_init", 0x2d5428, 0x2d54f8,
             {0x2c6c74: "clear_pool", 0x2d5f60: "small_pool", 0x2cf610: "add_irq"},
             (0x2d555c, 0x2d4d98)),
            ("irq_disable", 0x2d4d98, 0x2d4de8, {}, ()),
            ("irq_restore", 0x2d4de8, 0x2d4e00, {}, ()),
            ("enable_intc", 0x2cf660, 0x2cf670, {}, ()),
            ("enable_irq", 0x2d0300, 0x2d0368,
             {0x2d4d98: "irq_disable", 0x2cf660: "enable_intc", 0x2d4de8: "irq_restore"}, ()),
            ("timer_write", 0x2d5388, 0x2d53f0, {}, ()),
            ("timer_count", 0x2d53f8, 0x2d5408, {0x2d5388: "timer_write"}, ()),
            ("timer_mode_write", 0x2d5408, 0x2d5418, {0x2d5388: "timer_write"}, ()),
            ("timer_compare_write", 0x2d5418, 0x2d5428, {0x2d5388: "timer_write"}, ()),
            ("program_timer2", 0x2d54f8, 0x2d557c,
             {0x2d53f8: "timer_count", 0x2d5408: "timer_mode_write",
              0x2d5418: "timer_compare_write", 0x2d0300: "enable_irq", 0x2d4de8: "irq_restore"}, ()),
            ("after_timer2", 0x2d5030, 0x2d5038, {}, (0x2d5588,)),
            ("check_timer", 0x2d5588, 0x2d55d0,
             {0x2d4d98: "irq_disable", 0x2d4de8: "irq_restore"}, (0x2d5608, 0x2d55d0)),
            ("check_timer_return", 0x2d5608, 0x2d5618, {}, ()),
            ("call_worker", 0x2d5038, 0x2d5040, {}, (0x2d0510,)),
            ("create_thread", 0x2cf720, 0x2cf730, {}, ()),
            ("delete_sema", 0x2cf930, 0x2cf940, {}, ()),
            ("prepare_worker", 0x2d0510, 0x2d05cc,
             {0x2cf920: "create_sema", 0x2cf720: "create_thread", 0x2cf930: "delete_sema"},
             (0x2d05e4, 0x2d0768)),
            ("check_ie", 0x2d0288, 0x2d0298, {}, ()),
            ("refer_thread", 0x2cf820, 0x2cf830, {}, ()),
            ("start_worker", 0x2d0768, 0x2d08c8,
             {0x2d0288: "check_ie", 0x2d4d98: "irq_disable", 0x2cf820: "refer_thread",
              0x2d4de8: "irq_restore"}, (0x2cf740, 0x2d08c8)),
            ("start_thread", 0x2cf740, 0x2cf750, {}, ()),
            ("start_return", 0x2cf748, 0x2cf750, {}, ()),
            ("worker_entry", 0x2d0438, 0x2d0480, {}, (0x2cf960,)),
            ("wait_sema", 0x2cf960, 0x2cf970, {}, ()),
            ("start_epilogue", 0x2d08c8, 0x2d08e0, {}, ()),
            ("get_thread_id", 0x2cf810, 0x2cf820, {}, ()),
            ("change_priority", 0x2cf7b0, 0x2cf7c0, {}, ()),
            ("priority_return", 0x2cf7b8, 0x2cf7c0, {}, ()),
            ("worker_init_epilogue", 0x2d05e0, 0x2d05fc, {}, ()),
            ("worker_init_return", 0x2d05cc, 0x2d05fc,
             {0x2cf810: "get_thread_id", 0x2cf7b0: "change_priority"}, ()),
            ("after_worker", 0x2d5040, 0x2d5048, {}, (0x2d5130,)),
            ("get_osd", 0x2cf9d0, 0x2cf9e0, {}, ()),
            ("set_osd", 0x2cf9c0, 0x2cf9d0, {}, ()),
            ("test_osd", 0x2d50c8, 0x2d5130, {0x2cf9d0: "get_osd", 0x2cf9c0: "set_osd"}, ()),
            ("osd_init", 0x2d5130, 0x2d5168, {0x2d50c8: "test_osd"}, (0x2d51c4, 0x2d5060)),
            ("osd_return", 0x2d51c4, 0x2d51dc, {}, ()),
            ("after_osd", 0x2d5048, 0x2d5050, {}, (0x2d64d8,)),
            ("late_copy", 0x2d6470, 0x2d6480, {}, ()),
            ("late_copy_handler", 0x2d6480, 0x2d64b8, {}, ()),
            ("late_lookup", 0x2d64b8, 0x2d64c8, {}, ()),
            ("late_set_handler", 0x2d64c8, 0x2d64d8, {}, ()),
            ("late_init", 0x2d64d8, 0x2d659c,
             {0x2d64c8: "late_set_handler", 0x2d6470: "late_copy",
              0x2d64b8: "late_lookup", 0x2cfba0: "flush_cache"}, ()),
            ("clear_startup_area", 0x2d6230, 0x2d6254, {0x2c6c74: "clear_pool"}, ()),
            ("finish_kernel_init", 0x2d5050, 0x2d505c, {0x2d6230: "clear_startup_area"}, ()),
            ("start_game_init", 0x1001a0, 0x1001b0, {0x2cfba0: "flush_cache"}, (0x146318,)),
            ("heap_slots", 0x14ab58, 0x14ab7c, {}, ()),
            ("heap_name_entry", 0x2c7570, 0x2c758c, {}, (0x2c758c, 0x2c76e8)),
            ("heap_name_bytes", 0x2c76e8, 0x2c7738, {}, ()),
            ("heap_prepare", 0x14ab80, 0x14abb8, {}, (0x2c7570, 0x14abc0)),
            ("heap_finish", 0x14abb8, 0x14aca0, {}, ()),
            ("current_heap", 0x14b6b0, 0x14b6e0, {}, ()),
            ("game_heap_entry", 0x146318, 0x14637c, {0x14ab58: "heap_slots"}, (0x14ab80,)),
            ("game_heap_return", 0x14637c, 0x1463ac, {0x14b6b0: "current_heap"}, ()),
            ("start_main", 0x1001b0, 0x1001c8, {}, (0x1463b8,)),
            ("main_entry", 0x1463b8, 0x1463d4, {}, (0x2bf810,)),
            ("constructor_list", 0x2bf760, 0x2bf7f4, {}, (0x2bf7fc,)),
            ("constructor_once", 0x2bf810, 0x2bf830, {0x2bf760: "constructor_list"}, ()),
            ("constructor_next", 0x2bf7f4, 0x2bf7fc, {}, (0x2bf7e8, 0x2bf7fc)),
            ("constructor_call", 0x2bf7e8, 0x2bf7f4, {}, ()),
            ("register_frame", 0x2c2ff8, 0x2c3020, {}, ()),
            ("frame_constructor", 0x2d76f8, 0x2d770c, {0x2c2ff8: "register_frame"}, ()),
            ("global_constructor", 0x2a7728, 0x2a773c, {}, (0x278100,)),
            ("base_object", 0x277820, 0x277834, {}, ()),
            ("first_object", 0x277838, 0x27786c, {0x277820: "base_object"}, ()),
            ("return_object", 0x27f640, 0x27f648, {}, ()),
            ("array_element", 0x277870, 0x2778a4, {}, ()),
            ("object_descriptor", 0x14bbb0, 0x14bc10, {}, ()),
            ("init_vtable", 0x2778a8, 0x2778bc, {}, ()),
            ("hash_name", 0x181428, 0x18147c, {}, ()),
            ("register_descriptor", 0x1819e8, 0x181a50, {}, ()),
            ("init_game_timers", 0x146058, 0x1460a4, {}, ()),
            ("start_vif0_dma", 0x18ae28, 0x18ae88, {}, (0x18ae88,)),
            ("global_init", 0x278100, 0x2786c8,
             {0x277838: "first_object", 0x27f640: "return_object", 0x277870: "array_element",
              0x14bbb0: "object_descriptor", 0x2778a8: "init_vtable", 0x181428: "hash_name",
              0x1819e8: "register_descriptor", 0x146058: "init_game_timers"},
             (0x27a7ac, 0x27a118, 0x14bc20)),
            ("next_timer", 0x2d5028, 0x2d5030, {}, (0x2d5428,)),
            ("after_search", 0x2d5020, 0x2d5028, {}, (0x2d52b0,)),
            ("init", 0x2d5008, 0x2d5020, {0x2d4e00: "init_semas"}, (0x2d4ef8,)),
            ("entry", 0x100008, 0x1001a0, {}, (0x2d5008,)),
        ]:
            print(f"static unsigned {name}(void) {{", file=code)
            emit_block(elf, offset, base, start, end, code, calls=calls, exits=exits,
                       indirect_exits=(0x2bf7ec,) if name in ("constructor_list", "constructor_call") else ())
            print("}", file=code)
        print("static unsigned late_lookup_handler(void) {", file=code)
        emit_block(elf, offset + 0x2dda60 - base, 0x80075000,
                   0x80075000, 0x80075038, code)
        print("}", file=code)
        # This leaf runs from the copy in EE RAM. Decode it at its execution PC.
        print("static unsigned lookup_handler(void) {", file=code)
        emit_block(elf, offset + 0x2dd290 - base, 0x80076000,
                   0x80076000, 0x80076038, code)
        print("}", file=code)


if __name__ == "__main__":
    main()
