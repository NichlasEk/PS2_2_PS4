#!/usr/bin/env python3
"""Collect header dependencies and clean linker inputs for the Gradius V WASM browser build."""
import json
import os
import pathlib
import shutil
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[3]
TOOLS = ROOT / "build/browser-compiler"
SDK = pathlib.Path(os.environ.get("OO_PS4_TOOLCHAIN", "/opt/openorbis/OpenOrbis/PS4Toolchain"))
HEADERS = next(TOOLS.glob("clang-*/lib/Headers"))
RT = ROOT / "external/PS2Recomp/ps2xRuntime"

GAME_INC = [
    ROOT / "src",
    ROOT / "build",
    ROOT / "build/dispatch",
]
RT_INC = [
    RT / "include",
    RT / "src/lib/vu",
    ROOT / "external/PS2Recomp/ps2xRecompiler/include",
    ROOT / "src/ps4/include",
]

BASE_DIRS = [
    ROOT / "src",
    RT / "include",
    RT / "src/lib/vu",
    ROOT / "external/PS2Recomp/ps2xRecompiler/include",
    ROOT / "src/ps4/include",
    SDK / "include/c++/v1",
    SDK / "include",
    HEADERS,
]


def dep_files(src, is_cxx, extra_inc, extra_defs):
    cmd = [
        "clang" if not is_cxx else "clang++",
        "--target=x86_64-pc-freebsd12-elf",
        "-nostdinc",
        *(["-nostdinc++", "-std=gnu++17"] if is_cxx else ["-std=c11"]),
        "-D__PS4__", "-D__ORBIS__", "-D_BSD_SOURCE", "-D_LIBCPP_HAS_NO_LOCALE",
        "-march=btver2", "-msse4.1",
        *extra_defs,
        *[f"-I{d}" for d in extra_inc],
        *(["-isystem", str(SDK / "include/c++/v1")] if is_cxx else []),
        "-isystem", str(SDK / "include"),
        "-resource-dir", str(HEADERS.parent),
        "-isystem", str(HEADERS),
        "-M", str(src),
    ]
    out = subprocess.check_output(cmd, text=True)
    return out.replace("\\\n", " ").split(": ", 1)[1].split()


def main():
    fmap = {}
    for src, is_cxx, inc, defs in [
        (ROOT / "build/dispatch/run_page_10.c", False, GAME_INC, ["-DPS2RECOMP_KERNEL"]),
        (ROOT / "src/startup_probe.c", False, GAME_INC, ["-DPS2RECOMP_KERNEL"]),
        (ROOT / "build/game-ps4/gen/GradiusVu1Unity.cpp", True, RT_INC, []),
    ]:
        for name in dep_files(src, is_cxx, inc, defs):
            f = pathlib.Path(name).resolve()
            if f.is_relative_to(ROOT / "build") and not f.is_relative_to(HEADERS):
                continue  # generated per-user files (run_page_*, startup*.inc, GradiusVu1Unity.cpp)
            for i, base in enumerate(BASE_DIRS):
                if f.is_relative_to(base):
                    fmap[f"inc{i}/" + f.relative_to(base).as_posix()] = str(f)
                    break

    # Also include src/startup_probe.c itself (it's 100% open-source, only its #included *.inc are game-derived!)
    fmap["inc0/startup_probe.c"] = str(ROOT / "src/startup_probe.c")
    fmap["inc0/dispatch_state.h"] = str(ROOT / "src/dispatch_state.h")
    fmap["inc2/ps2_vu1_upper.cpp"] = str(RT / "src/lib/vu/ps2_vu1_upper.cpp")
    fmap["inc2/ps2_vu1_lower.cpp"] = str(RT / "src/lib/vu/ps2_vu1_lower.cpp")
    fmap["inc2/GradiusVu1Core.cpp"] = str(ROOT / "build/game-ps4/gen/GradiusVu1Core.cpp")
    (TOOLS / "gradius-headers.json").write_text(json.dumps(fmap, indent=2, sort_keys=True))
    print(f"Collected {len(fmap)} public header/source files into {TOOLS / 'gradius-headers.json'}")

    # Collect clean runtime objects + SDK libs into TOOLS/link-inputs
    dest = TOOLS / "link-inputs"
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)

    objs = [pathlib.Path(l.strip()) for l in (ROOT / "build/game-ps4/objs.rsp").read_text().splitlines() if l.strip()]
    clean_objs = []
    private_objs = []
    for o in objs:
        name = o.name
        if name.startswith("run_page_") or name in ("startup_probe.o",) or "GradiusVu1Unity" in name:
            private_objs.append(name)
        else:
            shutil.copyfile(o, dest / name)
            subprocess.run(["llvm-strip", "--strip-debug", str(dest / name)], check=True)
            clean_objs.append(name)

    # Copy link_ps4.x, crt1.o, libmpeg2.a, and OpenOrbis stub .so libraries
    shutil.copyfile(ROOT / "build/game-ps4/link_ps4.x", dest / "link_ps4.x")
    shutil.copyfile(SDK / "lib/crt1.o", dest / "crt1.o")
    shutil.copyfile(ROOT / "build/movie-decoder/libmpeg2.a", dest / "libmpeg2.a")
    subprocess.run(["llvm-strip", "--strip-debug", str(dest / "libmpeg2.a")], check=True)

    sdk_lib_names = [
        "SceGnmDriver", "SceVideoOut", "ScePad",
        "SceAudioOut", "SceUserService",
        "c++", "c++abi", "c", "kernel",
    ]
    sdk_libs = []
    for name in sdk_lib_names:
        found = next((SDK / "lib" / f"lib{name}{ext}" for ext in (".so", ".a") if (SDK / "lib" / f"lib{name}{ext}").exists()), None)
        if not found:
            raise FileNotFoundError(f"Missing SDK library lib{name}")
        shutil.copyfile(found, dest / found.name)
        sdk_libs.append(found.name)

    link_args = [
        "-m", "elf_x86_64", "-pie", "-z", "now", "--gc-sections",
        "-T", "link_ps4.x", "--eh-frame-hdr",
        "crt1.o",
        *clean_objs,
        *private_objs,
        "libmpeg2.a",
        "--wrap=clock_gettime",
        "--wrap=_ZN9ps2_stubs18dispatchSifCommandEPhP10PS2RuntimejPKvm",
        "--wrap=_ZN10PS2Runtime25reserveAsyncCallbackStackEjj",
        *sdk_libs,
    ]
    (TOOLS / "link-args.json").write_text(json.dumps({
        "args": link_args,
        "clean_objs": clean_objs,
        "private_objs": private_objs,
        "sdk_libs": sdk_libs,
    }, indent=2))
    print(f"Staged {len(clean_objs)} clean runtime objs + {len(sdk_libs)} SDK libs; {len(private_objs)} browser-compiled objs")


if __name__ == "__main__":
    main()
