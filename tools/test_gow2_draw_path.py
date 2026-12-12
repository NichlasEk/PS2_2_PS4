"""Check Linux draw routing after building the Wayland frontend."""
from pathlib import Path
import subprocess
import tempfile


def main():
    source = Path('build/gow2/linux/gs_frontend.cpp').read_text()
    backend = Path('src/native/parallel_gs.cpp').read_text()
    assert 'void Submit(const GSPrimitiveBatch &) override {}' in backend
    start = source.index('    if (drawing && m_backend)', source.index('void GS::vertexKick'))
    end = source.index('    switch (m_prim.type)', start)
    # Model the existing display-copy logic as a visible sprite callback.
    # Any path that bypasses it for sprites must fail.
    code = r"""
#include <cstdio>
#include <memory>
struct GSPrimitiveBatch {};
struct Backend {
    int submits{};
    virtual ~Backend() = default;
    virtual void Submit(const GSPrimitiveBatch &) { ++submits; }
};
struct GradiusGifBackend : Backend {
    void Submit(const GSPrimitiveBatch &) override {}
};
struct Frontend {
    static constexpr int GS_PRIM_SPRITE = 6;
    struct { int type, ctxt; } m_prim;
    struct { struct { int fbp; } frame; } m_ctx[2];
    bool m_hasPreferredDisplaySource;
    int m_preferredDisplayDestFbp = 12;
    std::unique_ptr<Backend> m_backend;
    int draws{}, builds{}, sprites{};
    GSPrimitiveBatch buildDrawBatch(int) { ++builds; return {}; }
    void updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &) {
        if (m_ctx[m_prim.ctxt].frame.fbp == m_preferredDisplayDestFbp)
            m_hasPreferredDisplaySource = false;
        if (m_prim.type == GS_PRIM_SPRITE) ++sprites;
    }
    void recordDrawDebugEventUnlocked(int) { ++draws; }
    void kick(bool drawing, int needed) {
""" + source[start:end] + r"""
    }
};
int main(){
    for (int i = 0; i < 128; ++i) {
        Frontend f{};
        const bool vulkan = i & 1, drawing = i & 2, preferred = i & 4;
        const int ctxt = (i >> 3) & 1, type = i >> 4;
        if (vulkan) f.m_backend = std::make_unique<GradiusGifBackend>();
        else f.m_backend = std::make_unique<Backend>();
        f.m_prim = {type, ctxt};
        f.m_ctx[0].frame.fbp = 12;
        f.m_ctx[1].frame.fbp = 48;
        f.m_hasPreferredDisplaySource = preferred;
        f.kick(drawing, 2);
        if (f.draws != drawing || f.sprites != (drawing && type == 6) ||
            f.builds != (drawing && (!vulkan || type == 6)) ||
            f.m_backend->submits != (drawing && !vulkan) ||
            f.m_hasPreferredDisplaySource != (preferred && (!drawing || ctxt))) return 1;
    }
    std::puts("128 draw routing cases passed");
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'draw'
        subprocess.run(['c++', '-std=c++20', '-x', 'c++', '-', '-o', exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
