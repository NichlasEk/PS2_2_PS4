#!/usr/bin/env python3
"""Run Gradius V EE + VU1 static recompilation from a verified SLUS_207.12 ELF (works in WASI python.wasm)."""
import hashlib
from pathlib import Path
import re
import runpy
import struct
import sys

WORK = Path(sys.argv[1] if len(sys.argv) > 1 else "/work")
TOOLS = WORK / "tools"
sys.path.insert(0, str(TOOLS))

import startup
import dispatch

ELF_SHA = "3ac1210c3679c95b459bd49ee8b837517b474ad2521594137a7e831dc4d75bcb"
IMG_SHA = "c241cef150ba6f4cbe9a32bd4d3f4f67d23121968dc8c96b2b92b96dd067630b"


def run():
    elf = (WORK / "slus_207_12.elf").read_bytes()
    actual_elf = hashlib.sha256(elf).hexdigest()
    if actual_elf != ELF_SHA:
        raise ValueError(f"Unsupported SLUS_207.12 SHA-256: {actual_elf}")

    entry, phoff = struct.unpack_from("<II", elf, 24)
    stride, count = struct.unpack_from("<HH", elf, 42)
    segments = [struct.unpack_from("<8I", elf, phoff + i * stride) for i in range(count)]
    _, offset, base, _, size, _, _, _ = next(seg for seg in segments if seg[0] == 1)
    if entry < base or entry >= base + size:
        raise ValueError("Entry point outside load segment")

    out = WORK / "out"
    out.mkdir(parents=True, exist_ok=True)

    # 1. Startup & kernel helper .inc files + kernel-image.bin
    lines, labels, pc = {}, set(), entry
    while pc < base + size:
        word, = struct.unpack_from("<I", elf, offset + pc - base)
        op = word >> 26
        if op in (2, 4):
            delay, = struct.unpack_from("<I", elf, offset + pc + 4 - base)
            if delay:
                raise ValueError(f"Expected nop delay slot at {pc+4:#x}")
            if op == 4:
                target = pc + 4 + 4 * struct.unpack("<h", struct.pack("<H", word & 65535))[0]
                condition = f"if (r[{word >> 21 & 31}].low == r[{word >> 16 & 31}].low) "
            else:
                target = ((pc + 4) & 0xf0000000) | ((word & 0x3ffffff) << 2)
                condition = ""
            labels.add(target)
            lines[pc] = f"{condition}goto pc_{target:x};"
            pc += 8
        else:
            lines[pc] = startup.translate(word, pc)
            if word == 12:
                break
            pc += 4

    with (out / "startup.inc").open("w") as g:
        for address, line in lines.items():
            if address in labels:
                print(f"pc_{address:x}:", file=g)
            print("    " + line, file=g)

    with (out / "startup_heap.inc").open("w") as g:
        for address in range(pc + 4, pc + 4 + 128, 4):
            word, = struct.unpack_from("<I", elf, offset + address - base)
            print("    " + startup.translate(word, address), file=g)
            if word == 12:
                break

    kernel_img = elf[offset:offset + (0x486400 - base)]
    if hashlib.sha256(kernel_img).hexdigest() != IMG_SHA:
        raise ValueError("Unexpected kernel-image.bin SHA-256")
    (out / "kernel-image.bin").write_bytes(kernel_img)

    with (out / "startup_calls.inc").open("w") as g:
        startup.emit_kernel_calls(elf, offset, base, address + 4, g)
    for name, start, end in [("handler", 0x109eb0, 0x109ef0),
                             ("wrapper", 0x109ef0, 0x109f00),
                             ("caller", 0x109f84, 0x10a034)]:
        with (out / f"search_{name}.inc").open("w") as g:
            startup.emit_block(elf, offset, base, start, end, g,
                               calls={0x109ef0: "search_wrapper"}, syscall="search_syscall")
    for name, start, end, calls, exits in [
        ("call_timer2", 0x10a068, 0x10a070, {}, (0x10a6a0,)),
        ("timer2_entry", 0x10a6a0, 0x10a770,
         {0x1196a4: "guest_memset", 0x10b968: "init_small_pool", 0x100a50: "add_irq"},
         (0x109da0, 0x10a7d4)),
        ("irq_disable", 0x109da0, 0x109df4, {}, ()),
        ("irq_restore", 0x109df8, 0x109e10, {}, ()),
        ("intc_enable", 0x100aa0, 0x100ab0, {}, ()),
        ("enable_cause", 0x1018a8, 0x101910,
         {0x109da0: "irq_disable", 0x109df8: "irq_restore", 0x100aa0: "intc_enable"}, ()),
        ("timer2_program", 0x10a770, 0x10a7f4,
         {0x10a670: "timer2_count", 0x10a680: "timer2_mode", 0x10a690: "timer2_compare",
          0x1018a8: "enable_cause", 0x109df8: "irq_restore"}, ()),
        ("irq_enter", 0x10ac40, 0x10ac94, {}, (0x10ac94, 0x10ade4)),
        ("irq_no_alarm", 0x10ade4, 0x10aee0,
         {0x10a680: "timer2_mode", 0x10a9f0: "update_alarm"}, ()),
        ("update_alarm", 0x10a9f0, 0x10aa5c,
         {0x10a690: "timer2_compare", 0x10a680: "timer2_mode"}, (0x10ab68, 0x10aa5c)),
        ("call_worker_init", 0x10a078, 0x10a080, {}, (0x101b38,)),
        ("create_sema", 0x100d60, 0x100d70, {}, ()),
        ("delete_sema", 0x100d70, 0x100d80, {}, ()),
        ("create_thread", 0x100b60, 0x100b70, {}, ()),
        ("worker_init", 0x101b38, 0x101be0,
         {0x100d60: "create_sema", 0x100d70: "delete_sema", 0x100b60: "create_thread"},
         (0x101bf8, 0x100b80)),
        ("worker_return", 0x101bf8, 0x101c0c, {}, ()),
        ("resume_call", 0x10a070, 0x10a078, {}, (0x10a8e0,)),
        ("timer_running", 0x10a8e0, 0x10a928,
         {0x109da0: "irq_disable", 0x109df8: "irq_restore"}, (0x10a928, 0x10a960)),
        ("running_return", 0x10a960, 0x10a970, {}, ()),
        ("init_small_pool", 0x10b968, 0x10b9b4, {}, ()),
        ("add_irq", 0x100a50, 0x100a60, {}, ()),
        ("call_timer", 0x10a060, 0x10a068, {}, (0x10a528,)),
        ("timer_entry", 0x10a528, 0x10a5fc,
         {0x10a4c0: "set_handler", 0x10a4d0: "copy_wrapper", 0x100fe0: "flush_cache",
          0x10a518: "lookup_wrapper"}, ()),
        ("flush_cache", 0x100fe0, 0x100ff0, {}, ()),
        ("set_handler", 0x10a4c0, 0x10a4d0, {}, ()),
        ("copy_wrapper", 0x10a4d0, 0x10a4e0, {}, ()),
        ("copy_handler", 0x10a4e0, 0x10a518, {}, ()),
        ("lookup_wrapper", 0x10a518, 0x10a528, {}, ()),
    ]:
        with (out / f"{name}.inc").open("w") as g:
            sc = {"copy_wrapper": "copy_syscall", "lookup_wrapper": "lookup_syscall"}.get(name, "runtime_syscall")
            startup.emit_block(elf, offset, base, start, end, g, calls=calls, exits=exits, syscall=sc)

    # Decode the 56-byte lookup leaf at its guest execution address.
    with (out / "lookup_handler.inc").open("w") as g:
        startup.emit_block(elf, offset + 0x3e82a0 - base, 0x80076000, 0x80076000, 0x80076038, g)

    # 2. EE dispatch pages (57 run_page_*.c files + dispatch.inc)
    dispatch.generate(elf, offset, base, out, startup.statement)

    # 3. Reconstruct all 8 VU1 microprograms from kernel-image.bin via vu1-ranges.tsv
    vu1_dir = WORK / "vu1_caps"
    vu1_dir.mkdir(exist_ok=True)
    cap_paths = []
    for line in (WORK / "vu1-ranges.tsv").read_text().splitlines():
        if not line.strip():
            continue
        h_hex, span_str = line.split("\t")
        buf = bytearray()
        for span in span_str.split(","):
            off_s, len_s = span.split(":")
            off_i, len_i = int(off_s, 16), int(len_s, 16)
            buf.extend(kernel_img[off_i:off_i + len_i])
        code = bytes(buf).ljust(16384, b"\0")
        p = vu1_dir / f"vu1_{h_hex}.vu1"
        p.write_bytes(code)
        cap_paths.append(str(p))

    # Generate GradiusVu1Unity.cpp using vu_native.py (no profile needed: all 8 VU1 programs are whole-program compiled)
    vu_out = out / "GradiusVu1Unity.cpp"
    sys.argv = [
        "vu_native.py",
        str(WORK / "vu/GradiusVu1Core.cpp"),
        str(WORK / "vu"),
        str(vu_out),
        "--recomp-kernel-image", str(out / "kernel-image.bin"),
        *[arg for cp in cap_paths for arg in ("--recomp-capture", cp)],
    ]
    runpy.run_path(str(TOOLS / "vu_native.py"), run_name="__main__")
    # Rewrite absolute #include paths to relative includes for WASM Clang
    vu_src = vu_out.read_text()
    vu_src = re.sub(r'#include ".*?(ps2_vu1_(?:upper|lower)\.cpp)"', r'#include "\1"', vu_src)
    vu_out.write_text(vu_src)
    print("Translation complete!", flush=True)


if __name__ == "__main__":
    run()
