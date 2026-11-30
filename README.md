# PS2_2_PS4

An experimental project exploring static recompilation of PlayStation 2 games for PlayStation 4 with OpenOrbis.

## Gradius V

The first target is the US release **SLUS-20712**. The local disc reports `VER = 1.02` and `VMODE = NTSC` in SYSTEM.CNF. Although named with an .iso extension, the inspected image stores 2352-byte raw Mode 2 sectors.

| Verified item | Value |
| --- | --- |
| Disc SHA-256 | `db419485ac3d5b02137d03321e61a7776c310993fcddd04b2164841fccb1171e` |
| Boot ELF | `SLUS_207.12`, 3,930,576 bytes |
| ELF SHA-256 | `3ac1210c3679c95b459bd49ee8b837517b474ad2521594137a7e831dc4d75bcb` |
| CPU / entry point | R5900 / `0x00100008` |
| First load segment | File offset `0x80`, guest address `0x00100000`, size `0x3bf780` |

Reproduce the identification with Python 3.11 or newer:

```sh
python3 tools/inspect_disc.py /path/to/GRADIUS_V.iso
```

### Run the startup probe

```sh
python3 tools/startup.py /path/to/GRADIUS_V.iso
bash tools/build_startup_ps4.sh /path/to/GRADIUS_V.iso
```

The first command verifies the ELF hash, translates the entry block into C under `build/`, compiles it and runs it on Linux. The second also produces `build/startup-ps4/app0/eboot.bin` with OpenOrbis.

Both the Linux executable and the PS4 executable running in shadPS4 reached the first kernel call at guest PC `0x001001c8` with syscall number `0x3c` (SetupThread). The probe seeds guest memory with a marker and verifies that startup cleared exactly 234,368 bytes beginning at `0x00486400`. It also checks the call arguments. The PS4 executable writes its result to `/data/gradius-v-startup.log`.

### External tools and kernel startup

We use EERecomp to map candidate functions and PS2Recomp to run the translated startup through the EE kernel calls on Linux. The pinned tool checkouts live locally under `external/`. [Tool descriptions and reproducible commands](external/README.md)

The Linux kernel probe reached `0x001001e8` after SetupThread and SetupHeap. The translated guest code set its stack pointer to `0x02000000`. The runtime configured the heap at `0x004bf780` with limit `0x01f00000`. The probe now follows that first nested call chain, creates two EE semaphores and verifies two guest syscall registrations in kernel memory. The game's translated search loop found both entries, derived the common table base and stored it in guest RAM. The next routine reads Timer 3's mode register through PS2Recomp. On a fresh runtime the guest copies two ELF regions into EE memory, calls the relocated lookup routine six times and registers all six returned addresses. The timer routine returns to `0x0010a068`. A separate run with the compare-interrupt enable bit set verifies the early return. Both timer paths now reach Timer 2 initialization. On Linux the guest links two record pools, registers and enables IRQ 11, and programs Timer 2. The Linux scheduler delivers the first compare interrupt to the translated handler at `0x0010ac40`. With an empty alarm list, the handler acknowledges the compare event and returns. The scheduler restores all 32 main-thread integer registers. The resumed guest then queries the timer, gets 1 and reaches `0x0010a078`. PCSX2 returns worker ID 2 for a priority-zero thread. With that priority supported, the Linux scheduler runs the worker to WaitSema and continues the main thread through constructors and SIF DMA setup. The EE requests an IOP reboot using the image on the disc. The Linux probe runs the CDVDFSV, LOADFILE and EESYNC module entry points from that image and verifies the first post-reboot CDVD RPC result. The game then requests LIBSD.IRX and IGFILEIO.IRX from the mounted disc. The Linux probe runs both entry points and verifies that the game can bind and call its file service (SID 0x12114).

### Run Gradius V startup on Linux

From the repository root, pass the disc image to the startup test. It builds the native executable and runs the game twice, once for each timer configuration.

```sh
bash tools/test_kernel.sh /path/to/GRADIUS_V.iso
```

For a single run after building, use the executable directly.

```sh
build/runtime/gradius_kernel build/kernel-image.bin /path/to/GRADIUS_V.iso
```

To play the opening movie in a Wayland window with sound, run the following from the same directory. Enter is the keyboard binding for Start and skips the movie to the title screen.

```sh
GRADIUS_WINDOW=1 build/runtime/gradius_kernel build/kernel-image.bin /path/to/GRADIUS_V.iso
```

In terminal mode, `EE stopped` gives the guest program counter and the reason execution ended. The following line reports GS writes, GIF copies and DMA starts.

The Linux runner configures the display, resets VU1 and sends its first GIF transfer. The game reads its font from the disc through its own IOP file service. The startup test compares all 18,661 returned bytes with FONT16.IGB in the supplied image, then continues into the button and message assets. To capture the displayed frame at the stopping point, set `GRADIUS_FRAME_PPM=build/display.ppm` when running the executable. The initial 640 × 448 capture after that transfer is black. The independent OpenOrbis probe still stops at the first syscall. The window and movie checks were performed on Linux. Physical PS4 execution remains untested.

### Vulkan graphics and native VU1 code on Linux

With a configured Linux build, fetch the pinned paraLLEl-GS renderer and train the VU compiler using the local disc. Start the game, enter Stage 1 and close the window normally to save the instruction counts.

