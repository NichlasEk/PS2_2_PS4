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
