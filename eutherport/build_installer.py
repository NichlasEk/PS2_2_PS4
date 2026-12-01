#!/usr/bin/env python3
"""Build and package the clean EutherPort Gradius V PS4 Installer PKG (zero copyrighted game data)."""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import xml.etree.ElementTree as ET
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "build/browser-compiler"
OUT = ROOT / "build/eutherport-installer"
APP = OUT / "app"
BUILD_ASSETS = APP / "build"


def make_tar_gz(members: dict[str, Path], dest: Path):
    buf = io.BytesIO()
    dirs = set()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.GNU_FORMAT) as tf:
        for arcname, src in sorted(members.items()):
            for parent in reversed(Path(arcname).parents):
                if parent == Path(".") or parent in dirs:
                    continue
                ti = tarfile.TarInfo(parent.as_posix())
                ti.type = tarfile.DIRTYPE
                tf.addfile(ti)
                dirs.add(parent)
            tf.add(src, arcname=arcname, recursive=False)
    dest.write_bytes(gzip.compress(buf.getvalue(), compresslevel=5, mtime=0))


def gzip_file(src: Path, dest: Path):
    dest.write_bytes(gzip.compress(src.read_bytes(), compresslevel=5, mtime=0))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("provisioner", type=Path,
                    default=Path("/run/media/nichlas/Kingston1TB/EutherPort/PS4/OrbisRecompProvisioner"),
                    nargs="?")
    args = ap.parse_args()
    ep = args.provisioner.resolve(strict=True)
    sdk = Path(os.environ.get("OO_PS4_TOOLCHAIN", "/opt/openorbis/OpenOrbis/PS4Toolchain"))
    os.environ["OO_PS4_TOOLCHAIN"] = str(sdk)
    os.environ.setdefault("DOTNET_BUNDLE_EXTRACT_BASE_DIR", str(OUT / "dotnet-cache"))
    pkg_tool = sdk / "bin/linux/PkgTool.Core"

    # 1. Build PS4 installer eboot.bin via OrbisRecompProvisioner
    OUT.mkdir(parents=True, exist_ok=True)
    subprocess.run([
        "cmake", "-S", str(ROOT / "eutherport/installer"), "-B", str(OUT / "cmake-ps4"), "-G", "Ninja",
        f"-DEUTHERPORT_ROOT={ep}",
        f"-DCMAKE_TOOLCHAIN_FILE={ep}/cmake/OrbisToolchain.cmake",
        "-DCMAKE_BUILD_TYPE=Release",
    ], check=True)
    subprocess.run(["cmake", "--build", str(OUT / "cmake-ps4"), "--target", "gradius_installer", "-j8"], check=True)

    # Also build host binary for automated local recipe/HTTP verification
    subprocess.run([
        "cmake", "-S", str(ROOT / "eutherport/installer"), "-B", str(OUT / "cmake-host"), "-G", "Ninja",
        f"-DEUTHERPORT_ROOT={ep}", "-DCMAKE_BUILD_TYPE=Release",
    ], check=True)
    subprocess.run(["cmake", "--build", str(OUT / "cmake-host"), "--target", "gradius_installer", "-j8"], check=True)

    # 2. Stage app0 directory
    if APP.exists():
        shutil.rmtree(APP)
    (APP / "sce_sys/about").mkdir(parents=True)
    (APP / "sce_module").mkdir(parents=True)
    BUILD_ASSETS.mkdir(parents=True)

    # Copy eboot.bin + PRX modules built by orbis_add_eboot
    ps4_app = OUT / "cmake-ps4/app"
    shutil.copyfile(ps4_app / "eboot.bin", APP / "eboot.bin")
    for prx in ("libc.prx", "libSceFios2.prx"):
        src_prx = ps4_app / "sce_module" / prx
        if not src_prx.exists():
            src_prx = sdk / "samples/system/sce_module" / prx
        shutil.copyfile(src_prx, APP / "sce_module" / prx)
    shutil.copyfile(sdk / "samples/SDL2/sce_sys/about/right.sprx", APP / "sce_sys/about/right.sprx")

    # Icon0 + 192x192 BGRA cracktro artwork (our own generated Gradius V icon!)
    icon_src = ROOT / "assets/ps4/icon0.png"
    if not icon_src.exists():
        icon_src = ROOT / "build/game-ps4/app0/sce_sys/icon0.png"
    with Image.open(icon_src) as cover:
        cover.convert("RGB").resize((512, 512), Image.Resampling.LANCZOS).save(APP / "sce_sys/icon0.png")
        (APP / "gradius.bgra").write_bytes(
            cover.convert("RGBA").resize((192, 192), Image.Resampling.LANCZOS).tobytes("raw", "BGRA")
        )

    # Site + stripped game.recipe (0 bytes of eboot.bin / kernel-image.bin)
    shutil.copyfile(ROOT / "eutherport/installer/site.html", APP / "site.html")
    shutil.copyfile(TOOLS / "fixture/game.recipe", APP / "game.recipe")

    # 3. Stage clean browser toolchain assets into app/build/
    headers = {k: Path(v) for k, v in json.loads((TOOLS / "gradius-headers.json").read_text()).items()}
    make_tar_gz(headers, BUILD_ASSETS / "headers.tar.gz")

    link_meta = json.loads((TOOLS / "link-args.json").read_text())
    link_dir = TOOLS / "link-inputs"
    link_members = {p.name: p for p in link_dir.iterdir() if p.is_file()}
    # Hard safety check: zero game-derived objects in link.tar.gz!
    for name in link_members:
        if name.startswith("run_page_") or "startup_probe" in name or "GradiusVu1Unity" in name:
            raise ValueError(f"Private object leaked into link.tar.gz: {name}")
    make_tar_gz(link_members, BUILD_ASSETS / "link.tar.gz")

    vu_dir = ROOT / "external/PS2Recomp/ps2xRuntime/src/lib/vu"
    tools_members = {
        "translate.py": ROOT / "eutherport/browser/translate.py",
        "vu1-ranges.tsv": ROOT / "eutherport/vu1-ranges.tsv",
        "tools/startup.py": ROOT / "tools/startup.py",
        "tools/dispatch.py": ROOT / "tools/dispatch.py",
        "tools/inspect_disc.py": ROOT / "tools/inspect_disc.py",
        "tools/vu1_recomp.py": ROOT / "tools/vu1_recomp.py",
        "tools/vu_native.py": ROOT / "tools/vu_native.py",
        "vu/GradiusVu1Core.cpp": ROOT / "build/game-ps4/gen/GradiusVu1Core.cpp",
        "vu/ps2_vu1_detail.h": vu_dir / "ps2_vu1_detail.h",
        "vu/ps2_vu1_upper.cpp": vu_dir / "ps2_vu1_upper.cpp",
        "vu/ps2_vu1_lower.cpp": vu_dir / "ps2_vu1_lower.cpp",
    }
    make_tar_gz(tools_members, BUILD_ASSETS / "tools.tar.gz")

    (BUILD_ASSETS / "pipeline.json.gz").write_bytes(gzip.compress(
        json.dumps({"args": link_meta["args"], "sdk_libs": link_meta["sdk_libs"]}, separators=(",", ":")).encode(),
        compresslevel=5, mtime=0,
    ))

    for wasm_name in ("clang", "lld", "memfs", "python.wasm", "create-fself.wasm"):
        gzip_file(TOOLS / wasm_name, BUILD_ASSETS / (wasm_name + ".gz"))

    for js_name in ("shared.js", "fself.js", "translator.js"):
        shutil.copyfile(TOOLS / js_name, BUILD_ASSETS / js_name)
    shutil.copyfile(ROOT / "eutherport/installer/worker.js", BUILD_ASSETS / "worker.js")

    # Fresh objects.tsv & executable.tsv (hashes only, 0 bytes of game data)
    obj_lines = []
    for name in sorted(link_meta["private_objs"]):
        data = (TOOLS / "objects" / name).read_bytes()
        obj_lines.append(f"{name} {len(data)} {hashlib.sha256(data).hexdigest()}\n")
    (BUILD_ASSETS / "objects.tsv").write_text("".join(obj_lines))
    shutil.copyfile(TOOLS / "fixture/executable.tsv", BUILD_ASSETS / "executable.tsv")

    # 4. Build param.sfo, GP4, and PKG
    cid = "IV0000-EPRT20712_00-GRADIUSINSTALL01"
    sfo = "sce_sys/param.sfo"
    def run_app(*cmd):
        subprocess.run(cmd, cwd=APP, check=True)

    run_app(str(pkg_tool), "sfo_new", sfo)
    for key, val in dict(
        APP_TYPE=1, ATTRIBUTE=0, DOWNLOAD_DATA_SIZE=0, SYSTEM_VER=0,
        APP_VER="01.00", VERSION="01.00", CATEGORY="gd",
        CONTENT_ID=cid, TITLE_ID="EPRT20712", TITLE="EutherPort Gradius V Installer",
    ).items():
        is_int = isinstance(val, int)
        maxsz = 4 if is_int else dict(CONTENT_ID=48, TITLE_ID=12, TITLE=128, CATEGORY=4).get(key, 8)
        run_app(str(pkg_tool), "sfo_setentry", sfo, key,
                "--type", "Integer" if is_int else "Utf8",
                "--maxsize", str(maxsz), "--value", str(val))

    all_files = sorted(p.relative_to(APP).as_posix() for p in APP.rglob("*") if p.is_file())
    run_app(str(sdk / "bin/linux/create-gp4"), "-out", "installer.gp4",
            f"--content-id={cid}", "--files", " ".join(all_files))
    gp4 = APP / "installer.gp4"
    tree = ET.parse(gp4)
    rootdir = tree.getroot().find("rootdir")
    rootdir.clear()
    for fn in all_files:
        cur = rootdir
        for part in Path(fn).parts[:-1]:
            child = next((e for e in cur if e.get("targ_name") == part), None)
            if child is None:
                child = ET.SubElement(cur, "dir", targ_name=part)
            cur = child
    ET.indent(tree)
    tree.write(gp4, encoding="utf-8", xml_declaration=True)

    run_app(str(pkg_tool), "pkg_build", "installer.gp4", str(OUT))
    pkg = OUT / f"{cid}.pkg"
    subprocess.run([str(pkg_tool), "pkg_validate", str(pkg)], check=True)
    print(f"\nSUCCESS: Built & validated {pkg} ({pkg.stat().st_size / (1024*1024):.1f} MB)")


if __name__ == "__main__":
    main()
