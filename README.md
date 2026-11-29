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

Current milestone: disc identification and ELF inspection. Host execution of the startup code and a PS4 build are pending.

The companion [PS1_2_PS4 project](https://github.com/NichlasEk/PS1_2_PS4) contains the Little Ralph and Worms Armageddon ports.
