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
