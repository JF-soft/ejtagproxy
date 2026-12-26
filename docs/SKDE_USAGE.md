# Using ejtagproxy with the PIC32 Ethernet Starter Kit (DM320004)

This fork of [`sergev/ejtagproxy`](https://github.com/sergev/ejtagproxy)
adds `adapter-skde.c` for the **SKDE on-board debugger** (PIC32MX440F512H,
USB bulk `04d8:00e0`) of the Microchip **PIC32 Ethernet Starter Kit
(DM320004)**. The GDB RSP server and MIPS/EJTAG target layer are unchanged.

- Fork: `https://github.com/JF-soft/ejtagproxy` (branch `master`)
- License: BSD-3-Clause (same as upstream)
- Wire protocol: [`SKDE_PROTOCOL.md`](SKDE_PROTOCOL.md)
- Arch package: `ejtagproxy-skde-git` (`~/AUR/ejtagproxy-skde-git/`),
  `conflicts=('ejtagproxy-git' 'ejtagproxy-git-debug' ...)`,
  `provides=('ejtagproxy')`

## Install (Arch / Omarchy)

```bash
cd ~/AUR/ejtagproxy-skde-git
makepkg -si
```

Access to `04d8:00e0` (and `04d8:00e1` bootloader) uses a `uaccess` udev rule,
so no `sudo` is needed:

```
SUBSYSTEM=="usb", ATTRS{idVendor}=="04d8", ATTRS{idProduct}=="00e0|00e1|8107", MODE="0660", TAG+="uaccess"
```

## GDB session

Terminal 1:

```bash
ejtagproxy -D -p 2000
```

Expected output:

```
adapter: PIC32 Starter Kit (SKDE) Version 2.8
processor: PIC32MX795F512L
ejtagproxy: waiting on TCP port 2000
```

Terminal 2:

```bash
gdb -nx \
  -ex "set endian little" \
  -ex "set architecture mips:isa32r2" \
  -ex "target remote localhost:2000"
```

Useful commands:

```gdb
info registers
x/4wx 0xbfc00000        # reset stub in boot flash
x/4wx 0xbf80f220        # DEVID = 0x04307053
x/16wx 0x9d001000       # program flash
x/16wx 0x80000000       # RAM
stepi
break 0x9d000000
continue
detach
load zephyr.elf
```

Verified output: `pc=0xbfc00000`, `sr=0x500005`,
`0xbfc00000: 0x3c1a9fc0 0x275a0010 0x03400008`, `0xbf80f220: 0x04307053`,
`stepi`: `0xbfc00000 -> 0xbfc00004 -> 0xbfc00008`.

## Leaving debug mode

`skde_close()` loads `DebugEntry`, patches `entry_exit_store[6..15]` into the
`Exec_run` M4K routine (`DERET`), then selects `ETAP_NORMALBOOT` and pulses
MCLR. The target application keeps running after `detach` or disconnecting
GDB, **without a power cycle** (verified with the board's blinky firmware).
A power cycle of the debug USB connector remains a recovery option.

## Back up before writing

```gdb
dump binary memory program.bin 0x1d000000 0x1d080000
dump binary memory boot.bin    0x1fc00000 0x1fc03000
```

## If the debugger enters bootloader mode (`04d8:00e1`)

`checksum_invalidate` (`0x0a`) plus `boot_reset_cmd` (`0xfe`) force the
debugger into its USB bootloader, which survives power cycles. Reflash the
official `P3201SK0208.BIN` image (from MPLAB X 5.50 `SKDE.jar`) using
`0x03`/`0x02`/`0x09`/`0xfe` to restore `04d8:00e0` version 2.8.

## Notes

- `adapter-skde.c` drives the M4K EJTAG PrAcc loop through `0x28` (5-bit IR)
  and `0x29` (32-bit DR) on EP1; it avoids the intermittent 256-byte EP2
  transfers used by the native M4K routines.
- `skde_mdi.h` contains M4K instruction words from MPLAB X 5.50's
  `commandsDump` (Microchip proprietary data, used only as protocol constants
  for `Exec_run`).

## GDB continue / stop fixes (r42.29063db)

- On GDB `continue` (`stay_in_debug_mode == 0`), `skde_exec()` leaves debug
  entry with the SKDE firmware's `DebugEntry` + `Exec_run` DM sequence
  (restores registers and executes `DERET`). Feeding only `MIPS_DRET` through
  the PrAcc loop left SKDE in state 3 and caused a bogus `SIGTRAP` at PC=0.
- `skde_stop_cpu()` treats any non-debug-entry state (2 or 8) as running and
  sends `exec_stop` (`0x32`) instead of resetting the CPU. Ctrl-C now stops a
  running target cleanly.
- Verified on DM320004 with the reference `getting-started` application
  (unstripped ELF): `b main` -> `c` -> `stepi` and Ctrl-C all work. Note that
  EJTAG hardware breakpoints on instructions already resident in the M4K
  I-cache may not trigger; arm them before reset or use `stepi`.
