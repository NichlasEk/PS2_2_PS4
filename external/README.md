# External PS2 development tools

From the repository root, run `bash tools/fetch_external.sh` to populate this directory. The script pins each checkout by commit and verifies the revision on subsequent runs. Git ignores the two upstream directories. Build products and material derived from the local game disc go under `build/`.

| Checkout | Role in the Gradius V port |
| --- | --- |
| [EERecomp](https://github.com/danny199012/PS2-Recomp-Tool/tree/71aaba36d61201c3b023f74333d2e0eaa469ffb1) | Analyze R5900 code and discover candidate functions and jump tables. |
| [PS2Recomp](https://github.com/ran-j/PS2Recomp/tree/ccc1655f4fe015b1615eb1a5d63e15acf6d69561) | Exercise the upstream EE kernel syscall dispatcher with the translated startup code on x86-64 Linux. |

Use Python 3.11+, Git, CMake, Ninja and C/C++ compilers. Building PS2Recomp's desktop runtime also fetches raylib and requires its desktop OpenGL/X11 development dependencies.

```sh
python3 tools/map_functions.py /path/to/GRADIUS_V.iso
bash tools/test_kernel.sh /path/to/GRADIUS_V.iso
```

The first command writes `build/ee-map/functions.csv`. The second builds a Linux probe linked to the upstream runtime. Both read the boot ELF from the local disc and verify its SHA-256. The OpenOrbis entry probe documented in the project README can be built independently.
