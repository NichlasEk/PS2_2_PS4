## Gradius V · external tools on Linux

Using the US boot ELF identified in the README, EERecomp's command-line tools built with CMake, Ninja and the GUI targets disabled. The following commands ran from the local build directory:

```sh
ee-tools/tools/ee-analyze/ee-analyze gradius-v.elf --csv ee-functions.csv
ee-tools/tools/ee-recomp/ee-recomp gradius-v.elf --out ee-game.cpp
```

The analyzer reported 14,991 candidate functions (one entry point, 7,955 call targets and 7,035 prologue matches), 151 jump tables and 4,939 unresolved indirect sites. Code generation produced 63,900,034 bytes of C++ with 834 explicit unimplemented-instruction calls. These are static counts, including sites that might never execute. The full generated translation unit was not built or run. The local ELF and derived outputs stay under the ignored build directory. [EERecomp revision tested](https://github.com/danny199012/PS2-Recomp-Tool/tree/71aaba36d61201c3b023f74333d2e0eaa469ffb1)

The generated entry function calls the syscall handler at guest PC 0x001001c8 and copies v0 to sp immediately afterward. EERecomp's SetupThread handler writes the computed stack to sp and returns zero in v0. That combination would clear the stack pointer on return. [EERecomp kernel implementation](https://github.com/danny199012/PS2-Recomp-Tool/blob/71aaba36d61201c3b023f74333d2e0eaa469ffb1/runtime/src/kernel.cpp#L992-L997)

PS2Recomp's handler returns the stack pointer in v0. For this ELF the observed stack base 0x01f00000 and size 0x00100000 take its explicit-stack branch, yielding 0x02000000. This is a source-level prediction. The next comparative test is to run the translated entry through SetupThread and SetupHeap and check the resulting registers against the existing startup probe. [PS2Recomp kernel implementation](https://github.com/ran-j/PS2Recomp/blob/ccc1655f4fe015b1615eb1a5d63e15acf6d69561/ps2xRuntime/src/lib/Kernel/Syscalls/System.cpp#L471-L545)
