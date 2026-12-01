# PS2_2_PS4 — Gradius V Native PS4 Port (Static Recompilation)

<p align="center">
  <img src="assets/ps4/icon0.png" alt="Gradius V PS4 Icon" width="220">
</p>

**PS2_2_PS4** is an open-source static recompilation of **Gradius V (PS2, NTSC-U `SLUS-20712`)** running natively on **PlayStation 4 (OpenOrbis / GoldHEN)** — featuring AOT-recompiled R5900 EE code, SSE4.1 whole-microprogram VU1 recompilation, a custom GCN compute PS2 GS rasterizer, an in-game **`L3 + R3` Cheat Menu**, and a zero-copyright **EutherPort** browser-compiled PS4 installer.

> **Legal Notice:** This repository and the public EutherPort installer `.pkg` contain **zero copyrighted Sony or Konami code, assets, or binaries**. You must supply your own legally owned **Gradius V (NTSC-U `SLUS-20712`)** disc image (`.iso` or raw `.bin`). All game-derived translation, compilation, and packaging happens locally on your own computer and PS4.

---

## Screenshots

| In-Game `L3 + R3` Cheat Menu | EutherPort PS4 Installer (`EPRT20712`) |
| :---: | :---: |
| ![Gradius V PS4 Cheat Menu](docs/screenshots/cheat_menu.png) | ![EutherPort Gradius V PS4 Installer](docs/screenshots/eutherport_ps4.png) |

---

## Installation on PS4 (via EutherPort Installer)

No SDK, compiler, or command-line tools are required on your PC — everything runs directly in **Firefox** or **Chrome** on the same local network as your PS4.

### Requirements
- A jailbroken PS4 running **GoldHEN** (with Package Installer).
- A PC on the same LAN with **Firefox** or **Chrome** (4+ GB RAM recommended; worker concurrency adapts automatically to your CPU and RAM).
- Your own legal **Gradius V (NTSC-U `SLUS-20712`)** disc dump:
  - Supports both cooked **ISO** (`2048 B/sector`) and raw Mode 2 **BIN** (`2352 B/sector`).
  - Verified boot ELF `SLUS_207.12` SHA-256: `3ac1210c3679c95b459bd49ee8b837517b474ad2521594137a7e831dc4d75bcb`.

### Step-by-Step
1. Download **`IV0000-EPRT20712_00-GRADIUSINSTALL01.pkg`** (~37 MB) from the [GitHub Releases](https://github.com/NichlasEk/PS2_2_PS4/releases) page.
2. Install it on your PS4 via **GoldHEN → Package Installer** and launch **EutherPort Gradius V Installer** (`EPRT20712`).
3. On your PC, open the address shown on the TV (`http://eutherport.local` or `http://<PS4_IP>:8080`, or scan the on-screen QR code). You can switch between **EN / SV** in the top-right corner.
4. Drag & drop your **`GRADIUS_V.iso`** (or `.bin`) onto the page:
   - The browser verifies `SLUS_207.12`, translates the EE MIPS code and all 8 VU1 microprograms locally in WebAssembly (`python.wasm`), compiles all 59 units in parallel Web Workers (`wasm-clang`, cached in IndexedDB for instant resume), links `eboot.bin` (`lld` + `create-fself.wasm`), and streams the finished files to your PS4.
   - Your PS4 saves the disc image to `/data/gradius-v/GRADIUS_V.iso` and assembles the verified final game package at `/data/pkg/EutherPort-GradiusV-SLUS20712.pkg`.
5. When the screen shows **DONE**, open **GoldHEN → Package Installer** on your PS4 and install **`EutherPort-GradiusV-SLUS20712.pkg`** (`GRDV00005`).
6. Launch **Gradius V** from your PS4 Home Screen!

---

## In-Game Cheat Menu (`L3 + R3`)

Press **`L3 + R3`** at any time during the main menu or gameplay to open the native PS4 GPU cheat overlay:

| Option | Effect |
| --- | --- |
| **NO HITS / GOD** | Complete invincibility — ignores all enemy, bullet, and terrain hits |
| **INF LIVES** | Infinite lives and infinite credits |
| **CLOSE MENU** | Closes the overlay and resumes normal pad input |

**Controls while menu is open:**
- **D-Pad Up / Down:** Move cursor
- **Cross (✕) / D-Pad Left / Right:** Toggle selected cheat
- **Circle (○)** or **`L3 + R3`:** Close menu (game controls are masked while the overlay is open)

---

## Technical Highlights

- **Static R5900 EE Recompilation (`tools/startup.py`, `tools/dispatch.py`):** Translates Gradius V's EE code into 57 C pages with 2 KiB sub-functions, intra-page `goto` block chaining, inlined PS2 FPU fast paths, and SSE4.1-vectorized VU0 arithmetic.
- **SSE4.1 Whole-Microprogram VU1 Recompiler (`tools/vu1_recomp.py`, `tools/vu_native.py`):** Reconstructs all 8 active VU1 microprograms (including boss and Stage 2 programs) from `SLUS_207.12` via [eutherport/vu1-ranges.tsv](eutherport/vu1-ranges.tsv) and compiles them into native x86-64 SSE4.1 with cycle-accurate pipeline hazard tracking.
- **Native PS4 GCN Compute GS Rasterizer (`src/ps4/gs_gnm_backend.cpp`, `src/ps4/gs_replay/gs_raster_cs.c`):** Tile-binned 8×8 compute rasterizer + CT32 scanout running asynchronously on the PS4 GPU with multi-core EE / VIF1 / GS pipelining (50–60 FPS on real PS4 hardware).
- **Zero-Copyright EutherPort Distribution (`eutherport/`):** Powered by `OrbisRecompProvisioner`, WASI CPython, `binji/wasm-clang`, `lld`, and OpenOrbis `create-fself.wasm`, with hardware AES-NI PKG assembly on PS4.

---

## Building from Source (Developers)

### Prerequisites
- Linux host with **OpenOrbis PS4 Toolchain** (`OO_PS4_TOOLCHAIN`), `clang`, `ld.lld`, `cmake`, `ninja`, `python3` (with `Pillow` and `cryptography`), `node`, `npm`, `go`, and `tools/fetch_external.sh` run to populate `external/`.

### Native PS4 Game Build
```bash
python3 tools/startup.py --kernel /path/to/GRADIUS_V.iso
bash tools/build_game_ps4.sh /path/to/GRADIUS_V.iso
bash tools/package_game_ps4.sh
```
Output: `build/game-ps4/IV0000-GRDV00005_00-GRADIUSVPS4PORT0.pkg`

### EutherPort Public Installer Build
See [eutherport/README.md](eutherport/README.md) for the reproducible WASM reference + `build_installer.py` pipeline producing `build/eutherport-installer/IV0000-EPRT20712_00-GRADIUSINSTALL01.pkg`.

### Linux Native Build & Tests
```bash
bash tools/test_kernel.sh /path/to/GRADIUS_V.iso
GRADIUS_WINDOW=1 build/runtime/gradius_kernel build/kernel-image.bin /path/to/GRADIUS_V.iso
```

---

## Companion Projects & Credits
- **[PS1_2_PS4](https://github.com/NichlasEk/PS1_2_PS4)** — Little Ralph & Worms Armageddon PS4 ports
- Built with **OpenOrbis PS4 Toolchain**, **PS2Recomp**, **OrbisRecompProvisioner (EutherPort)**, **libmpeg2**, **binji/wasm-clang**, and **vmware-labs/webassembly-language-runtimes**.
