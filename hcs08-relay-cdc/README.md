# hcs08-relay-cdc

Firmware for a 6-channel relay board with an MC9S08JM60 (or JM32).
Each relay has an ON input and an OFF input. Switching means one 100 ms
pulse on the ON or OFF input, so the board uses 12 MCU pins.
The board appears as a USB virtual COM port (CDC-ACM). It works on Linux,
macOS and Windows 10/11 without a driver, and you control it with plain
text commands.

Everything builds on Linux with SDCC, without CodeWarrior. The USB stack
is small and self-contained (`src/usb_cdc.c`, about 600 lines, polled, no
interrupts).


Version history: [CHANGELOG.md](CHANGELOG.md).

## Board connections

| Connector | Pins |
|---|---|
| Mains, green 11-pin pluggable screw terminal (Phoenix COMBICON MSTB 2,5 type, pitch 5.0/5.08 mm, 3 + 8) | **Supply:** N, PE, L - **Outputs:** N, PE, L1, L2, L3, L4, L5, L6 |
| USB | USB device (CDC / bootloader drive), also powers the logic |
| JST ZH 1.5 mm, 6 pins | BDM (BKGD, RESET, VDD, GND) and SCL/SDA |

- The relays switch only the phase: relay n connects L to Ln. N and PE are
  passed through and never switched.
- All six outputs share one L supply pin and one N/PE output pin. The sum
  of all load currents flows through these terminals, so the total load
  is limited by the terminal and PCB rating (MSTB 2,5: 12 A), not by the
  20 A of the current sensors. Several loads need an external N/PE
  distribution.
- Each output has its own ACS712 current sensor (see docs/ROADMAP.md).

## Pin mapping

Measured on the real board (pulses active high), entered in `src/board.h`:

| Relay | ON | OFF |
|---|---|---|
| 1 | PTE7 | PTE6 |
| 2 | PTE5 | PTE4 |
| 3 | PTF7 | PTF6 |
| 4 | PTF5 | PTF4 |
| 5 | PTF3 | PTF2 |
| 6 | PTF1 | PTF0 |

The debug commands `PULSE` and `SCAN`, used to find this mapping, were
removed in firmware 1.2. Version 1.1 still has them, if a different PCB
ever needs to be mapped.

## Before flashing: adapt `src/board.h`

| Setting | Meaning |
|---|---|
| `RELAY_PINS` | `{ ON pin, OFF pin }` per relay, written as `PIN(PE, 3)` for PTE3. |
| `RELAY_MAP_VALID` | 1 = mapping is valid. With 0 the firmware never drives a relay pin. |
| `RELAY_PULSE_MS` / `RELAY_GAP_MS` | Pulse length (100 ms) and pause between two pulses (20 ms). |
| `RELAY_RESTORE_AT_BOOT` | 1 = after power-up, pulse every relay into its last saved state; 0 = all off. |
| `RELAY_ACTIVE_LOW` | Set to 1 if the pulse must be a low level. |
| `XTAL_MHZ` | Crystal on the board: 4, 8, 12 or 16 (also `make XTAL_MHZ=…`). Look at the part next to pins PTG4/PTG5. |
| `USB_INTERNAL_VREG` | Keep at 1 unless the board supplies 3.3 V to VUSB33 externally. **If it does, set it to 0, otherwise the chip can be damaged.** |
| `USB_INTERNAL_PULLUP` | Keep at 1 unless there is an external 1.5 kΩ resistor on D+. |
| `USB_VID/PID` | 1209:0001 is the pid.codes *test* ID. Get your own free PID at https://pid.codes before you ship boards. |

## Build

```sh
sudo apt install sdcc make python3   # SDCC >= 4.0 with the s08 port
make                  # firmware file + bootloader
make test             # host tests: application and bootloader (gcc)
make XTAL_MHZ=16      # other crystal
make EXTRA_CFLAGS=-DRELAY_RESTORE_AT_BOOT=0  # override board.h settings
```

