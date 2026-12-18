# Changelog

Firmware version: `FW_VERSION` in `src/main.c` (shown by `ID`).
Bootloader version: `BOOT_VERSION` in `boot/disk.c` (shown in `INFO.TXT`
on the RELAYBOOT drive).

## Firmware

### 1.13
- Timed switching: `ONFOR <n|ALL> <s>`, `OFFFOR <n|ALL> <s>` (switch
  back after s seconds), `TIMER` (seconds left). The flash stores the
  state after the timer, so a power failure ends in that state.
- Safety functions, stored on the calibration page (second record,
  ignored by 1.12): `SAFE <n> ON|OFF|LAST` (safe state per relay, used
  at power-up), `LIMIT <n> <s>` (max. time outside the safe state),
  `LOCK <n> <m>` (never both ON, `ERR locked`), `WATCHDOG <s>` (no
  command line for s seconds: safe states). Defaults: all off, i.e. the
  behaviour of 1.12.
- `EVENTS`: what the board switched by itself (TIMER, LIMIT, WATCHDOG,
  LOCKED) since the last query.
- `ON`, `OFF`, `TOGGLE` refuse text after the relay (`ERR args`); 1.12
  ignored it, so `ON 3 45` meant `ON 3`.
- `timer_ms()`: TPM1 overflows counted in `delay_ms()` and in the main
  loop (fallback time base without the TPM2 interrupt).

### 1.12
- `DIAG` / `DIAG CLEAR`: tells a CPU reset from a USB reset. RAM block that
  survives CPU resets: uptime, reset cause (SRS), unexpected resets, USB
  bus resets, USB errors (ERRSTAT), suspends, event log incl. relay
  switching.
- `CURRENT DC`: signed DC part. Sensor zero points learned while a relay
  is off, `CURRENT ZERO` stores them (flash page 0x1600). `CURRENT RMS`
  includes the DC part once the zero point is known.
- Zero-cross switching OFF for AC loads (>= 50 mA): the coil pulse is timed
  so that the contact opens ~0.5 ms before a current zero. `ZC`, `ZC ON`,
  `ZC OFF`, `ZC CAL <n>` (per-relay delay calibration, stored).
- Zero-cross timing from a 50 Hz DFT over 2 periods instead of detected
  sign changes: works with noise, and with LED lamps / power supplies
  (current pulses): then the contact opens in the middle of the
  current-free gap. `ZC CAL` also works with such loads (dimmer, LED lamp):
  result = boundary + half the gap.
- Fixes from the first hardware tests: the timing calculation takes ~4.5 ms
  on the HCS08, the pulse start could be past when it was armed ("pulse
  timing missed"): it is now moved by half periods if needed. The LATE
  check compares against a reference taken 30..50 ms after the target
  (contact open, coil still on): the coil current shifts the sensor
  reading by ~30 steps (shared ground) and made every switching look LATE.
- DC loads, and DC loads with AC ripple (DC part above the AC peak: the
  current never crosses zero) are switched at once, as before.
- Default OFF delay for uncalibrated relays 8.0 ms (measured 7.91 ms on
  relay 1 of the first board; was 5 ms, too short: switchings were LATE).
- Known limitation: switching ON is not timed (the mains phase is unknown
  while the relay is open). Switching ON a cold incandescent lamp at full
  power (inrush, contact bounce) can still disturb USB; a ferrite on the
  USB cable or a USB isolator helps.
- Debug: `ZC` shows the details of the last attempt (load type, amplitude,
  target, failure reason), `CURRENT TRACE <n>` prints 100 raw sensor samples.

### 1.11
- New command `NVFIX` (not listed in `HELP`): repairs NVPROT/NVOPT on
  boards programmed with USBDM `-unsecure` (Makefile up to 1.9) without
  USBDM. Rewrites the last flash page with NVPROT 0xDA / NVOPT 0x3E,
  verifies it and restarts. See README, "Repair without USBDM".
- `CURRENT` without interrupt vector answers
  `ERR no interrupt vector - FOPT xx FPROT xx - send NVFIX to repair`.

### 1.10
- Makefile and `tools/production.py` call USBDM with `-security=image`
  instead of `-unsecure`. `-unsecure` overwrote NVPROT/NVOPT of the image
  (no bootloader protection, no vector redirection, so `CURRENT` did not
  work after `make flash`/`make production`/`make reprogram`).
- `CURRENT` error shows FOPT and FPROT.

### 1.9
- Current sensors on AD2-AD7 (measured with `ADC`).
- Scale for the ratiometric ACS712 (independent of VDD).

### 1.8
- Services the COP watchdog; marks this in the firmware info block, so
  bootloader 1.2 enables the watchdog (~1 s).
- Confirms a successful start after 5 s (crash counter of bootloader 1.2).

### 1.7
- Checks before enabling the TPM2 interrupt that the effective vector
  points to the current ISR. With bootloader 1.0 (no vector redirection)
  it keeps running without current measurement instead of crashing:
  `CURRENT` answers `ERR no interrupt vector`, `ADC` works.
- `make reprogram SERIAL=...`: reprogram a board and keep its serial number.

### 1.6
- Current measurement: `CURRENT` (50 Hz component, single-bin DFT) and
  `CURRENT RMS` (true RMS), 1 kHz sampling, 100 ms window.
- Debug command `ADC`: mean and peak-to-peak of AD0-AD11, VDD via bandgap.
- Does not start with bootloader 1.0 (interrupt into the empty vector of
  the bootloader -> reset loop). Fixed by bootloader 1.1 / firmware 1.7.

### 1.5
- Serial number (random 64 bit, written at 0xFFA0 by `make production`):
  command `SERIAL`, shown in `ID` and as USB serial number. Without a
  number: `NOSERIAL`.
- `tools/production.py` with CSV log.

### 1.4
- Relay state is saved in flash (0x1200-0x15FF) after every change and
  restored at power-up.

### 1.3
- USB bootloader support: command `BOOTLOADER`, firmware file
  `relay_fw-<version>.s19` built by `make firmware` (`tools/mkfw.py`).

### 1.2
- Debug commands `PULSE`, `SCAN`, `STOP` removed; measured pin mapping
  in `src/board.h`.

### 1.1
- Commands `ON`, `OFF`, `TOGGLE`, `SET`, `GET`/`STATE`, `ID`, `HELP`,
  plus debug commands `PULSE`/`SCAN` to find the relay pins.

### 1.0
- First version: USB CDC with text commands.

## Bootloader

### 1.2
- Crash fallback: after 3 abnormal resets in a row (illegal opcode,
  illegal address, loss of clock, COP) before the firmware has run for 5 s,
  the bootloader stays active. `INFO.TXT` shows the start reason
  (`Started: ...`).
- Enables the COP watchdog if the firmware's info block says it services it.
- Intentional resets (after `BOOTLOADER` or an update) are marked with a
  request word in RAM and do not count as crashes.

### 1.1
- NVOPT 0x3E: vector redirection on (1.0 had 0x42 = FNORED 1 = off, so
  application interrupts went into the bootloader's vector table).

### 1.0
- USB mass storage (FAT12, `INFO.TXT`), firmware update by copying an
  S19 file, CRC check, info block written last.
