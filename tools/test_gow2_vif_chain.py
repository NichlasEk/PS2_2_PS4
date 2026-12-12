"""Check the title-specific VIF1 walk limits without loading game data."""
from pathlib import Path
import subprocess
import tempfile

from gow2_opt_runtime import optimize_ps2_memory


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as tmp:
        cpp = Path(tmp) / "memory.cpp"
        optimize_ps2_memory(root / "build/game-ps4/gen/GradiusPs2Memory.cpp", cpp)
        text = cpp.read_text()
        start = text.index("const int kMaxChainTags")
        end = text.index(";", start) + 1
        walk = text.index("while (tagsProcessed < kMaxChainTags", end)
        brace = text.index("{", walk)
        # Reuse the generated condition. Model one DMA tag at a time,
        # including a valid END and a cycle with no END.
        source = """
#include <cstddef>
constexpr size_t PS2_RAM_SIZE = 32u << 20;
constexpr int walk(unsigned channelBase, int endTag, size_t bytes) {
    struct Buffer {
        size_t used = 0;
        constexpr size_t size() const { return used; }
    } chainBuf;
    int tagsProcessed = 0;
""" + text[start:end] + "\n" + text[walk:brace] + """
    {
        chainBuf.used += bytes;
        if (++tagsProcessed == endTag) break;
    }
    return tagsProcessed;
}
static_assert(walk(0x10009000, 4522, 800) == 4522);
static_assert(walk(0x10009000, 4096, 800) == 4096);
static_assert(walk(0x10009000, 0, 0) == 16384);
static_assert(walk(0x10009000, 0, 4096) == 8192);
static_assert(walk(0x10008000, 4522, 800) == 4096);
static_assert(walk(0x1000a000, 4522, 800) == 4096);
"""
        subprocess.run(["clang++", "-std=c++20", "-fsyntax-only", "-x", "c++", "-"],
                       input=source, text=True, check=True)
    print("VIF1 extended chain and guard limits passed")


if __name__ == "__main__":
    main()