| Output | Use |
|---|---|
| `build/relay_fw-<version>.s19` | **Firmware file.** Copy it onto the `RELAYBOOT` drive. |
| `build/bootloader.s19` | Bootloader alone (USBDM). |
| `build/relay_combined-<version>.s19` | Bootloader + firmware in one file (`make combined`), for new boards. |
| `build/relay_cdc.s19` | Raw SDCC output of the application, standalone (without bootloader). |

The version comes from `FW_VERSION` in `src/main.c`. Increase it for every
release; `INFO.TXT` on the drive and the `ID` command show it.

`make test` runs the USB stacks, the command parser, the FAT emulation and
the S-record programming on the PC (gcc) against a model of the JM60 USB
engine and flash. If the uCsim simulator is installed
(`sudo apt install sdcc-ucsim`), it also runs the bootloader's disk code as
compiled by SDCC in the HCS08 simulator and compares the results with the
gcc build; this catches SDCC code generation and calling convention
problems. It does not replace a test on real hardware.

Note: the bootloader is compiled with `--stack-auto`. SDCC has no
stack-auto library for the s08, so the bootloader must not call library
functions (`memset`, `memcpy`, ...); `boot/util.h` has replacements and
`tools/checkmap.py --no-lib` fails the build if library code gets linked.

## Memory layout (`src/layout.h`)

| Range | Content |
|---|---|
| RAM 0x0C00-0x0C7F | diagnostics block (`DIAG`), not cleared at startup |
| 0x1200-0x15FF | relay state log (flash, kept by updates) |
| 0x1600-0x17FF | calibration: zero-cross delays, sensor zero points (flash, kept by updates) |
| 0x1960-0xDBAF | application |
| 0xDBB0-0xDBBF | application info block (magic, CRC16, version), written last |
| 0xDBC0-0xDBFF | application vectors (hardware vector redirection) |
| 0xDC00-0xFFFF | bootloader, write-protected (NVPROT 0xDA, NVOPT 0x3E = vector redirection on) |
| 0xFFA0-0xFFA9 | serial number slot (8 bytes + CRC16), written at production |

The bootloader owns the reset vector and starts after every reset. If the
application is complete (info block present) and nobody asked for the
bootloader, it jumps to the application at once, before touching clock or
USB.

## Programming with USBDM (new boards)

```sh
make flash            # bootloader + firmware (mass erase first)
make flash-boot       # only the bootloader; then copy the firmware via USB
```

`FLASHPROG=<name>` selects another programmer executable. Mass erase also
removes the flash protection of the bootloader area.

USBDM is called with `-security=image`, so NVPROT/NVOPT are programmed as
they are in the image. Do not use `-unsecure`: it replaces both bytes by
default values (no protection, no vector redirection). The Makefile up to
firmware 1.9 did that.

The BDM connector is a 6-pin header (BKGD, GND, RESET, VDD).

## Production: serial numbers

```sh
make production          # one board after another, Ctrl+C to stop
```

For each board `tools/production.py`:
1. generates a random 64-bit serial number on the PC (`os.urandom`) and
   checks it against `production_log.csv` (no duplicates),
2. writes it with a CRC16 into the image at 0xFFA0, inside the
   write-protected bootloader area (firmware updates never change it),
3. programs the board with USBDM (mass erase first),
4. waits until the board appears on USB with this serial number and
   answers `SERIAL <number>`,
5. only then appends the number to the log.

The number is random on purpose: it reveals nothing about production
volume. 64 bit makes collisions practically impossible, and the log
catches them anyway. Keep `production_log.csv` (and a backup of it).

The serial number shows up as USB serial number (stable names under
`/dev/serial/by-id/`, relay names in the gateway), in `ID`, with `SERIAL`
and in `INFO.TXT` of the bootloader. Without a number (board programmed
with `make flash`) it reads `NOSERIAL` and `SERIAL` answers `ERR no serial`.
A board can only get a number with USBDM, not over the bootloader.

`--dry-run` only writes the per-board image files to `build/production/`.