```sh
tools/fetch_parallel_gs.sh
cmake -S external/PS2Recomp -B build/runtime \
    -DGRADIUS_PARALLEL_GS="$PWD/build/native/parallel-gs" -DGRADIUS_VU_NATIVE=record
cmake --build build/runtime --target gradius_kernel -j4
GRADIUS_WINDOW=1 GRADIUS_VU_RECORD="$PWD/build/native/game.profile" \
    build/runtime/gradius_kernel build/kernel-image.bin /path/to/GRADIUS_V.iso
cmake -S external/PS2Recomp -B build/runtime -DGRADIUS_VU_NATIVE="$PWD/build/native/game.profile"
cmake --build build/runtime --target gradius_kernel -j4
GRADIUS_WINDOW=1 build/runtime/gradius_kernel build/kernel-image.bin /path/to/GRADIUS_V.iso
```

The full PS4 build accepts additional local scene profiles after the disc path.
For example, to add the weapon selection and Stage 1 effects captures from the
November 30 experiment, use the following commands after generating the runtime
and EE sources with the Linux build above.

```sh
GRADIUS_VU_PROFILE="$PWD/build/native/stage.profile" \
    bash tools/build_game_ps4.sh /path/to/GRADIUS_V.iso \
    build/astra-perf/weapon-array.profile build/astra-perf/effects.profile
```

The PS4 build specializes up to 2,048 profiled instruction pairs by default.
Set `GRADIUS_VU_LIMIT` to change that budget.
The executable is `build/game-ps4/app0/eboot.bin`. Keep it beside its generated
kernel image, module directory and local disc for shadPS4. Linux CMake accepts
the same captures as a quoted semicolon-separated `GRADIUS_VU_NATIVE` list and
uses `GRADIUS_VU_LIMIT` for the combined instruction budget. Counts for identical upper and lower words are summed across addresses and captures.

The PS4 build also supports an experimental graphics worker. An empty
`/data/gradius-v-threaded-graphics` file enables it at the next launch.
Remove the file and relaunch to return to serial graphics. In shadPS4 this
file belongs in the title's emulated `/data` directory. The worker moves
owned DMA chain buffers into a bounded queue and preserves both native GIF
paths. See the latest Stage 1 measurements in [EXPERIMENT.md](EXPERIMENT.md).

In a Vulkan-enabled build the window uses the GPU by default. Set `GRADIUS_GS=cpu` to select the CPU rasterizer, or `GRADIUS_GS=vulkan` to require Vulkan at startup. The local profile contains disc-derived microinstructions. Keep it and the generated source in the build directory. The default Linux build specializes the 256 most frequently issued instruction pairs. A known pair uses the same handler wherever the game uploads it. Other pairs use the interpreter. Set `-DGRADIUS_VU_NATIVE=` to build the interpreter alone.

With GCC, the specialized VU1 code can also use compiler profile feedback. Keep the same build directory and VU instruction profile for both builds. On the training run, enter the stage to exercise gameplay and close the window normally so GCC writes its counters.

```sh
cmake -S external/PS2Recomp -B build/runtime -DGRADIUS_NATIVE_VU_PGO=ON -DGRADIUS_PGO=generate
cmake --build build/runtime --target gradius_kernel -j4
GRADIUS_WINDOW=1 build/runtime/gradius_kernel build/kernel-image.bin /path/to/disc.iso
cmake -S external/PS2Recomp -B build/runtime -DGRADIUS_PGO=use
cmake --build build/runtime --target gradius_kernel -j4
```

The companion [PS1_2_PS4 project](https://github.com/NichlasEk/PS1_2_PS4) contains the Little Ralph and Worms Armageddon ports.

### Stage 1 VU1 benchmark for PS4

From the local capture and instruction profile, build the Jaguar host reference and OpenOrbis binaries, then package the specialized build:

```sh
trace=build/check-throughput/inline-bucket/stage-samples.bin
bash tools/build_vu_ps4.sh "$trace"
bash tools/build_vu_ps4.sh "$trace" build/native/stage.profile
bash tools/package_vu_ps4.sh
```

The native PKG is under `build/vu-ps4/native/`. Launching it runs the 256-call benchmark and writes the packet count, digest, elapsed time for 15 passes and reference comparison to `/data/gradius-vu-replay.log`. The package includes the local disc-derived capture. The full game's PS4 display and audio paths remain to be ported.

For the Cordial shadPS4 VideoOut check, build the additional video variant and launch its eboot with the adjacent stage capture and host reference:

```sh
GRADIUS_VU_VIDEO=1 bash tools/build_vu_ps4.sh "$trace" build/native/stage.profile
/run/media/nichlas/Kingston1TB/RobduxPs4/cordial/build/emulator-fd-build/shadps4 \
    -g "$PWD/build/vu-ps4/native-video/app0/eboot.bin"
```

The diagnostic draws triangle edges from each VU1 call's packed GIF stream, then displays the single sample with the most covered pixels for five seconds. The elapsed VU benchmark excludes this diagnostic pass and presentation.

### Render a textured Stage 1 sequence in Cordial shadPS4

Build the OpenOrbis GS replay from the local Stage 1 command capture, then launch the eboot with its adjacent frame.gs and sce_module directory.

```sh
bash tools/build_gs_ps4.sh build/check-throughput/textured-live/frame.gs
/run/media/nichlas/Kingston1TB/RobduxPs4/cordial/build/emulator-fd-build/shadps4 \
    -g "$PWD/build/gs-ps4/app0/eboot.bin"
```

The GRGS0001 stream contains an initial 4 MiB VRAM snapshot followed by ordered draw batches, palette loads, transfers, flushes and display register snapshots. The PS4 executable rasterizes these with the CPU GS backend and presents via two VideoOut buffers. Its per-frame times in /data/gradius-gs.log include reading commands, rasterization and scanout conversion. Flip waits, checksumming and EE/VU execution are outside that measurement.
