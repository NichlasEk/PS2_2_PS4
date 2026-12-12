#!/usr/bin/env bash
set -euo pipefail
out=${1:?pass output directory}
mkdir -p "$out/include"
clang -x c -target amdgcn-- -mcpu=bonaire -O3 -fno-math-errno -fno-trapping-math -emit-llvm -S \
    src/ps4/gs_replay/gs_raster_cs.c -o "$out/gs_raster.ll"
python3 - "$out/gs_raster.ll" "$out/gs_raster_cs.ll" <<'PYIR'
import re, sys
from pathlib import Path
ir = Path(sys.argv[1]).read_text()
def fix_sig(m):
    args = [a.strip() for a in m.group(1).split(",")]
    new_args = [re.sub(r"^(<4 x i32>|i32)\s+", r"\1 inreg ", a) if i < len(args) - 2 else a for i, a in enumerate(args)]
    return "define amdgpu_cs void @cs_main(" + ", ".join(new_args) + ")"
ir = re.sub(r"define\s+\w+\s+void\s+@cs_main\(([^)]*)\)", fix_sig, ir)
Path(sys.argv[2]).write_text(ir)
PYIR
llc -mtriple=amdgcn-- -mcpu=bonaire -O3 "$out/gs_raster_cs.ll" -o "$out/gs_raster.s"
llc -mtriple=amdgcn-- -mcpu=bonaire -O3 -filetype=obj "$out/gs_raster_cs.ll" -o "$out/gs_raster.o"
llvm-objcopy -O binary --only-section=.text "$out/gs_raster.o" "$out/gs_raster.bin"
python3 - "$out/gs_raster.bin" "$out/gs_raster.s" "$out/include/gs_raster_bin.inc" <<'PYBIN'
import re, sys
from pathlib import Path
data = Path(sys.argv[1]).read_bytes()
asm = Path(sys.argv[2]).read_text()
vgpr_blocks = int(re.search(r"VGPRBlocks:\s*(\d+)", asm).group(1))
sgpr_blocks = int(re.search(r"SGPRBlocks:\s*(\d+)", asm).group(1))
scratch = int(re.search(r"ScratchSize:\s*(\d+)", asm).group(1))
assert scratch == 0, f"Unexpected GPU scratch size: {scratch}"
vals = ", ".join(f"0x{b:02x}" for b in data)
Path(sys.argv[3]).write_text(
    f"static constexpr uint32_t kGsRasterVgprBlocks = {vgpr_blocks}u;\n"
    f"static constexpr uint32_t kGsRasterSgprBlocks = {sgpr_blocks}u;\n"
    f"static const uint8_t kGsRasterCsBin[{len(data)}] = {{{vals}}};\n"
)
print(f"gs_raster_cs: {len(data)} bytes, VGPRBlocks={vgpr_blocks}, SGPRBlocks={sgpr_blocks}, Scratch={scratch}")
PYBIN