To reprogram a board that already has a number (e.g. a new bootloader),
keep the number: `make reprogram SERIAL=3F9A07C2D41B88E5`. The number must
be in the log.

Bootloader 1.0 had vector redirection switched off (NVOPT 0x42 instead of
0x3E), so application interrupts do not work with it. Firmware 1.7 and
later detect this and then run without the current measurement interrupt
(`CURRENT` answers `ERR no interrupt vector ...`; `ADC` works). Boards
with bootloader 1.0 need `make reprogram` once.

### Repair without USBDM: `NVFIX`

Boards programmed with the Makefile up to firmware 1.9 (USBDM `-unsecure`)
have NVPROT = 0xFF and NVOPT = 0xFE: no write protection and no vector
redirection. `CURRENT` then answers
`ERR no interrupt vector - FOPT C2 FPROT FF - send NVFIX to repair`.

Because the protection is off, firmware 1.11 can repair this itself:

1. update to firmware 1.11 or later over the bootloader drive,
2. send `NVFIX` (not listed in `HELP`).

The firmware copies the last flash page (0xFE00-0xFFFF: end of the
bootloader, serial number, NV bytes, vectors) to RAM, erases it and
programs it back with NVPROT 0xDA / NVOPT 0x3E, verifies it, answers
`OK fixed, restarting` and resets. During about 30 ms the page is empty:
do not unplug the board while `NVFIX` runs. If power is lost exactly then,
the board needs USBDM (`make reprogram SERIAL=...`).

Other answers: `OK nothing to do` (already correct), `ERR nvfix 03 ...`
(page write-protected, other values than expected), `ERR nvfix 04 ...`
(no bootloader on the board), `ERR nvfix 05 ...` (flash write failed).

## Firmware update over USB (bootloader)

1. Start the bootloader:
   `python3 tools/relayctl.py bootloader` (or type `BOOTLOADER` in a terminal).
   The board answers `OK`, disconnects and comes back as a USB drive
   **RELAYBOOT**. The relays keep their state while the bootloader runs
   (they are latching; the driver inputs are held at their inactive level).
2. Copy `build/relay_fw-<version>.s19` onto the drive.
   Desktop Linux mounts the drive with the `flush` option, so the data is
   written as soon as the copy finishes. If you mounted it by hand, run `sync`.
3. About one second after the last block, the board restarts with the new
   firmware (`/dev/ttyACM*` appears again). The relays go back to their saved
   state, as after every power-up.

Further details:

- `INFO.TXT` on the drive shows the bootloader version, the installed
  firmware version, the serial number and the result of the last update.
  Eject and reconnect the drive to see the current state; the operating
  system caches the directory.
- Ejecting the drive without an update starts the installed firmware.
- Without a complete firmware (new board, interrupted update, wrong or
  damaged file), the bootloader stays active after every reset. Just copy
  the file again.
- Emergency entry: bridge **SDA (white) to GND (yellow)** on the JST
  connector while plugging the board in.
- **Crash fallback** (bootloader 1.2): if the firmware crashes three times
  in a row (reset by illegal opcode, illegal address, loss of clock or the
  COP watchdog) before it has run 5 s, the bootloader stays active, and
  `INFO.TXT` says `Started: firmware crashed 3 times in a row`. Copy a
  working firmware, or eject to try the installed one again. Power-on and
  the reset pin clear the counter, intentional resets (`BOOTLOADER`, after
  an update) do not count.
- **COP watchdog**: firmware 1.8 and later marks in its info block that it
  services the COP; the bootloader then starts it with the COP enabled
  (about 1 s), so a hang becomes a reset (and, if repeated, a fallback).
  Older firmware runs without COP. The COP is serviced in `usb_poll()`,
  which runs in every wait loop.
- Only firmware files from `make firmware` are accepted. The raw
  `relay_cdc.s19` is rejected (`ERROR - wrong file`), because its vectors
  are in the bootloader area.
