## Gradius V · external tools on Linux

Using the US boot ELF identified in the README, EERecomp's command-line tools built with CMake, Ninja and the GUI targets disabled. The following commands ran from the local build directory:

```sh
ee-tools/tools/ee-analyze/ee-analyze gradius-v.elf --csv ee-functions.csv
ee-tools/tools/ee-recomp/ee-recomp gradius-v.elf --out ee-game.cpp
```

The analyzer reported 14,991 candidate functions (one entry point, 7,955 call targets and 7,035 prologue matches), 151 jump tables and 4,939 unresolved indirect sites. Code generation produced 63,900,034 bytes of C++ with 834 explicit unimplemented-instruction calls. These are static counts, including sites that might never execute. The full generated translation unit was not built or run. The local ELF and derived outputs stay under the ignored build directory. [EERecomp revision tested](https://github.com/danny199012/PS2-Recomp-Tool/tree/71aaba36d61201c3b023f74333d2e0eaa469ffb1)

The generated entry function calls the syscall handler at guest PC 0x001001c8 and copies v0 to sp immediately afterward. EERecomp's SetupThread handler writes the computed stack to sp and returns zero in v0. That combination would clear the stack pointer on return. [EERecomp kernel implementation](https://github.com/danny199012/PS2-Recomp-Tool/blob/71aaba36d61201c3b023f74333d2e0eaa469ffb1/runtime/src/kernel.cpp#L992-L997)

PS2Recomp's handler returns the stack pointer in v0. For this ELF the observed stack base 0x01f00000 and size 0x00100000 take its explicit-stack branch, yielding 0x02000000. This is a source-level prediction. The next comparative test is to run the translated entry through SetupThread and SetupHeap and check the resulting registers against the existing startup probe. [PS2Recomp kernel implementation](https://github.com/ran-j/PS2Recomp/blob/ccc1655f4fe015b1615eb1a5d63e15acf6d69561/ps2xRuntime/src/lib/Kernel/Syscalls/System.cpp#L471-L545)

## Kernel startup on Linux

Ran the pinned EERecomp analyzer via `tools/map_functions.py`. The 14,991-candidate CSV matched the earlier run byte for byte (SHA-256 `56aeeb4284559952b48d47ae35d2b430173308a89dbafd0c5dbcff678d6ccaa3`).

Ran `tools/test_kernel.sh` against the verified US disc. Our translated entry block passes the guest integer registers and memory into PS2Recomp's numeric syscall dispatcher. The runtime returned a stack pointer of `0x02000000`, which the next translated guest instruction copied into sp. At `0x001001e4` the guest requested heap base `0x004bf780` with size `0xffffffff`. The probe checked the runtime's base and limit as well as the return register. It stopped before the function call at `0x001001e8`. This run exercised both handlers in one runtime instance on Linux.

## First calls after SetupHeap

Ran `bash tools/test_kernel.sh /path/to/GRADIUS_V.iso` on Linux. The generator follows direct guest calls and checks each translated return against the link register. Delay-slot stores execute before the transfer. Initialized bytes below the startup clear range come from the verified ELF, including the table of handler addresses.

The guest made two CreateSema calls and stored distinct positive IDs (1 and 2) at 0x003e7ad0 and 0x003e7ad4. The next routine registered handlers for 0x83 and 0x5a. The probe checked both entries in PS2Recomp's guest-visible syscall table, the stack pointer and the return address at PC 0x00109f84. The following instructions prepare a search over the kernel address range starting at 0x80000000. Reproducing that search requires the kernel-memory view that the game expects. This milestone runs in the Linux kernel probe.

## Guest kernel table discovery

The Linux probe now runs the caller and registered search handler translated from the verified ELF. PS2Recomp initializes the guest kernel memory layout. The probe invokes the leaf callback synchronously using its registered address and transfers v0 back to the caller. Scheduler-driven callback delivery is still untested.

The two searches returned 0x8001218c and 0x800120e8. The guest subtracted the respective slot offsets, found that both addresses mapped to the same table, and wrote 0x80011f80 at 0x003e7ab8. The probe checks those values, the restored stack pointer and the return PC 0x0010a060. The next direct call targets 0x0010a528, which tests bit 8 of the emulated hardware register at 0x10001810.

## Timer 3 startup decision

Two independent Linux runs executed the guest load at 0x0010a544 through PS2Recomp's timer MMIO model. Fresh Timer 3 mode was zero. The guest registered its copy callback, copied 1,856 and 40 bytes into EE RAM, issued two FlushCache calls and registered the relocated guest routine. The probe compares both destinations with the ELF data and checks the runtime registration. The stop at 0x0010a518 is the wrapper immediately before the first call to the relocated handler. Its argument is 0xfc. PS2Recomp acknowledges FlushCache without modeling cache contents.

For the branch control, the test set Timer 3 mode bit 8 using the runtime MMIO write path. The guest read 0x100, skipped both copies and returned to 0x0010a068 with its stack restored. This second case is a controlled initial condition. The Linux probes still invoke leaf callbacks synchronously. The independent OpenOrbis entry probe also rebuilt.

## Relocated lookup callback

Ran the Linux kernel probe from the US disc. The callback at guest address 0x80076000 scans up to six key/address pairs. Its first argument was 0xfc and it returned 0x80076440. The caller passed this result to SetSyscall. The probe verifies the relocated bytes, each argument and full sign-extended return value against the source ELF, then checks all six registrations in the runtime and guest memory. The timer routine restored its stack and returned to 0x0010a068. The separate timer-compare control reached the same caller with zero lookups and zero copies. The lookup callback uses the synchronous leaf-call bridge on Linux.

## Timer 2 pools and interrupt registration

The translated caller passes 2 in the JAL delay slot. The Linux probe uses a bounds-checked host memset binding for the pinned ELF's libc routine and executes the guest loops that build both free lists. The probe checks the list heads and every next pointer, including the null terminators, for 128 records of 64 bytes and 64 records of 16 bytes.

Both Timer 3 starting conditions reach AddIntcHandler with cause 11 and guest handler 0x0010ac40. PS2Recomp returned ID 1 in each fresh process. The game stored it in RAM and reached 0x00109da0 with return address 0x0010a770. Interrupt delivery and Timer 2 register programming are still pending.

## First Timer 2 compare interrupt

Both fresh Linux test processes program count 0, compare 0xffff and mode 0x382, enable INTC cause 11 and return to guest PC 0x0010a070. The probe binds the three guest MMIO write helpers to PS2Recomp's timer register model. It models the EIE bit during the initialization critical section.

The probe fast-forwards scheduler time to one cycle before compare, checks the clear compare flag, then accounts the final cycle. At 33,553,920 elapsed EE cycles the scheduler dispatches the registered guest handler at 0x0010ac40 with cause 11. The translated handler takes the empty-alarm-list path and writes 0xffffffff to guest RAM at 0x003e8a64. The test stops at 0x0010adf0 inside the handler. Main-thread gameplay, ISR return and real-time pacing are outside this check.

The first delivery failed with “EE invocation stack space exhausted”. Gradius V occupies the top MiB with its main stack. The Linux probe wraps the pinned runtime's callback stack reservation and, when the normal reservation fails, allocates a 16 KiB aligned block from the configured guest heap for the lifetime of this process. The callback test checks its incoming stack pointer. No physical console was involved.

## Returning from the first Timer 2 interrupt

Ran the Linux kernel probe with both Timer 3 starting conditions on the US disc. After 33,553,920 simulated EE cycles the translated IRQ 11 handler followed the empty-alarm path, cleared the compare latch, set the compare register to zero and returned with its entry stack pointer restored. After the scheduler removed the interrupt invocation, the main thread resumed at 0x0010a070. The probe compared all 128 bits of each of its 32 integer registers with the snapshot taken before delivery.

The resumed guest executed its timer query at 0x0010a8e0, returned 1 and reached 0x0010a078. The next guest call targets 0x00101b38. This run fast-forwarded to the first interrupt and exercised an empty alarm list.

## Startup worker creation on Linux

Both Timer 3 cases reached the worker initializer at 0x00101b38. The translated guest created a semaphore and called CreateThread with entry 0x00101a60, stack base 0x00486850, stack size 1024 and initial priority zero. The pinned PS2Recomp scheduler accepts priorities starting at 1 and returned -403. The guest stored that result, called DeleteSema and returned -1 to 0x0010a080 with its stack restored. The caller continues directly to another initializer at 0x0010a170. The expected behavior of priority zero on the target PS2 kernel still needs a reference trace.

## Reference boot and scheduled Linux startup

PCSX2 2.8.2 booted SLUS-20712 (CRC E939D95E) from the same image with a US BIOS, in an isolated local profile. After ELF startup, PINE Read32 returned 2 at the guest worker-ID address 0x003e7398 and 2 at its semaphore address 0x00486c50. A control read of 0x00101b38 matched the ELF instruction 0x27bdff80. A reference screenshot showed the game's NOW LOADING text. This is a comparison image from PCSX2.

The Linux build now accepts initial thread priority zero in a build-local copy of the pinned scheduler. The worker receives ID 2, enters 0x00101a60 and calls WaitSema. Main continues through the constructor iterator into DMA/SIF initialization. Reachable blocks and branch delay slots are translated ahead of time. The scheduler dispatches the translated blocks for both threads, with guest data and devices sharing the runtime's RDRAM. Both Timer 3 cases reached sceSifSetDma and stopped at the unhandled MULT at 0x0010336c after 1,362 dispatched blocks. No game image has yet been captured from this executable.

## EE to IOP handshake and the first disc service

The main thread executed MULT and submitted two INIT_CMD packets via SIF DMA. The first supplied the EE receive address 0x00487500. The second requested RPC initialization. The Linux IOP service returned SET_SREG(0,1) to that address. The game's translated DMA interrupt handler consumed the packet and the EE left its polling loop. The CDVD init service (SID 0x80000592) bound and answered mode 0 with a modeled module version. The guest received the result at 0x003e9cc0 and requested an IOP reboot with rom0:UDNL and cdrom0:\MODULES\IOPRP280.IMG;1. Both Timer 3 controls reached this request. The probe stops before performing the reboot.

The raw disc reader independently located the requested image. Size is 269,889 bytes, SHA-256 is 58e8ddcf97b494600bac8df81397a0b51f6dea1eacfc242d56fe2cfdc8339916 and the ROMDIR name begins at offset 16. The next step is to process the image during the IOP reboot and resume EE startup when the IOP is ready.

## Reading the reboot image and dispatching disc RPC on Linux

During the EE reset request the bridge reads the mounted disc's ISO directory, resolves MODULES/IOPRP280.IMG;1, walks ROMDIR and stages CDVDFSV, LOADFILE and EESYNC from their aligned extents. The pinned IOP emulator called the three IRX entry points, reported module IDs 1, 2 and 3, and returned start status 0 for each. The probe models the SIF BOOTEND flag after EESYNC returns. Module startup still reports unhandled cdvdman:47 and ioman:4/5/8 imports.

The EE left its reboot polling loop, initialized SIF again and bound SID 0x80000593. Function 0x22 ran via the runtime's IOP RPC bridge and returned 1 to the EE receive buffer in both timer configurations. The post-reboot RPC result is checked when the probe exits. No GS frame was verified in this test.

## Complete direct branch discovery and the game's IOP file service

The 12,000-block cutoff had discarded reachable return addresses, including 0x001c54ac. The generator now drains the direct branch worklist and compiles guest code in separate 16 KiB address ranges. Candidate indirect entries come from constructor and method pointers, switch tables, function prologues and callback addresses constructed with LUI. The Linux runner reports separate reasons for an unsupported instruction, a missing indirect target and expiration of the execution budget.

After cache maintenance and the LOADFILE version query, the EE requested MODULES/LIBSD.IRX and MODULES/IGFILEIO.IRX. The pinned IOP reported missing modload imports and returned zero for both loads. The EE then retried binding SID 0x12114. The bridge now handles LOADFILE's module-load request by reading the named IRX from the mounted ISO and passing its argument bytes to the IOP loader. The two modules started with IDs 4 and 5 and start result 0. The EE then successfully bound SID 0x12114 and called function 0x13. This became a Linux probe assertion. The runner also reports an unavailable DECI2 debugger, allowing the guest to take its failed-send path. Graphics progress is measured separately with the runtime's GS, GIF and DMA counters.

Both timer configurations passed the COP1 register moves and reached the same call after 10,159,011 translated blocks. Its delay slot at 0x001e3a64 converts the integer 10000 to a single-precision argument with CVT.S.W. At that stop the runtime had recorded zero GS writes, GIF copies and DMA starts. A trial host memmove binding changed execution and triggered an unaligned list traversal. The runner retains the game's translated copy routine.

CVT.S.W carried the guest to 0x001fc064. COP1 comparisons now update bit 23 of the scheduled thread's FCR31 and BC1 branches use that bit. Both timer configurations then reached DIV1 at 0x00133954 after 11,053,094 blocks. Implementing the second integer divide bank exposed a read at 0x31348803 in the accelerated uncached RAM window. The probe now applies the runtime's 32 MiB RAM mirror mask on reads and writes throughout the uncached address range.

With the RAM mirror wired, both runs configured the display through GsSetCrt (interlaced=1, videoMode=2, frameMode=0) and recorded one DMA start. Both stopped at 0x0010f950 after 11,185,317 blocks, with zero GS writes and zero GIF copies. At that PC the guest executes CFC2 on COP2 control register 28, sets bit 9 and writes it back with CTC2. This is the next vector-unit initialization step. The native runner has yet to produce a frame.

## VU reset and the first GIF transfer on native Linux

At 0x0010f950 the guest reads COP2 register 28, sets bit 9, and writes FBRST. The Linux bridge now performs the VU1 reset and retains its writable control bits. Guest SQ uses the runtime's 128-bit memory operation, allowing VIF1 FIFO writes to enter its packet decoder. Binding the runtime's graphics and vector subsystems immediately after allocating RDRAM also connects the GIF arbiter before startup. With those changes the Linux runner counted one DMA start and one GIF copy at block 17,113,566 (0x0012fdac). It had processed zero packed packets and zero native image uploads. The GS display readback measured 640 by 448 pixels, all the same colour. To inspect the current output, set GRADIUS_FRAME_PPM to a fresh local PPM path when invoking the executable.

After translating floating-point arithmetic and CVT.W.S, both timer configurations reached the same retry loop in sceSdRemoteInit. The game polled sound service 0x80000701. A LOADFILE name search had returned 0 through an unimplemented modload import, so the game skipped loading SDRDRV. The Linux adapter now indexes the internal names in the IRX program headers of loaded modules, clears the index at IOP reboot and returns KE_UNKNOWN_MODULE (-202) for an absent name. The game recognized Sound_Device_Library, then requested SDRDRV and IGAUDIO2 from the disc, bound 0x80000701 and ran function 0 of service 0x73696964. This verifies audio initialization traffic. Audible output has not been measured.

FILEIO from the IOP reboot image now registers its service. Later timer interrupts execute the recompiled game handler, including its COP0 Status/ErrorEPC writes and ERET. The game subsequently asked IGFILEIO to open DATA00/FONT16.IGB. The upstream CDVD lookup was searching a synthetic host directory. The probe now resolves that request on the mounted ISO and supplies sectors from the same disc to sceCdRead. The game obtained size 18,661 and the IOP read sector 55,461 in the ordinary and timer-compare runs. Reading one sector is insufficient to establish completion of the full font transfer.

IGFILEIO sent two 64-byte user SIF commands (ID 4) after the first sector read. Routing them to the game's registered EE inbox and delivering DMAC interrupt 5 allowed the EE to issue RPC function 3 and resume its startup loop. The ordinary run reached its 30-million-block limit. The full file read and the first visible game frame remain open.

## Font reads and interrupt stack ownership

The first FONT16.IGB read requests only 48 bytes. The bytes matched the disc in the IOP driver's EE staging area, but its caller's buffer remained zero. The interrupt handler at 0x00103610 clears the packet length before copying the packet, then re-arms the DMA chain. Waiting for SifSetDChain/iSifSetDChain before presenting the next user packet preserved the first copy request. At wakeup five consecutive destination buffers matched the disc byte for byte (48, 633, 12, 14 and 958 bytes at offsets 0, 48, 681, 693 and 707).

At the next fault, the game's table at 0x004c3258 held the SIF interrupt return PC 0x001036e8 in slot 0x11a (0x004c36c0). The callback stack fallback had drawn space from the host-side allocator within the range the game managed itself. The new fallback uses a 256 KiB region below the main stack, excluded from the limit reported by EndOfHeap. The entry-block write-boundary test still uses the marker; after it passes the kernel runner restores zero-filled RAM before loading the ELF.

After separating the callback stacks, both timer runs passed the name lookup that had dereferenced the corrupted table slot. IGFILEIO served all 18,661 bytes of FONT16.IGB. The ordinary run compared each of the eleven returned buffers in EE RAM to the ISO at guest wakeup; the complete ordered sequence matched, including two four-byte values that also occur elsewhere in the file. Both runs then reached NEG.S at 0x0028ae4c after 17,281,272 blocks.

## Gradius V opening movie and title screen on native Linux

The movie uploads six 256 × 256 textures to the same GS address per frame. Running the game's submission routine at 0x14b4f0 after each quad still produced six D2 uploads before the first D1 draw. Calling Alchemy's endScene after individual quads interleaved D2 and D1, but a Wayland capture still lost the bottom of the ship. The Linux runner now presents the six tiles that the game's IPU conversion routine wrote in EE memory. At the end of a movie draw it assembles each column's top and bottom tiles, cropping the edge tiles to the decoded dimensions. The game issues its original DMA chains and controls playback, audio and input. After stream stop the runner resumes GS scanout. The physical PS2 submission mechanism is unresolved. A 640 × 448 headless capture matched reference frame 283 across all six tiles (mean absolute RGB error in each tile between 0.10 and 4.22 on a 0–255 scale). A separate 960 × 672 Wayland capture matched frame 1180, about 39.3 seconds into the source. After resizing both to 80 × 56, whole-frame mean absolute RGB error was 2.51. A stereo capture from the runner at that point contained signal in both channels.

Without the PCM change the native runner stopped advancing at CD sector 15272 and GIF count 5893. The traced reads of IPU_CTRL did not report ECD in that reproduction. When the PCM callback cannot accept a packet, the port now runs the game’s audio consumer at 0x3d0860 and returns the original retry result to the demultiplexer. An unattended run read through sector 52400, which contains the last four bytes of MOVIE0.PSS, then loaded SFX_DEF.VPK and TITLE00.IGB. The input stream spans 125 seconds according to a separate full video decode. The native test did not count matching decoded pictures against that reference. The final unattended run continued past TITLE00.IGB, loaded stage-one and boss assets and then stopped at unimplemented VU0 VCLIPw (0x239b30). The separate Enter test captured the visible title screen.

PADMAN registered handlers at both VBlank edges. The old IOP imports returned success without saving or running either handler. After implementing their delivery, PADMAN sent SIO2 polls but received all ones. A trace showed ten queued reply bytes were cleared when SIO2MAN wrote CTRL=0x3bd. Preserving those replies on START allowed port 0 to reach its stable state. A test press set bit 3 at 0x4a06b4, the first player’s pressed-button word. The word at 0x4a0708 is checked for the second player. The title script then called an isolated pointer at 0x408180. Including these pointers in basic-block discovery translated the leaf at 0x2df680. In a dedicated Wayland session a virtual keyboard sent the Linux Enter key and the Gradius V title screen appeared. Physical gamepad input remains untested.

A headless Release timing on this host reached the KLOGO1 file lookup at 7.90 seconds and the MOVIE0 lookup at 31.48 seconds from launch (23.58 seconds between lookups). This measures the full interval, including asset loading and both logo sequences. The build script now initializes fresh single-configuration builds in Release mode. The timed runner was already a Release build. In a separate Wayland run with eight raster participants, KLOGO1 was requested at 8.79 seconds and MOVIE0 at 34.24 seconds (25.45 seconds between requests). With the headless runner on this host, increasing the raster participants from eight to sixteen produced similar timings.

## Linux raster and VU1 performance on the US disc

Compared Release builds against `cbd26b2` on a Xeon E5-2697 v3 in a private 960 × 672 Wayland compositor. Both builds used the same disc and 60 Hz host display setting. A separate compositor client sampled RGB every four pixels, excluded the FPS overlay and counted consecutive samples with different content. The window's own counter measures uploads, which can include the same picture several times. Stage 1 was the unattended demonstration after pressing Enter during the opening movie.

The EE now resolves aligned accesses to ordinary RAM using fixed-size loads and stores. The GS processes RGBA texture uploads a row at a time, resolves the CT32/24 display layout outside the pixel loop, and uses x86 SIMD for bilinear filtering on FMA/SSE4.1 hosts. The Wayland presenter also checks for a new guest VBlank when the display buffer address stays the same. VU1 reuses its 64 KiB PATH1 packet buffer and copies each 16-byte unit at its original transfer cycle, including wrapped reads.

For 300 uploads of a 256 × 256 RGBA texture, elapsed time fell from 358 to 45 milliseconds. Fragmented uploads, wrapped VRAM destinations, transfer register snapshots and 24/32-bit scanouts produced the same aggregate hash before and after. One million bilinear samples matched the scalar channel results. The VU and GS suites reproduced the existing two FMAC failures, and the standalone GS cache tests reproduced two existing physical-page alias failures. The XGKICK ordering, wrap and stall tests passed.

Two baseline runs and two optimized runs gave the following ranges. Timings use the same offsets from the first lookup of the corresponding game asset. The movie window starts 12 seconds after lookup, during motion, and lasts nine seconds. The stage window starts 14 seconds after the ST1A101 lookup and lasts 16 seconds.

| Measurement | Baseline | Optimized |
| --- | ---: | ---: |
| First KONAMI asset to movie lookup (seconds) | 17.96–18.23 | 16.95–17.51 |
| Moving movie scene (distinct sampled images/s) | 14.92–15.01 | 16.04–16.13 |
| Title screen (distinct sampled images/s) | 1.75–1.84 | 2.00 |
| Stage 1 demonstration (distinct sampled images/s) | 13.21–13.77 | 14.52–15.21 |

The title image is largely static. In the two optimized stage runs the window counter reported a median of 18 uploads/s. Profiling during the stage still placed triangle drawing, per-pixel writes and span writes at the top of the GS thread.

## VU1 issue and pipeline timing on the Stage 1 demonstration

This comparison starts from the optimized Linux build above. On first use of an instruction pair, the VU caches the register components it reads. The cache checks both instruction words and the VU unit, so replacing microcode at the same address refreshes the entry. The inlined issue check reads the current component deadlines. A stalled pair advances to its first possible issue cycle within the current execution budget. Outstanding PATH1 transfers still consume individual cycles. Flag writes are queued by due cycle and commit in the original slot order. Starting a microprogram now reuses the PATH1 packet storage across scheduler resets.

A local capture sampled every nineteenth VU1 invocation during Stage 1 until it had 256 inputs. On replay, the original build, the optimized build and a variant forcing the pipeline commit function inline all produced the same VU register state, VU data and GIF packet digest (`20d7dbc146dbe92a`), with 355,396 guest cycles and 1,340 packets. The combined VU1 and GS suite passed 140 of 142 tests, with the same two FMAC failures as the starting build.

Across six runs pinned to the same CPU, alternating the version order, median VU execution time for 15 passes over the captured inputs fell from 509.5 ms to 476.9 ms (6.4%). Forcing the commit function inline as well gave 479.6 ms, so the final build lets the compiler decide for that function. In one before/after Wayland run, Stage 1 produced 15.58 and 16.32 distinct sampled images/s respectively. The corresponding movie window measured 15.94 and 16.15, and the first logo lookup to movie lookup took 16.67 and 17.32 seconds. These end-to-end observations include run-to-run variation.

## Profile-guided Linux build and bulk fromIPU transfers

The fromIPU channel can release many quadwords in one servicing call. For destinations in ordinary EE RAM the runner now copies the released contiguous range, limited by both the remaining QWC and the end of RAM, and marks it modified once. Scratchpad and mirrored addresses retain the per-quadword path. The same 72 memory tests passed before and after the change, including partial DMA re-arms and output FIFO timing.

To train the GCC optimizer on the VU interpreter and CPU rasterizer, use the same configured Linux build directory for both builds. Play into Stage 1 during the training run and close the window normally so GCC writes its counters. The counters stay in the build directory.

```sh
cmake -S external/PS2Recomp -B build/runtime -DGRADIUS_PGO=generate
cmake --build build/runtime --target gradius_kernel -j4
GRADIUS_WINDOW=1 build/runtime/gradius_kernel build/kernel-image.bin /path/to/GRADIUS_V.iso
cmake -S external/PS2Recomp -B build/runtime -DGRADIUS_PGO=use
cmake --build build/runtime --target gradius_kernel -j4
```

A fresh configuration defaults to `GRADIUS_PGO=off`. The same option restores the ordinary build after training.

The final local build used counters from the logo, movie, title and Stage 1 demonstration plus the 256 recorded Stage 1 VU inputs. Compared with the preceding inlined build, median VU time across five alternating replay runs fell from 462.7 ms to 424.1 ms. The state, packets, data and cycle digest matched. The final memory, GS and VU suites passed 212 of 214, reproducing the two FMAC failures.

In one Wayland run per build, Stage 1 rose from 16.32 to 17.97 distinct sampled images/s, the movie from 16.15 to 16.34, and the first KONAMI lookup to movie lookup fell from 17.32 to 13.46 seconds. Seven seconds of sampling during the final stage run showed DrawTriangle consuming about 27% of sampled user cycles across eight GS threads. The EE thread continued to spend substantial time interpreting VU instruction pairs and committing their results.

## Native VU1 instruction pairs and Vulkan GS on the US disc

The Linux runner can compile local VU1 instruction profiles ahead of time. The build specializes the upstream upper and lower operations, register scoreboard checks and writeback for the selected instruction words. Straight-line pairs can continue directly to the next compiled address. Each entry checks the live decoded words before using the specialization; VU0 and other VU1 pairs use the interpreter. Recording the Stage 1 replay reproduced all 874 observed address/word combinations and their exact execution counts. The selected 256 combinations covered 93.2% of issued pairs in this capture.

Across five alternating runs pinned to one host CPU, the previous profile-guided interpreter took a median 427.3 ms and the native build took 328.9 ms for the same workload. VU register state, VU RAM and emitted GIF bytes matched the original digest (`20d7dbc146dbe92a`), with 355,396 guest cycles and 1,340 packets. The VU/GS/memory suite reproduced its two known FMAC failures (212/214 passed).

The optional paraLLEl-GS backend receives the original GIF register and image commands on a bounded worker queue. Vulkan performs rasterization and scanout. A host-visible buffer supplies RGBA pixels to the existing Wayland presenter. The runner retains its existing guest interrupts and CPU-side transfer bookkeeping. On the RTX 4090, `gradius_gpu_check` verified the same triangle interior, exterior and texture-upload readback as the CPU backend, including a short REGLIST packet.

Measurements on the Xeon E5-2697 v3 used the same private 960 × 672 Wayland compositor and counted distinct picture samples outside the overlay. Stage 1 uses seconds 14–30 after ST1A101 lookup. These are fixed wall-time windows in the demonstration. The deterministic VU replay measures identical guest work.

| Linux configuration | Stage 1 images/s | Moving movie images/s | First logo to movie lookup |
| --- | ---: | ---: | ---: |
| Previous PGO interpreter and CPU GS | 17.97 | 16.34 | 13.46 s |
| Native VU1 pairs and CPU GS | 19.10 | 16.79 | 13.32 s |
| Native VU1 pairs and RTX 4090 Vulkan GS, two runs | 26.28 / 26.28 | 16.57 / 16.58 | 10.15 / 10.17 s |

The longer Vulkan run pressed Start 75 seconds after the movie lookup before entering the title and Stage 1. A private audio-sink recording at +65 seconds had RMS 2,448 on a 16-bit scale. The movie continues to use the existing decoded-tile presentation path.

An orderly window close initially crashed inside the Vulkan renderer destructor during process exit. The runner now drains and releases the Vulkan backend immediately after joining the game thread, while the graphics loaders are alive. The final build booted, played the movie, accepted Start, ran the demonstration at 26.09 distinct sampled images/s and exited with status 0 when the window was closed during Stage 1. Its SHA-256 is `9995a9386955f211e43936009f92ae3e4963f4aebb7963e0efe67b71a1983f19`.

### 2026-11-29 — Stage 1 CPU budget and Vulkan compute submission cost

Measured the shipped native VU1/Vulkan binary on the Xeon E5-2697 v3 and RTX 4090, from ST1A101 +14 to +30 seconds. The private 60 Hz Wayland observer counted 26.53 distinct images/s. Linux schedstat showed the hottest game thread running for 99.3% of elapsed time. The six numeric per-process NVIDIA SM utilization samples ranged from 9% to 15%.

A separate diagnostic link timed VU1 execute/resume and host frame latching. Over 15.988 s it produced 397 distinct picture changes (24.83/s). Per observed change, 31.44 ms elapsed inside 355.54 VU1 calls, including GIF submission and any waits, out of 40.27 ms total. Frame latching took 4.92 ms on a separate thread and overlaps emulation. The emulated display switched framebuffer bases 24.96 times/s on each circuit. The extra timing instrumentation affects throughput. Hardware cycle sampling was denied, so the VU measurement cannot distinguish arithmetic from pipeline bookkeeping and packet handling.

A standalone Vulkan test on the same RTX 4090 submitted reusable command buffers containing empty compute dispatches, with a fence wait after each submission. After 200 warmups, 2,000 measurements gave median round trips of 37.31 us (1 dispatch), 38.56 us (16 dispatches) and 47.29 us (64 dispatches). A synchronous submission per VU invocation at this workload's measured call density would spend about 13.3 ms per image on empty round trips alone. Grouping independent calls could amortize this cost. VU data dependencies, packet order, shader execution and memory transfer would need separate validation against captured guest work. The game binary was unchanged for this experiment.

### 2026-11-30 — Stage 1 geometry on RTX 4090 compute

The 256-call local Stage 1 replay executes the four-instruction upper VU1 transform at 0x1ab8 and its second instance at 0x1b10 a total of 6,362 times. The experiment captured the six source vectors at entry, evaluated the initial vector addition and three broadcast multiply-adds in Vulkan, and returned all four intermediate vectors. SPIR-V RoundingModeRTZ for FP32 plus explicit fused multiply-add matched the existing Xeon interpreter's rounding. All 407,168 bytes matched. Injecting the shader outputs at the interpreter's FMAC writeback boundary reproduced the reference replay hash 20d7dbc146dbe92a, including architectural state, local data memory, packet sizes and bytes, across 1,340 GIF packets. The interpreter still executed the lower instructions, flags and cycle scheduling.

Median elapsed microseconds, with prebuilt pipelines and command buffers. The CPU comparison was a standalone Xeon SIMD implementation of exactly the same transform, including operand normalization. Both implementations reproduced the captured outputs bit for bit.

| Captured transforms per submission | CPU SIMD | Vulkan, buffers already in GPU memory, including fence | Vulkan, including cached host staging, transfers both ways and fence |
| ---: | ---: | ---: | ---: |
| 32 | 0.61 | 41.03 | 42.94 |
| 6,362 | 107.94 | 36.79 | 277.51 |

The large batch combines work from across the recorded calls. Its GPU-resident result measures available throughput when the producer and consumer keep their data on the GPU. It does not establish that the live VIF/GIF stream can be batched at that size. The standalone Vulkan prototype and replay harness are under the local build/check-throughput/geometry-gpu directory. The shipping runner was unchanged. No new live FPS measurement was made.

### 2026-11-30 — Direct geometry-to-raster test on Stage 1 triangles

Matched the four upper VU1 transform results to the viewport multiply-add inputs within each individual captured VU invocation, then matched the three fixed-point coordinates to emitted packed XYZF2 GIF vertices in that invocation. The resulting test set contains 2,848 of 4,933 candidate triangles, 3,414 packet-local vertices, 283 packet draw calls and 77 contributing VU invocations. Packet strip/fan membership and draw order were retained. The test uses recorded connectivity and viewport offsets; it does not generate GIF packets or reproduce texture, fog, depth or GS blend state.

An RTX 4090 Vulkan vertex shader reads the original FMAC operands, evaluates the transform with FP32 round-toward-zero, divides by W, applies the viewport transform, converts to fixed-point screen coordinates and feeds the rasterizer directly. The diagnostic attachment stores unique triangle IDs. All 286,720 pixels including 256,403 covered pixels matched a reference draw using the game's emitted coordinates. The final diagnostic image readback was outside the timings; no intermediate vertex readback was used.

| Host submission schedule over the same capture | CPU SIMD transform + Vulkan draw | Direct Vulkan transform and draw |
| --- | ---: | ---: |
| All 283 packet draws in one submission, median of 500 measured iterations | 130.30 us | 88.79 us |
| 77 ordered submissions, waiting only after the last, median of 100 iterations per run, three runs | 457.99–460.10 us | 511.37–526.35 us |

Timings include updating mapped vertex inputs, submissions and final fence wait, on the Xeon E5-2697 v3. The GPU path uploads 128 bytes per vertex with captured register inputs; the CPU path uploads 16 bytes per projected vertex. Pipelines, index data and command buffers are reused. The larger batch spans multiple original invocations. These are isolated partial-render measurements, not whole-frame timings. The live runner retained SHA-256 9995a9386955f211e43936009f92ae3e4963f4aebb7963e0efe67b71a1983f19. Local harness, pass-specific timings and shaders are in build/check-throughput/gpu-draw.

### 2026-11-30 — Live VIF1 barriers and GCC feedback for the specialized VU1 interpreter

A VIF1 command trace from seconds 14–30 after Stage 1 lookup recorded 124,551 MSCAL launches, 81,338 FLUSHE, 90,380 FLUSHA and 2,168 FLUSH commands. Across nonempty intervals between those wait commands the maximum was seven launches. These are emulated VIF synchronization points; they do not by themselves require a host Vulkan fence. In the separate 256-input VU replay, entry PC 0x80 accounted for 96.5% of the timed VU execution (160 samples), entry 0x1d0 for 3.2% and 0x230 for 0.3%.

In five interleaved Stage 1 replay runs, median VU time was 334.8 ms in the existing binary, 288.2 ms with cycle-indexed register and store retirement, and 290.6 ms with GCC feedback on the existing specialized VU code. Each reproduced 1,340 GIF packets and the reference state/data/packet hash 20d7dbc146dbe92a. With the original private pixman compositor the ordinary build measured 26.16 distinct Stage 1 images/s; the retirement experiment measured 25.61 and compiler feedback measured 29.04. The retirement experiment stayed outside the game source.

The previous private compositor used llvmpipe for the Raylib window, even though the GS already used the RTX 4090. The additional Wayland tests use a private headless GLES2 compositor, with both the Raylib GL renderer and Vulkan GS confirmed as NVIDIA in the game log. The same observer counts changes outside the overlay on the same 960 × 672 output. The previous game executable measured 28.66 distinct Stage 1 images/s in that configuration.

A second live capture took 1,024 consecutive launches, grouped by intervening VIF wait commands. Of 355 continuations, 353 entered at 0x80. Replaying each from the group's initial VF/VI/ACC registers while preserving its actual incoming data memory reproduced the individual packets and output RAM for all 353. A more aggressive replay used the full initial VU state and a group memory snapshot, applied observable intervening VIF input changes, and merged each worker's actual store lanes in guest order. All 353 still produced identical GIF packet bytes, but 188 had different reconstructed VU RAM and 209 had different architectural state (excluding the cumulative cycle counter). A snapshot comparison cannot detect a VIF write that stores the same value already present. This test rules out enabling that batching implementation based on matching draws alone.

The CMake build now supports GCC feedback for specialized VU1 code with GRADIUS_NATIVE_VU_PGO enabled. Both GCC training and use must build the same generated translation unit. The delivered runner uses the existing VU scheduler. The experimental pipeline variants and captured disc data remain in the ignored build directory.

With the GPU-backed Wayland compositor, the canonical feedback build measured 30.72 distinct Stage 1 images/s versus 28.66 for the previous executable. Moving movie images measured 17.70 versus 17.46/s. These figures are from one fixed-window run per binary. The more complex speculative candidate with ordered retirement buckets, SIMD flag handling and feedback measured 30.41 Stage 1 images/s in the same configuration. The canonical release booted through both logos, the movie, title and Stage 1, then closed normally. Its deterministic replay reproduced the reference hash and packets; 212/214 runtime tests passed, with the same two existing FMAC exceptions. CPU and Vulkan GS checks matched. Release SHA-256 9900410f671901c7c428cdaa89f117ee14022fbbf81d405eea9d9924eba536bc. The exact previous binary is retained at build/check-throughput/native-feedback/previous-release.

### 2026-11-30 — First Stage 1 VU workload on the PS4 target

Built the generic and profile-specialized VU1 cores with OpenOrbis and Clang for btver2. Each SELF loads the same local 256-call capture from /app0/stage.bin, executes both halves of each VU instruction pair, and hashes submitted PATH1 packet lengths and bytes, VU state and local memory. The timing excludes disc access, loading the sample, and the verification pass. A Linux binary compiled with the same Jaguar instruction set supplies the reference. The PS4 build explicitly sets and restores the SSE and x87 rounding controls; using the SDK rounding call alone gave a different digest under shadPS4. Both variants now submit 1,340 packets and match the Jaguar reference hash 2d23ad43b70c7a5b. The earlier FMA-enabled Xeon build has a different hash. Cross-target numerical parity with that build remains open.

Three paired shadPS4 runs timed 15 passes each. The generic interpreter gave 567745, 531653 and 586688 microseconds, the specialized core 335517, 360629 and 372551. Median time fell from 567.75 to 360.63 ms (36.5%). The reference captures and derived profile remain local. The benchmark replaces the GS sink with packet verification and does not exercise the complete EE, IOP, graphics or audio runtime. Physical PS4 timing and gameplay FPS remain unmeasured.

Packaged native benchmark GRDV20712 v0.01, SHA-256 80b635bcfa70313a6eb95883c90d294d71fb7bec01b9f37d0526cfe98ffbd9d0. PkgTool validation passed and the extracted executable, libc module, capture and reference matched the inputs. The extracted eboot passed its verification in shadPS4 and closed its report at /data/gradius-vu-replay.log. This emulator build then logs a critical message from its guest exit handler for status zero.

### 2026-11-30 — First PS4 VideoOut geometry check in the Cordial shadPS4 fork

Used Cordial's emulator-fd-build/shadps4, based on e3ce810f with local Cordial modifications. First ran the previously extracted benchmark eboot, then the native-video build in an isolated 1280 × 720 Wayland output. The PS4 executable decoded the emitted packed ST/RGBAQ/XYZF2 triangle lists, strips and fans into a diagnostic wireframe, selected one complete VU invocation, registered a linear A8R8G8B8 buffer and submitted one flip. The GS textures, blend state and full frame composition are outside this test.

The fork acknowledged flip 1 and the guest exited with status 0. The host reference and a compositor screenshot agreed on all 640 × 448 RGB pixels of the centered diagnostic image, including 5,797 edge pixels from sample 132. The Jaguar replay digest remained 2d23ad43b70c7a5b across 1,340 packets. Video eboot SHA-256 f42317cc479a8f6f47b9c6cf1bb4b33292e6ec7ce84ea7f219dbf6a5a1a9653d. Screenshot and validation output are in build/cordial-check. Physical console execution and gameplay FPS remain unmeasured.

### 2026-11-30 — Sixteen textured Stage 1 frames in the Cordial fork

Captured 16 consecutive GS capture boundaries from the running Linux CPU renderer after the Stage 1 disc lookup. The capture used btver2 arithmetic without FMA contraction. Only the starting VRAM and GS commands went into the PS4 input; Linux reference images remained on the host. Across the sequence the PS4 backend processed 73,716 submitted draw batches, including 73,526 with texturing enabled. Cordial's emulator-fd-build acknowledged all 16 buffer flips and exited with status zero. Each full RGBA scanout buffer matched its independently captured Linux reference by FNV-1a-64. The compositor screenshot of the last visible 640 × 448 image matched every reference RGB pixel. The sixteen hashes were distinct.

The serial OpenOrbis GS backend measured 301.7–376.3 ms per command interval, median 317.2 ms, in one Cordial run. This includes command input and scanout conversion and excludes VideoOut waits and the verification hash. This diagnostic replays GS work and does not execute the rest of the game. Eboot SHA-256 084bfbd772f9105a7cfb32b283c3d5c8cc812fc97a3d82f9a2c52c7a549a741c. Local trace SHA-256 e56440060260ead6a4214f81bcfe8f9c181d670890a48533b044d4d1d2becfac. The screenshot and final measurement log are under build/gs-ps4/check.

### 2026-11-30 — Full PS4 game timing and three-scene VU1 profile

Cordial shadPS4 (e3ce810f with its local modifications), private 1280 × 720 Wayland output. The control was the existing full game eboot a9e79d8c98a5169a32ec4385f87a2b2e9aa30875ca37dbcbee24ba0e43cb17e3. The candidate was 514bfc56c6e719dbff392d65d21bb1909f6682b7fd1bc3d3421ca9a8070e8e33. Each run used a fresh local memory card. Launch times include emulator startup. An external compositor observer sampled RGB changes on a four-pixel grid. Each pair of movie windows starts and ends at the first EE progress report crossing the indicated cumulative GIF count.

| Measurement | Control | Candidate |
| --- | ---: | ---: |
| First report crossing 39 million EE blocks | 45.53 s | 10.01 s |
| First report crossing 40 million EE blocks | 57.12 s | 11.33 s |
| Moving FMV, GIF copies 1,500–2,400 | 3.86 images/s | 14.04 images/s |
| Moving FMV, GIF copies 2,400–3,000 | 3.73 images/s | 13.40 images/s |
| Stage 1 gameplay at launch +185–201 s and +201–217 s | not sampled | 26.75 and 20.56 images/s |

The 39-million-block marker fell during NOW LOADING. Single runs of the complete builds include scheduling, graphics, and host variability. The shadPS4 CPU sample of the control exposed getrusage. The linked OpenOrbis libc++ steady clock requested ID 1, which Cordial implements as process user CPU time. The game and replay links now translate the SDK monotonic clock ID to Orbis ID 4. The scheduler also advances the real-time IOP from a single clock rather than the two independent timestamps previously inserted by source substitution. Snapshot vectors reuse capacity under the snapshot mutex. Three EE byte-copy loops batch plain RAM accesses within the existing block budget. A host differential check covered forward and reverse iteration, both overlap directions, partial budgets, registers and continuation PCs. Linux normal and timer-compare runs verified all 18,661 font bytes and completed their 39-million-block budgets. The host build used GRADIUS_PGO=off because the pre-existing local GS compiler feedback failed GCC's source-location check after regeneration.

The IPU IDCT accumulates independent pixels across each row while retaining coefficient order and output rounding. For 4,096 deterministic test blocks ranging from empty to dense, byte pixels, signed residuals and signed intra output at strides 8, 16 and 32 matched the pinned implementation in all 15 MiB of output including padding. Median time per corpus over 29 measured passes with Clang, btver2 and contraction disabled fell from 28.04 to 9.20 ms. These timings isolate the transform. The whole-game measurements above include the clock and scheduler changes. In 4,426 EE-thread samples from moving FMV, execute_guest_block accounted for 7.2%, read_guest 6.6%, run_page_4a 6.3% and emitMacroblock 2.8%.

The VU1 profile combines the existing 256-call Stage 1 trace with 256 calls each from SELECT WEAPON ARRAY and a Stage 1 effects sequence. For each additional capture the sampler took every fourth invocation from a 1,024-call sequence. The runner was built with 512 specialized address/word combinations. Five alternating Jaguar-target host replay runs produced the following medians for 15 timed passes. Each pair reproduced the same state, VU memory and GIF digest.

| Capture | 256-pair Stage 1 profile | 512-pair mixed profile | Issued-pair coverage before / after |
| --- | ---: | ---: | ---: |
| Stage 1 | 339.38 ms | 341.30 ms | 93.20% / 95.46% |
| SELECT WEAPON ARRAY | 406.62 ms | 332.48 ms | 58.23% / 94.59% |
| Stage 1 effects | 300.55 ms | 297.54 ms | 90.27% / 93.94% |

The corrected-clock PS4 replay in Cordial matched its Jaguar reference (1,340 packets, hash 2d23ad43b70c7a5b). In the complete game, 4,786 Stage 1 EE-thread samples attributed 20.2% to VU1Interpreter::commitReadyPipelines. Additional captures, host and PS4 profiles, screenshots and timing logs remain local under build/astra-perf. The effects capture has no confirmed boss encounter. Physical PS4 timing remains open.

### 2026-11-30 — Native MPEG-2 presentation and VU1 block compilation feasibility

The local MOVIE0 program-stream excerpt reports MPEG-2, 640 × 448, progressive, exactly 30/1 fps. The first 305 decoded pictures reported neither interlacing nor repeat fields. A standalone OpenOrbis executable linked the locally available libmpeg2 0.5.1 PS4 archive, read a demultiplexed elementary stream and converted 4:2:0 output to RGBA. Four single-threaded Cordial runs within the same guest process took 724, 682, 683 and 701 ms per 300 frames, including reads and a sampled checksum. The checksum repeated in every pass. On frame 300, mean absolute RGB channel difference from an independent FFmpeg decode was 0.31 on the 0–255 scale.

A second OpenOrbis executable presented source frames 151 through 420 via double-buffered VideoOut, paced from process elapsed time. Cordial acknowledged 270 flips in 8.959 s from first to last (269 intervals, 30.02 fps). An independent 60 Hz Wayland observer measured 240 picture changes over the eight-second interior window. The standalone player excludes PSS audio, EE execution and game transitions. Both the clip and test executables remain local under build/emulator-study. The full-game eboot still has SHA-256 514bfc56c6e719dbff392d65d21bb1909f6682b7fd1bc3d3421ca9a8070e8e33.

PCSX2 microVU examines a block's incoming pipeline state, analyzes the instruction sequence and generates host code. To estimate the benefit of eliminating native pair calls alone, a local Clang btver2 build forced inlining across the existing 512-pair dispatch. Five alternating single-core host replay runs per workload gave medians of 326.92 to 315.66 ms (Stage 1), 285.61 to 276.06 ms (effects), and 325.68 to 312.17 ms (weapon selection). Each workload matched its reference packet count and complete replay digest. This experiment retained dynamic pipeline retirement. It does not test a compiler that precomputes register availability and flag visibility for an entire block. No new full-game FPS or physical console measurement was made. [PCSX2 microVU compiler](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/x86/microVU_Compile.inl) and [PCSX2 IPU decoder](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/IPU/IPU_MultiISA.cpp).

### 2026-11-30 — Opening movie with audio in the full game and VU register forwarding

The OpenOrbis build now recognizes the opening movie at the original EE playback call. It reads MOVIE0.PSS from the mounted disc, extracts its MPEG-2 and stereo PCM streams, and presents 640 × 448 source pictures using the game's GNM movie path. The existing 48 kHz audio callback clocks the video. The guest handles the transition after playback or Start. This implementation loads the 98 MiB PSS into memory and extracts about 23 MiB of PCM before playback. Other movie calls use the guest path.

Cordial shadPS4 with a fresh memory card and scripted pad input reached the title, SELECT WEAPON ARRAY and Stage 1 after pressing Start during the opening movie. A Wayland observer measured 30.0 distinct images/s from launch +30 to +40 s and again from +40 to +50 s. The source contains 30 progressive pictures per second. The previous full-game guest decoder showed 13.4–14.0 images/s in moving footage.

VU execution now forwards the accumulator and one-cycle integer writes directly. Older delayed writes to the same integer register are superseded. Branch-delay reads retain the previous integer value. Five alternating Jaguar-target host runs per workload used the same 512-pair mixed profile. Median times for 15 replay passes fell from 339.23 to 300.47 ms in Stage 1, from 297.97 to 266.55 ms during effects, and from 340.37 to 301.75 ms at weapon selection. The original and candidate matched all three packet counts and state, memory and GIF digests.

Full-game captures with native movie playback on both sides measured 24.29 to 28.14 distinct images/s at launch +78–85 s and 24.57 to 25.14 at +85–92 s. Both runs show active Stage 1 in screenshots. These are one run per build at matched wall-clock times, with different game progress and ordinary host scheduling variability. Of 4,788 EE-thread samples from the candidate during Stage 1, 17.9% landed in commitReadyPipelines, 16.6% in generated run lambdas and 16.5% in the enclosing run function. Physical PS4 results are pending.

The final full-game eboot, SHA-256 bc552190a9c9469989b7affccc646e94038fdeab289d84721510e5b0b63618af, also completed unattended playback. The player reported all 3,750 pictures and 6,000,128 stereo sample frames, and the title screen returned. Stereo output captured from Cordial matched the disc PCM in both channels in one-second windows at movie seconds 4, 8, 65 and 115 (normalized correlation above 0.99999). The measured change in capture offset across those windows was one 256-sample audio buffer. In the scripted run Start returned control after 946 pictures. The original pre-integration eboot remains under build/native-movie/previous-eboot.bin.

A separate host prototype grouped up to four consecutive specialized VU pairs behind a block-entry instruction-word check, inlined each issue and checked branches, stop requests and execution budget between pairs. It reproduced all three replay digests. Against the forwarding build in five alternating runs, median Stage 1 time fell from 273.57 to 271.61 ms, effects from 244.59 to 240.98 ms and weapon selection from 284.86 to 280.31 ms. The replay executable grew from 496 to 814 KiB. The tested game retains the smaller implementation. The prototype still retires the scoreboard each cycle.

### 2026-11-30 — Stage 1 register timing and vector arithmetic

In Cordial shadPS4 on a private 60 Hz Wayland output, two control runs showed 27.00 and 26.82 distinct images/s in Stage 1 at launch +78–95 s. Two runs of the final executable both showed 30.47 images/s in the same window. Test order was control, candidate, candidate, control across the two pairs, with intermediate prototypes tested between those pairs. Each launch used a fresh memory card, the same scripted Start and menu inputs and an independent compositor observer. The candidate showed 31.86–32.43 images/s at +78–85 s and 30.00–30.14 at +85–92 s. Matching wall-clock windows can include different points in the stage as the game speeds up.

The VU pipeline now places each vector write in one of the two slots for its retirement cycle. The lane deadlines determine whether a subsequent write superseded it. The upper and lower halves' flag writes share their four-cycle slot. FSSET replaces the arithmetic STATUS update while preserving MAC, and FCSET replaces the clip value. Four-lane integer operations normalize the floating-point results and extract the flags. The PS4 build now accepts up to 2,048 hot pairs by default. The three local profiles contain 1,155 distinct pairs. Generating with the default yielded byte-identical VU source to the tested 1,155-pair build.

| Jaguar-target host replay, median of five alternating runs | Previous 512-pair game core | Final 1,155-pair game core |
| --- | ---: | ---: |
| Stage 1, 15 passes | 316.26 ms | 236.92 ms |
| Stage 1 effects | 272.41 ms | 210.29 ms |
| Weapon selection | 312.31 ms | 241.57 ms |

Full-length replays matched all original packet counts and state, memory and GIF digests. The three captures also matched when cut off after 1–64 cycles. A synthetic corpus exercised negative zero, subnormals, infinities, NaNs, partial and overlapping register writes and concurrent flag updates. Single-cycle execute/resume across 256 programs for both VU0 and VU1 matched the control at each boundary by aggregate digest (592b39d8dd770995). The host memory, GS and VU suites passed 212 of 214 tests on both builds. Both failures predate these changes and concern intermediate FMAC product sticky flags and exact overflow/underflow flags.

Two other designs were tested locally. A sequential hazard table that bypassed scoreboard reads after three straight-line pairs increased Stage 1 replay time from 254.11 to 267.95 ms. An instruction-address dispatch table bound on microcode upload produced 28.53 images/s in the full game versus 28.24 for the intermediate cycle-slot build, with additional instruction coverage. The final build uses the existing guarded native dispatch. On that intermediate dispatch-table run the EE thread used 11.83 CPU seconds over a 12-second gameplay window. The main game thread used 0.30 seconds and the emulator's GPU command thread used 0.25 seconds.

Final full-game eboot SHA-256 is 0e718628f557eb4d7edb8d97a21dc042f2932f9619cb10b130fa85dc486dcf01. The prior eboot is preserved at build/vu-deadlines/before.bin. Physical PS4 performance remains unmeasured.

A separate pair of runs skipped the film earlier, entered the same weapon array and held fire with periodic vertical inputs. The observer counted 689 changed images in 30 s (+60–90 s) on the control and 768 on the candidate, or 22.97 and 25.60 images/s. At +85–95 s the averages were 17.0 and 19.7 images/s. The candidate had already reached the bend in the scrolling level in the +80 s screenshot, while the control still showed the preceding corridor. These windows include shots, enemies and explosions. Evidence and the paired screenshot sheet remain in build/vu-deadlines and build/native-movie/combat-{before,final}.

### 2026-11-30 — Reusing VU1 native instructions after microcode relocation

The previous full-game eboot was 0e718628f557eb4d7edb8d97a21dc042f2932f9619cb10b130fa85dc486dcf01. An instrumented run counted VU1 pairs that went through the ordinary interpreter during boot, menu navigation and Stage 1 combat. At the final profile checkpoint there were 119,013,376 misses across 236 address/word combinations. All of their upper and lower words already had compiled handlers at other addresses. The measurements below use executables with that instrumentation removed.

The compiler now combines counts for identical instruction words across addresses. The three existing local profiles supply 661 distinct handlers. A VU1 program binds each visited PC to the handler for its exact upper and lower words, or to the interpreter for an unknown instruction. It invalidates those bindings when the decoded program is rebuilt. The handlers use the actual VU PC for branches. A second change packs the four pending lane masks for a vector register into a 16-bit value. A newer write cancels only overlapping lanes. Lower-half stores update VU memory before the next PATH1 transfer step.

Five alternating Jaguar-target host replay runs gave the following median times for 15 timed passes. Each pair matched the same VU state, VU memory and ordered GIF packet digest.

| Scene | Previous build | Candidate |
| --- | ---: | ---: |
| Stage 1 | 231.20 ms | 184.65 ms |
| Stage 1 effects | 205.93 ms | 160.47 ms |
| Weapon selection | 236.87 ms | 190.96 ms |

Short slices of all three captures matched the control. A second corpus uploaded different programs made from known arithmetic pairs mixed with PC-relative branches, relocated each program and varied its budget from 1 to 64 cycles. Both runners produced digest 645d5d2ddd8c9a59, with median times of 204.70 and 204.24 ms. Looking up handlers only when a PC is visited avoided the cost of searching all 2,048 slots on each upload. The synthetic one-cycle VU0/VU1 resume corpus also matched at digest 592b39d8dd770995. The host memory, GS and VU suites passed 212 of 214, including XGKICK observing a store before its next qword. The control and candidate have the same two pre-existing FMAC precision failures.

The candidate eboot SHA-256 is cf0333760a0a128fb2e1d390b0e8c3a41b3654c0f9194f1cb78cfeb793b51a48. Local captures, test executables and independent timing records are under build/combat-opt and build/native-movie. The rollback executable is build/vu-deadlines/final.bin.

For the final combat comparison, a single Cordial shadPS4 instance ran at a time with the same automated menu choices, held fire and vertical inputs. The candidate run ended before the control launched. A 60 Hz Wayland observer counted 945 changed pictures in 30 s on the candidate and 764 on the control (+60–90 s from process launch), giving 31.50 versus 25.47 images/s. The +85–95 s window rose from 20.0 to 30.3. In the separate early Stage 1 script the candidate reached 38.59 images/s at +78–95 s, against the previous build's 30.47 in two runs.

The observer also saved low-resolution images about five times per second. Matching a sequence of background images from the curved corridor put the control's +89.95 s view at +81.72 s in the candidate. The following +93.02 s view matched +83.92 s. Screenshots confirm the same scroll landmarks. Counts over fixed wall-clock windows therefore include different game progress. Physical PS4 timing remains open.

### 2026-11-30 — VU1 vector writeback during Stage 1 combat

During 11 seconds of late Stage 1 combat on build 087325c in Cordial shadPS4, 34.5% of 5,167 EE-thread CPU samples landed in specialized VU issue handlers and 16.3% in commitReadyPipelines. The new handlers write vector results directly into the four-cycle pipeline. Both instruction halves retain access to the incoming vector registers. The decoded pair supplies the destination masks and suppresses a conflicting lower write. At retirement, the interpreter handles the two possible results in order, selects pending lanes with a vector mask and copies full-register results directly.

Across five alternating CPU-pinned host replay runs, median times for 15 passes went from 189.70 to 178.34 ms for Stage 1, 163.22 to 155.97 ms for effects, and 197.61 to 186.82 ms for weapon selection. The 256 calls in each capture matched their reference state, memory and ordered GIF packet digests. The three short-budget captures and the relocated-program corpus also matched. An additional 64-pair profile exercised overlapping writes and reads across the upper and lower halves under specialization. The 256 synthetic inputs matched digest f9a6860939284472. Replaying each input one cycle at a time for 24 cycles on VU0 and VU1 matched the control at aggregate digest 562ea0d5534c2a15. The host memory, GS and VU suites passed 212/214, with the two previously recorded FMAC flag failures.

The full-game executable has SHA-256 218f0f93de76a58adbebd120c5b26a25c14b98cb16bcfb7e66e136ccb921a7b3. The rollback is build/combat-opt/lazy.bin. Local replay, profiler and emulator artifacts are in build/vu-forward and build/native-movie/fw-*.

An additional host prototype checked for pending work before calling commitReadyPipelines on each cycle. Median times increased from 177.39 to 179.60 ms for Stage 1, 155.41 to 157.75 ms for effects and 184.12 to 186.25 ms for weapon selection. The game build retains the unconditional call.

The full-game test used the same US disc, scripted weapon selection, held fire and vertical inputs, with a 60 Hz Wayland observer. Only complete runs in which the emulator had exclusive use of the test session enter the comparison below. An early control and the direct-write-only build ran separately. A second series then ran the combined build, control, direct-write-only build and combined build sequentially. The early control carried the EE sampler during the final 11 seconds. Fixed windows are relative to emulator launch and can cover slightly different portions of the level.

| Full-game executable | Changed images/s at +60–90 s | Changed images/s at +85–95 s |
| --- | --- | --- |
| 087325c | 31.53, 30.20 | 29.7, 28.7 |
| Direct writes alone | 32.03, 30.77 | 29.8, 29.3 |
| Direct writes and masked retirement | 31.67, 31.90 | 28.7, 29.6 |

Matching the same corridor backdrop at +92.93 s in the unprofiled control placed it at +91.13 and +91.32 s in the two combined runs. Across the matched section starting at the control's +72.09 s, the observed rates were 26.98 images/s for the control and 28.10 and 28.78 for the combined build. The combat measurements show a modest improvement with run-to-run variation. The 60 FPS gameplay target and physical PS4 timing remain open. This round measured gameplay only.

### 2026-11-30 — Share VU1 overlay code and batch its cycle counter

The baseline was 6f01386. The compiler keeps a cycle base for each straight-line block. A pair reads its issue time at a constant offset from that base. Stalls advance the base by the number of cycles actually spent waiting, and an indirect jump or resume compensates for entry in the middle of a block. Register and GIF pipeline events still retire on each due cycle. The four captured overlays now share native blocks when their emitted operations, including dependency checks and flag handling, agree. A branch selects an overlay at runtime only when its possible destinations differ.

On the OpenOrbis object, the four original program functions occupied 604,933 bytes in total. The shared function occupies 203,326 bytes, a 66.4% reduction. This compares the program function bodies and excludes the rest of the interpreter and jump tables. The independent host replay used Clang targeting btver2, the same single-profile fallback configuration and five alternating pinned runs per scene. Times below are median milliseconds for 15 passes.

| Replay | 6f01386 | Block cycles alone | Block cycles and sharing |
| --- | ---: | ---: | ---: |
| Stage 1 | 39.58 | 38.32 | 37.69 |
| Stage 1 effects | 36.09 | 35.04 | 35.02 |
| Weapon selection | 35.36 | 33.24 | 33.42 |

Full-capture VU state, memory and ordered GIF digests matched the previous recompiler for all three scenes. Replays with 1–64 cycle budgets also matched. A 256-input corpus entered the four overlays at 18 PCs each, including six mid-block PCs per overlay, with a complete EOP tag in each RAM qword for synthetic XGKICK. The builds matched 128 packets and digest 9a2c8178dfbb2b71. A separate corpus alternated an unknown overlay with out-of-range entry into a known overlay and matched digest f59f9012c9af6d0c. The host memory, GS and VU tests passed 211/214 on both the 6f01386 and shared builds. The same three FMAC flag tests failed on both. These comparisons retain the previous recompiler's floating-point behavior.

An extra experiment bypassed hazard checks whenever the pipeline was idle. In a second five-run host comparison it increased the Stage 1 time from 39.99 to 41.18 ms, effects from 36.90 to 38.11 ms and weapon selection from 35.50 to 36.96 ms. The selected binary uses the shared implementation without this guard.

The same automated Stage 1 combat route ran serially in Cordial shadPS4 under Wayland. The observer counted changed images at 60 Hz. Two controls were used: the handoff binary and a rebuild linking the original VU object with exactly the same remaining objects as the candidate.

| Full-game executable | +60–70 s | +70–80 s | +80–90 s | +60–90 s | +85–95 s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Handoff executable | 54.5 | 48.0 | 35.8 | 46.10 | 40.4 |
| Relinked control | 56.5 | 46.5 | 39.0 | 47.33 | 40.4 |
| Shared build, first run | 56.5 | 49.7 | 36.6 | 47.60 | 41.6 |
| Shared build, second run | 55.9 | 49.3 | 37.0 | 47.40 | 42.9 |

At the last matched Stage 1 landmark, the handoff and first candidate arrived at 93.09 and 92.42 s. The relinked control and second candidate arrived at 93.10 and 92.56 s. The full-game gains are smaller than the code-size reduction, and the relinked control was faster over the +80–90 s window. The tested PS4 eboot SHA-256 is cb442b90687c365663b34aa26fbee268bb829a7eebcc92afc5c9773f6c38de1d. The original handoff eboot is preserved at build/vu-blocks/control.bin (89db841e4b75e39bd4b2123b902f38cf0c18cd318736351591a7f6bfcb696de8). Physical PS4 and FMV timing remain unmeasured in this pass.

A third run continued to +150 s with more firing and movement after +95 s. It measured 46.47 changed images/s at +60–90 s and 40.9 at +85–95 s. Across all three runs the whole-window result overlaps the controls. The two combat views at +100 and +140 s show the ring encounter continuing. Enabling the existing unknown-overlay dump in the private shadPS4 data directory after +95 s produced no new microcode dump through the end of this route.

## Stage 1 ring microcode and VU pipeline deadlines (2026-11-30)

The control is commit 1f01882. Sampling the EE thread during +83–94 s of the Stage 1 combat route attributed 23.26% of its CPU samples to per-pair native fallback handlers. A diagnostic build recorded the full resident VU1 code both on unknown image hashes and on exits from known control-flow graphs. The old matcher accepted the weapon-selection prefix of the ring program. Calls entering at 0x80 could subsequently jump to 0x20a8, beyond that prefix.

The generator now reconstructs nine observed 16 KiB VU1 images from the local SLUS-20712 EE load segment. Five additional dumps from the diagnostic run matched this reconstruction byte for byte. One contains the longer ring program and four are intermediate uploads. The fragment recipe is gated by the full segment SHA-256. The runtime checks the full resident microcode on decoder cache revision changes. Explicit captures remain supported, and the PS4 build can generate the known programs from the segment alone. A host build generated without any profile or captures reproduced the profiled build's full ring replay digest.

The recompiler schedules the next pipeline check at the earliest pending flag, VF or Q result. VI, EFU and active XGKICK still get per-cycle service. On the profiled combat route, EE thread CPU usage fell from 10.66 to 9.37 CPU seconds during the same 11-second wall-clock window. Scene progress differs within this window.

| Host replay, 15 passes | Nine images with per-cycle slow check (ms) | Nine images with deadline (ms) |
| --- | ---: | ---: |
| Stage 1 | 38.338 | 32.737 |
| Stage 1 effects | 35.275 | 30.497 |
| Weapon selection | 33.050 | 30.446 |
| Ring combat | 66.615 | 57.389 |

The three existing scenes used five alternating pinned runs and ring combat used seven. The original build took 77.754 ms on the ring replay. On the 256 captured calls, all 1,950 ordered GIF packets and all 4 MiB of post-call VU data RAM from the selected build match the ordinary interpreter byte for byte. The original build differed in its packet stream and in 4,627 data RAM bytes. Across the 256 serialized VU states, 844 bytes still differ from the interpreter. The deadline build matches the nine-image per-cycle build on the complete captured output and state. Full and 1–64-cycle replays of the three older scenes, the interior-entry corpus and the unknown-overlay fallback corpus retained their control digests. Both new builds pass 211/214 memory, GS and VU tests, with the same three known FMAC flag/normalization failures as the control.

The full-game test uses the same timed input on serial Wayland shadPS4 runs. Rates count changed images at the 60 Hz observer. The A runs include EE sampling. The B runs measure playback without sampling. The first deadline run used a relinked eboot. All allocated ELF sections matched the normal full build, which was used for the second deadline run.

| Build | +60–70 s | +70–80 s | +80–90 s | +60–90 s | +85–95 s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Control A | 56.4 | 49.8 | 40.8 | 49.00 | 45.3 |
| Control B | 56.4 | 48.6 | 36.5 | 47.17 | 42.2 |
| Nine images, per-cycle A | 59.2 | 52.8 | 52.5 | 54.83 | 55.0 |
| Nine images, per-cycle B | 58.1 | 54.0 | 54.6 | 55.57 | 53.5 |
| Nine images, deadline A | 58.1 | 54.3 | 54.2 | 55.53 | 54.1 |
| Nine images, deadline B | 59.0 | 55.1 | 53.7 | 55.93 | 50.7 |

The B run reached the ring backdrop and enemy formation seen at +93.00 s in the control at +87.68 s. Between the matching +79.93 and +93.00 s control landmarks the rates were 38.66 and 51.58 changed images/s respectively. In the A runs the last landmark moved from +92.96 to +88.80 s. Some intermediate image correlations matched the wrong sequence, so only visually matched endpoints were used. Most of the full-game improvement comes from recognizing the complete ring program. The deadline build is faster in all four host replays and slightly faster in the full 30-second gameplay window. The per-cycle build recorded a higher rate in the last ten seconds.

Selected full-build eboot SHA-256 is facd06d7a5fd6ac2fc07b2c195e746111b38aeaffcb10cdaa857eb91328e70aa. The original eboot is preserved at build/phase60/control.bin. The latest profile also shows the VIF1 command processor consuming 4.7% of EE CPU samples, including the general UNPACK loop's per-vector integer divide. The route measured gameplay in shadPS4. Physical PS4 and FMV performance remain unmeasured.

### Stage 1 DMA ownership, graphics worker and masked VIF1 UNPACK

Measured on shadPS4 with the same scripted input and 60 Hz image capture. Rates count changed images per second from launch. Runs can reach different game states at a given timestamp. The control was the eboot from 1628410, preserved locally at `build/chain-worker/control.bin`.

| Build or routing | +60–90 s | +75–85 s | +85–95 s |
|---|---:|---:|---:|
| Control A | 55.90 | 51.3 | 53.3 |
| Control B | 56.20 | 50.7 | 53.9 |
| Wait for graphics on display writes | 32.17 | 29.5 | 29.1 |
| Prototype deferring all display and GS control writes, A | 58.57 | 57.4 | 52.6 |
| Same prototype, B | 57.43 | 54.8 | 53.5 |
| Final eboot, serial default | 55.77 | 50.7 | 52.6 |
| Same final eboot, worker enabled | 56.33 | 54.0 | 53.3 |

The broad prototype reached the matched ring-combat landmark at +92.16 s against +92.95 s in control A. Between corresponding landmarks it produced 56.12 and 55.24 changed images/s respectively. Deferring interrupt-mask writes also changes when the EE sees them. The opt-in implementation keeps those writes on the EE and synchronizes guest-visible dependencies.

The single-producer queue moves owned DMA vectors without another payload copy and recycles their allocations. VIF1 calls that need the live CPU context and native GIF paths that borrow guest memory complete before the EE resumes. Ordered DISPFB writes let independent EE work proceed. Earlier synchronous display writes cost roughly 0.45–0.56 seconds per second. Near the end of the instrumented run, the EE wrote each DISPFB about 60 times/s, the presentation loop observed 29–30 swaps and about 30 activity-driven latches per second at 60 VBlanks/s, and the producer spent 43–56 microseconds/s entering or waiting for queue space. In the same capture the last three one-second windows from +92 to +95 s contained 60, 42 and 30 changed images. The correspondence suggests tracing the identity and completion time of each submitted framebuffer through to presentation. A register write alone does not identify a distinct finished image.

The new masked V2-32/V3-32 paths process contiguous mode-0 vectors with SSE4.1. The generic loop advances the cycle and destination incrementally. In seven pinned host microbenchmarks over 4,915,200 masked vectors, median runtime fell from 130.573 to 13.926 ms. Two runs of the serial VIF-only prototype produced 55.63 and 56.53 changed images/s in the +60–90 s window.

Host differential checks compared the VIF registers and all 16 KiB of VU memory for 4,096 randomized UNPACK commands. The queue replay supplied 256 captured VU calls plus mixed GIF traffic. Serial and threaded paths matched across VU state, VU memory, 1,970 packets and 276 DMA completions. The three native GIF tests also passed with the worker enabled. The existing memory/GS/VU suite passed 211/214 on both builds with the same three FMAC failures.

The final serial and opt-in captures used the identical eboot, SHA-256 `696aa5dfc08394153c4bd187b9167d99a50106d3340844c4dcdd5b3bbc4e8da2`. The two captures reached the control's +92.95 s landmark at +92.86 and +93.87 s. The worker's final 30-second average was slightly higher but earlier integrated variants varied substantially, including 48.20 with batch publication and 37.00 with host thread affinity fixed. Serial remains the default. Neither physical PS4 gameplay nor FMV was measured in this experiment.
