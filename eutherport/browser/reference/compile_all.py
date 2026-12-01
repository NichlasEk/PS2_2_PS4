#!/usr/bin/env python3
"""Compile all 59 Gradius V game-derived translation units with WASM Clang 8."""
import concurrent.futures
import hashlib
import json
import os
import pathlib
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[3]
TOOLS = ROOT / "build/browser-compiler"
OBJS = TOOLS / "objects"
OBJS.mkdir(parents=True, exist_ok=True)


def run_one(job):
    mode, unit, out_name = job
    out_path = OBJS / out_name
    cmd = [
        "node",
        str(ROOT / "eutherport/browser/reference/compile_unit.cjs"),
        mode, unit, str(out_path),
    ]
    res = subprocess.run(cmd, cwd=TOOLS, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Failed {unit}:\n{res.stdout}\n{res.stderr}")
    data = out_path.read_bytes()
    return out_name, len(data), hashlib.sha256(data).hexdigest()


def main():
    link_meta = json.loads((TOOLS / "link-args.json").read_text())
    jobs = []
    for obj_name in link_meta["private_objs"]:
        if obj_name == "startup_probe.o":
            jobs.append(("startup", "startup_probe.c", obj_name))
        elif "GradiusVu1Unity" in obj_name:
            jobs.append(("vu1", "GradiusVu1Unity.cpp", obj_name))
        elif obj_name.startswith("run_page_"):
            jobs.append(("page", obj_name[:-2] + ".c", obj_name))
        else:
            raise ValueError(f"Unexpected private object: {obj_name}")

    workers = min(14, os.cpu_count() or 4)
    print(f"Compiling {len(jobs)} units with WASM Clang 8 across {workers} workers...", flush=True)
    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        for i, item in enumerate(ex.map(run_one, jobs), 1):
            results.append(item)
            if i % 10 == 0 or i == len(jobs):
                print(f"  [{i}/{len(jobs)}] {item[0]} ({item[1]} bytes)", flush=True)

    results.sort()
    lines = [f"{name} {size} {sha}\n" for name, size, sha in results]
    (TOOLS / "objects.tsv").write_text("".join(lines))
    print(f"Wrote {TOOLS / 'objects.tsv'} ({len(results)} objects)")


if __name__ == "__main__":
    main()