- How it works: the drive is an emulated FAT12 volume. All sectors written
  to the data area are scanned for S-records; FAT and directory writes are
  ignored. Each record is range-checked and programmed (the application
  area is erased on the first record). After the end record, the CRC16
  over the whole application area must match the info block, and only then
  is the info block programmed. A power failure during the update therefore
  leaves the bootloader active.

## Use

```sh
sudo cp tools/99-relayboard.rules /etc/udev/rules.d/ && sudo udevadm control --reload
python3 tools/relayctl.py on 3
python3 tools/relayctl.py get          # -> STATE 04
python3 tools/relayctl.py bootloader   # restart as USB drive for an update
```

Or use a terminal program (`picocom /dev/relayboard`). Baud rate settings
are ignored.

| Command | Reply |
|---|---|
| `ON <n\|ALL>` – pulse the ON input(s), always | `OK` |
| `OFF <n\|ALL>` – pulse the OFF input(s), always | `OK` |
| `TOGGLE <n>` | `OK` |
| `SET <hex>` – all relays at once from a bit mask | `OK` |
| `GET` | `STATE hh` |
| `ONFOR <n\|ALL> <s>` - ON now, OFF again after s seconds (1..65535) | `OK` |
| `OFFFOR <n\|ALL> <s>` - OFF now, ON again after s seconds | `OK` |
| `TIMER` | `TIMER 1:0 2:37 ... 6:0` - seconds until the board switches the relay by itself (timer or limit, 0 = never) |
| `SAFE <n> ON\|OFF\|LAST` / `SAFE` | `OK` / `SAFE 1:LAST 2:ON ...` - safe state per relay (stored) |
| `LIMIT <n> <s>` / `LIMIT` | `OK` / `LIMIT 1:0 2:600 ...` - max. seconds outside the safe state (stored, 0 = no limit) |
| `LOCK <n> <m>` / `LOCK <n> 0` / `LOCK` | `OK` / `LOCK 1:2 2:1 3:- ...` - n and m never ON together (stored) |
| `WATCHDOG <s>` / `WATCHDOG` | `OK` / `WATCHDOG 30` - no command line for s seconds: safe states (stored, 0 = off) |
| `EVENTS` | `EVENTS 2:LIMIT 3:TIMER` or `EVENTS -` - what the board switched by itself since the last `EVENTS` |
| `ID` | `ID <product> FW <version> SN <serial>` |
| `SERIAL` | `SERIAL <16 hex digits>` or `ERR no serial` |
| `CURRENT` | `CURRENT 1:0.42 2:0.00 ... 6:0.00` - 50 Hz current per relay output in A |
| `CURRENT RMS` | same format, true RMS (incl. harmonics, noise and the DC part) |
| `CURRENT DC` | `CURRENT 1:+1.50 2:-0.02 ...` - signed DC part; `?` after a value: sensor zero not known yet |
| `CURRENT TRACE <n>` | debug: the next 100 raw samples (1 ms apart) of the sensor of relay n, 10 per line, then the zero point, `OK` |
| `CURRENT ZERO` | stores the present readings as zero points (no current may flow!), `OK` |
| `ZC` | zero-cross switching: `ZC ON delay ms 1:6.41 2:5.00? ...` (`?` = default, not calibrated), then details of the last attempt (mode, half period, peak, the recorded crossings), `OK` |
| `ZC ON` / `ZC OFF` | switch zero-cross switching on/off (stored), `OK` |
| `ZC CAL <n>` | calibrate relay n (AC load of at least 50 mA needed), ~10 s; status, then `OK` |
| `DIAG` | uptime, cause of the last CPU start, CPU/USB reset counters, event log, `OK` |
| `DIAG CLEAR` | clears counters and event log, `OK` |
| `ADC` | debug: `ADC <ch> mean <m> pp <p>` for AD0..AD11, then `ADC VDD <mV>`, then `OK` |
| `BOOTLOADER` | `OK`, then restart as USB drive `RELAYBOOT` |
| `HELP` or `?` | command list |
| anything invalid | `ERR <reason>`; an unknown command is echoed as `ERR command '<line>'` |

