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

The companion [PS1_2_PS4 project](https://github.com/NichlasEk/PS1_2_PS4) contains the Little Ralph and Worms Armageddon ports.