`SET` takes a hex bit mask where bit 0 is relay 1 and bit 5 is relay 6
(00..3F). `SET 25` = binary 10 0101 turns relays 1, 3 and 6 on and 2, 4
and 5 off. Only relays whose state changes get a pulse. `GET` returns the
same format.

The firmware only knows the state it switched to. It cannot read back the
actual relay state. Pulses run one after another, so `ON ALL` takes about
0.7 s. The reply comes after the last pulse.

Commands are case-insensitive and end with CR and/or LF. Replies are sent
only while the host has the port open (DTR set). pyserial, picocom and
Home Assistant all set DTR automatically.

Relay state across power cycles: every `ON`, `OFF`, `TOGGLE` and `SET`
stores the new state in flash (`src/nvstate.c`). After power-up each relay
is pulsed into its saved state (the latching relays usually are in it
already; the pulse makes sure firmware and relays agree). The state lives in
the flash block 0x1200-0x15FF, outside the application area, so firmware
updates keep it; only a USBDM mass erase clears it (then all relays start
off). Two pages are used as a log: one byte pair per change, one page erase
per 255 changes, about 5 million changes in total. If the flash write fails,
the command answers `ERR state not saved` (the relay has switched anyway).

## Timed switching and safety functions (firmware 1.13)

The board can switch back by itself and protect loads when the host is
gone. All of this is off by default: a 1.13 board without settings behaves
like 1.12.

**Timed switching.** `ONFOR 3 45` switches relay 3 ON and, 45 s later, OFF
again. `OFFFOR 2 600` switches relay 2 OFF and 10 min later ON again (e.g.
a feeding pause for an aquarium pump). `ON`, `OFF`, `TOGGLE` or `SET` for
the same relay end its timer. The flash keeps the state the relay will
have *after* the timer, so after a power failure during `ONFOR 3 45`
relay 3 starts OFF. `TIMER` shows the seconds left.

These are new command names on purpose: firmware 1.12 ignored text after
the relay number, so `ON 3 45` would have switched relay 3 ON for good.
1.12 answers `ONFOR` with `ERR command`, and 1.13 answers `ON 3 45` with
`ERR args`.

**Safe state.** `SAFE <n> ON|OFF|LAST` sets the state a relay goes to when
something is wrong: OFF for a motor or heater, ON for a circulation pump.
`LAST` (default) means it has none.

- **Power-up:** relays with `SAFE ON`/`OFF` start in their safe state,
  `LAST` relays in their stored state (as before).
- **`LIMIT <n> <s>`:** the relay may stay at most s seconds outside its
  safe state, then the board switches it back (`EVENTS` shows
  `n:LIMIT`). Whatever switched it (ON, TOGGLE, SET, a gateway rule);
  sending ON again does not restart the count. Needs `SAFE ON` or `OFF`.
- **`WATCHDOG <s>`:** if no known command line arrives for s seconds,
  every relay with `SAFE ON`/`OFF` goes to its safe state (OFF ones
  first), once, until the next command. Any known command counts,
  including `GET`: the gateway polls `GET` every 2 s anyway.

**Lock.** `LOCK 3 4`: relays 3 and 4 are never ON at the same time (motor
up/down). A command that would turn both ON answers `ERR locked` and
switches nothing; OFF is never blocked. If an `OFFFOR` timer ends while
the partner is ON, the relay stays OFF (`EVENTS` shows `n:LOCKED`). A
locked relay cannot have `SAFE ON` (`ERR safe on` / `ERR locked`), so an
automatic switching never violates a lock.

**Events.** The board cannot send messages by itself (the gateway opens
the port only for one command at a time). `EVENTS` lists what the board
switched on its own since the last `EVENTS`: `TIMER`, `LIMIT`,
`WATCHDOG`, `LOCKED` per relay, then clears the list.

**Storage.** SAFE, LIMIT, LOCK and WATCHDOG are a second record on the
calibration page (`CAL_PAGE + 0x40`, `src/guard.h`), written together
with the calibration by every save. Firmware 1.12 reads only the
calibration record; after a downgrade the settings have no effect, and
the next `ZC CAL`/`ZC ON|OFF`/`CURRENT ZERO` under 1.12 erases them.

**Time base.** The TPM2 sampling interrupt counts exact milliseconds.
Without it (bootloader 1.0, see below) the polled TPM1 tick is used,
which loses time while the main loop is busy: timers then run slow.
`ADC` stops the sampling interrupt for ~0.8 s, timers wait that long.

## Current measurement

Each output has an ACS712ELCTR-20A Hall sensor (100 mV/A at 5 V, 2.5 V at
0 A). A TPM2 interrupt samples the six sensor channels at 1 kHz. Every
100 ms (5 mains periods) the main loop removes the offset (mean) and
computes per channel:

- the **50 Hz component** (single-bin DFT, `CURRENT`): rejects noise and
  harmonics, the best value for "how much current flows",
- the **true RMS** of the AC part (`CURRENT RMS`): includes harmonics of
  switched-mode loads, but also noise.

Resolution is about 12 mA per ADC step; with sensor noise, expect a floor
of a few 10 mA. Values are at most ~0.2 s old. Sampling pauses for the
few ms of a flash write (relay state) and restarts the window.

**Channels:** measured on the board: the sensors are on AD2..AD7
(PTB2..PTB7). Which channel belongs to which output is still to be
confirmed with a load. The scale does not depend on VDD (about 4.7 V on
this board): the ACS712 is ratiometric and shares VDD with the ADC.

**Finding the channels on another board:** Run `ADC`: sensor outputs show a mean of about half
the ADC range (about 2048 at VDD 5 V) and a small peak-peak value. Switch a
load (a kettle, a heater) on one output and run `ADC` again: that channel's
peak-peak value rises. The last line shows VDD, measured with the internal
bandgap (about +-3 %). If VDD is not 5 V, or the sensor output goes through
a divider, adjust `CURRENT_VREF_MV` / `CURRENT_MV_PER_A`.

**DC currents:** `CURRENT DC` reports the mean minus the zero point of the
sensor, signed. The zero point is learned automatically whenever a relay
is off for a whole 100 ms window (no current can flow through its sensor
then); before that the nominal VDD/2 is assumed, which can be off by up to
about 0.15 A (shown with `?`). `CURRENT ZERO` stores the present readings
of all six sensors as zero points in flash (page 0x1600, kept by updates);
use it with all loads off. Once the zero point is known, `CURRENT RMS`
includes the DC part. Accuracy: about +-30 mA after zeroing, the ACS712
offset drifts a little with temperature.

## Zero-cross switching (OFF)

Switching off an AC load while current flows draws an arc at the relay
contact. The arc burns until the next current zero, and its interference
can make the host drop the USB connection. Since the current of every relay
is measured, the firmware times the OFF pulse so that the contact opens
when (almost) no current flows (`src/zc.c`, `src/zc_plan.c`):

1. The sensor is recorded for 2 mains periods (40 samples at 1 kHz).
2. A 50 Hz DFT gives the phase of the fundamental (integer CORDIC). For
   **sine loads** (heaters, incandescent lamps, motors) its zero crossings
   are the current zeros; the contact opens 0.5 ms before one.
3. **Loads with a rectifier and capacitor** (LED lamps, power supplies) draw
   current only in pulses near the voltage peaks and none in between. The
   samples are folded onto one half period; if the zero of the fundamental
   lies in a current-free gap of at least 3 ms, the middle of that gap is
   the target. Opening anywhere in it draws no arc at all.
4. The pulse starts at  target - margin - delay, where *delay* is the time
   from the start of the coil pulse to the opening of the contact. The TPM2
   interrupt starts the pulse at that moment (timer resolution, us).
5. 1..8 ms after the target the firmware checks whether current still
   flows ("LATE": the contact opened too late).

Zero-cross switching is used for OFF only, and only with at least 50 mA
at 50 Hz; DC loads, no load or no current measurement switch at once as
before. An OFF with zero-cross takes about 0.1 s longer.

Switching ON is not timed: while the relay is open no current flows, so the
mains phase is unknown. Closing onto a cold incandescent lamp at full power
(inrush current, contact bounce) can still disturb USB. A ferrite on the USB
cable close to the board, or a USB isolator (e.g. ADuM3160 module), helps.

**Calibration:** the delay differs a little from relay to relay (data
sheet: max. 10 ms). Uncalibrated relays use 8.0 ms (measured 7.91 ms on the
first board, rounded up: opening a little early is harmless, late is not). With an
AC load connected and switched on, send `ZC CAL <n>`. The relay is switched
nine times (bisection over a test delay D):

- sine load (heater, kettle, plain incandescent lamp): D is too short if
  current flows after the target zero; result to about 0.1 ms,
- load with gaps (dimmer, LED lamp): D is too short if the contact opens
  after the end of the gap; the result is D plus half the gap width, to
  about +-0.5 ms (the gap is known to 1 ms), enough for such loads.

The result is stored in flash and shown by `ZC`. If USB drops during the
calibration, it still finishes; reconnect and check with `ZC`.

`ZC` shows the last attempt: load type (sine / pulses with gap width),
50 Hz amplitude, target, delay, the current after the target (relative to
a reference taken 30..50 ms after the target, while the coil is still on:
the coil current shifts the sensor reading through the shared ground), and
the 40 samples from the start of the coil pulse on. Debug:
`CURRENT TRACE <n>` prints 100 raw samples of a sensor.

## Diagnostics: CPU reset or USB reset?

`DIAG` keeps its data in a RAM block (0x0C00) that the startup code does
not clear, so it survives a CPU reset (not a real power-off):

```
DIAG uptime 12.345 s, last CPU start: power-on (SRS 82)
DIAG unexpected CPU resets 0
DIAG USB bus resets 2, errors 0 (ERRSTAT 00), suspends 0
DIAG 0.000 s  CPU start, cause power-on
DIAG 0.040 s  relay 1 off (direct: no AC load)
...
DIAG 10.211 s  relay 1 off (zero-cross)
DIAG 10.230 s  USB bus reset by host
OK
```

- **CPU reset** (low voltage, watchdog, illegal opcode...): the counter
  "unexpected CPU resets" goes up, a `CPU start` line with the cause
  appears, the uptime starts again and the relays are pulsed into their
  saved state. A power-on reset with the block intact ("RAM kept: no
  power-off") means the supply dipped only briefly.
- **USB reset only**: the CPU keeps running (uptime continues), the host
  resets the bus ("USB bus reset by host"), often after USB errors (CRC,
  bit stuffing: a disturbed bus).

The intended resets (BOOTLOADER, update, NVFIX) are marked and not
counted. `DIAG CLEAR` clears the counters and the log.

## Implementation notes

- Clock: PEE mode, crystal → PLL → 48 MHz, 24 MHz bus (as in NXP AN3560).
- USB RAM 0x1860–0x195F: BDT at 0x1860 (order EP0 IN, EP0 OUT, EP1…), then
  buffers EP0 OUT/IN 32 bytes each, EP1 16, EP2 64, EP3 64.
- EP0 state machine follows the Microchip/Freescale pattern: the SIE sets
  TSUSPEND on SETUP and firmware clears it. During an IN data stage, EP0
  OUT is armed without DTS so that both the status ZLP and an early SETUP
  are accepted. The new address from SET_ADDRESS is applied after the
  status stage.
- CDC interface protocol is 0 (no AT commands). The udev rule also keeps
  ModemManager away from the port.
- 1 ms time base: TPM1 overflow flag, polled. While waiting during a pulse,
  USB keeps being serviced.
- The COP watchdog is switched off in `_sdcc_external_startup()`, before
  RAM initialisation.

## Home Assistant

A simple setup uses `command_line` switches that call `relayctl.py`. For
something more integrated, a small custom integration or an ESPHome-style
serial bridge can talk to the port directly.
