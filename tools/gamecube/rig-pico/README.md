# GameCube rig Pico

Firmware for the rig's Waveshare RP2350-POE-ETH (RP2350A, W6300 Ethernet,
PoE). It is a standard controller on the console's port 1 and presses the
reset button, both driven from the host over UDP, so tests on the real
console don't need hands. In memory card slot B it is a USB Gecko, for logs
and gdb over TCP.

## Wiring

![Wiring](wiring.svg)

How it sits on a breadboard (30 rows, A-E and F-J, the module across the
middle), drawn by `breadboard.py`:

![Breadboard](breadboard.svg)

### Parts

| Part | Count | For |
|---|---|---|
| Waveshare RP2350-POE-ETH | 1 | the rig; power it by PoE or its USB-C, never from the console |
| PoE switch or injector, Ethernet cable | 1 | power and network |
| Controller port breakout | 1 | port 1: data, 3.43 V, ground; go by the pin numbers on it, the wire colours vary |
| 4-channel EL817 optocoupler board | 1 | reset; a channel with a 270 Ω (`271`) input resistor |
| GC2SD Gen2 SD-to-slot adapter | 1 | slot B, for the USB Gecko |
| microSD breakout (microSD card shaped, pins out on a cable or header) | 1 | in the GC2SD, wired to the Pico |
| 10 kΩ resistor | 1 | console-on sense |
| 47 Ω resistor (22-47 Ω) | 1 | DAT0, tames the edge into the console |
| Breadboard, 30 rows | 1 | |
| Jumper wires | about 10 | |

The pad and reset alone need only the first four and the 10 kΩ.

The reset button is a tact switch on the console's front board, behind the
RESET button: solder the optocoupler's output across its legs. Find its
ground leg by continuity to the controller port's pin 3 or 4.

```
 Waveshare RP2350-POE-ETH                     GameCube
 (powered by PoE, never by the console)

                                   ┌───────── controller port 1 (breakout)
                                   │
 GP2  ─────────────────────────────┼──  2  data (console pulls it up to 3.43 V)
                         10 kΩ     │
 GP4  ─────────────────/\/\/\──────┼──  6  3.43 V: console on
                                   │    1  5 V rumble          not connected
 GND  ─────────────────────────────┼──  3  GND
                                   └──  4  GND

                       ┌──── EL817 board, a switch channel (270 Ω on its input)
                       │
 GP3  ─────────────────┤ IN               C ├──── reset button, the side
                       │                    │     that isn't ground
 GND  ─────────────────┤ GND              E ├──── reset button, ground side
                       └──────
```

- Data: straight to GP2. The Pico only ever pulls the line low or lets go of
  it (open drain), so it never pushes 3.3 V against the console's 3.43 V
  pull-up, and that pull-up limits the current into an unpowered Pico. A
  series resistor would hold the low level up against the pull-up; keep any
  to 100 Ω or less. Check the breakout with a meter: each pin should read
  about 0 Ω to its terminal.
- Console on: the port's 3.43 V supply through 10 kΩ, read on GP4 (pulled
  down), reported by `status`.
- Ground: the Pico's ground to the port's pin 3 or 4. That's the only supply
  pin it shares; leave 5 V and 3.43 V off the Pico's rails.
- Reset: a switch channel of the rig's 4-channel EL817 board, the ones with
  270 Ω (`271`) on their inputs. GP3 goes straight to the input: about 8 mA,
  and EL817 C passes 200-400 % of it. Its transistor goes across the reset
  button, collector to the side that measures a few volts against ground when
  the console is on. Leave any output-side VCC / pull-up pin unconnected: the
  console holds the switch up itself. The 4.7 kΩ (`472`) power-LED channels
  aren't used.
- Power stays with the Zigbee socket for now.

GP16-21 are the W6300's, GP23 PoE detect, GP24 USB detect and GP25 the RGB
LED, so the rig uses GP2-4, and for the Gecko GP6-13. Pins are in `config.h`.

### USB Gecko

Through a GC2SD Gen2 in slot B with a microSD breakout in it, four wires:

| Breakout | Pico | |
|---|---|---|
| CLK | GP10 | clock |
| CMD (DI, MOSI) | GP12 | data from the console |
| DAT0 (DO, MISO) | GP13, through 47 Ω | data to the console |
| GND | GND | |

Leave the breakout's other pins alone, VDD above all. GP6-9 and GP11 carry
signals inside the Pico: nothing may be connected to them. Power the Pico
before the console.

The slot's CS doesn't reach the breakout: the GC2SD's `A32S` chip is an OR
gate that holds CMD high while the slot isn't selected, and the breakout's
CS is ground. `exi_frame` tells the end of a transfer from that.

### As a card in slot B

A board of its own in the slot instead of the GC2SD gets the slot's CS, and
no OR gate making the data late. Built with `-DRIG_CARD=ON` the firmware is
for that, with the pins placed so the traces run straight to the card edge:

| Slot pin | Pico | |
|---|---|---|
| 11 | GP14 | clock |
| 9 | GP13 | CS |
| 5 | GP10 | data from the console |
| 7 | GP12, through 47 Ω | data to the console |
| 2, 10 | GND | |

Pins 1 and 12 are joined on the card, which tells the console it's there.
There is no such board yet, so this hasn't been on a console:
`test_gecko_pio.py --card` checks its timing.

## Building

Not part of the main build: the Pico SDK's own CMake project. It needs
`cmake` (3.13 or newer), `ninja`, `git`, `python3` and a host C/C++ compiler
for the SDK's own tools, plus the two below. Waveshare's W6300 port of
WIZnet's ioLibrary is fetched from their examples repository, pinned, and the
SDK builds `picotool` itself when there isn't one installed.

- **Arm GNU Toolchain 14.2.rel1**, bare-metal (`arm-none-eabi`), as Waveshare's
  examples use. Other hosts' builds are on
  [Arm's download page](https://developer.arm.com/downloads/-/arm-gnu-toolchain-downloads).
- **Pico SDK 2.2.0**, with its `tinyusb` submodule for the USB log.

```sh
mkdir -p ~/pico && cd ~/pico
curl -LO https://developer.arm.com/-/media/Files/downloads/gnu/14.2.rel1/binrel/arm-gnu-toolchain-14.2.rel1-x86_64-arm-none-eabi.tar.xz
tar xf arm-gnu-toolchain-14.2.rel1-x86_64-arm-none-eabi.tar.xz
git clone --branch 2.2.0 --depth 1 https://github.com/raspberrypi/pico-sdk
git -C pico-sdk submodule update --init --depth 1 lib/tinyusb
```

Then, from the repository:

```sh
export PICO_SDK_PATH=~/pico/pico-sdk
export PICO_TOOLCHAIN_PATH=~/pico/arm-gnu-toolchain-14.2.rel1-x86_64-arm-none-eabi
cmake -S tools/gamecube/rig-pico -B build-rig -G Ninja
ninja -C build-rig
```

To flash it, hold BOOT on the board while plugging it into USB, and copy
`build-rig/gc_rig.uf2` to the drive that appears; it restarts by itself.
The USB port prints its log (`rig: <address>, udp 27900`). It takes an
address over DHCP, else the static one in `config.h`.

`test_gecko_pio.py` checks the USB Gecko's PIO timing against a simulated
console, without any of the above.

## The LED

The board's RGB LED is off while the console is off, green while it is on,
blue while gdb is attached through the Gecko, yellow while gdb has the
program stopped and red once the program has crashed. It blinks as Gecko bytes
go by.

A crash is told from what any libogc program sends over the Gecko while the
Pico answers: libogc's exception dump (" Exception (DSI) occurred!"), or its
gdb stub stopping on SIGSEGV, SIGBUS, SIGILL or SIGFPE. `rig.py status` shows
it as `crashed`, until the next program asks for the Gecko, the console goes
off or `reset` is pressed. A program that hangs, or crashes without a word,
isn't caught. If green shows as red, the
LED wants its colours in the other order: `RGB()` in `led.c`.

## Driving it

`rig.py` speaks `protocol.h` (UDP 27900):

```sh
tools/gamecube/rig-pico/rig.py 192.168.1.230 status
tools/gamecube/rig-pico/rig.py 192.168.1.230 reset
tools/gamecube/rig-pico/rig.py 192.168.1.230 press A
tools/gamecube/rig-pico/rig.py 192.168.1.230 stick 0 1 --ms 2000
tools/gamecube/rig-pico/rig.py 192.168.1.230 play walk.json
```

`play` replays a dummy plug's controller events as they happen, mapped as
`examples/blam/gx-bsp/plug_to_dtm.py` maps them for Dolphin. The pad goes back
to rest after a second without a packet. `plug off` stops answering the
console, as if the controller were pulled out.

## How the pad works

Joybus runs on one line: each bit starts with the line pulled low, 1 µs for
a 1 and 3 µs for a 0 in a 4 µs bit, and a message ends with a stop bit. The
console sends a command; a controller answers about 2 µs after its stop bit.
`joybus.pio` samples each bit 2.25 µs after its falling edge and sends with
the line's direction, 4 PIO cycles per µs. Core 1 answers:

| Command | Reply |
|---|---|
| `0x00`, `0xFF` (what's there, reset) | `09 00 03`: a standard controller |
| `0x41` (origin), `0x42 00 00` (recalibrate) | 10 bytes: buttons up, sticks at 128 |
| `0x40 mm rr` (poll, mode 3) | 8 bytes: buttons, sticks, C-stick, triggers |

Core 0 runs the network, the Gecko's bytes and the reset pulse.

## The Gecko

`gecko.pio` is [pico-gecko](https://github.com/buddyjojo/pico-gecko)'s PIO
programs (MIT, `LICENSE.pico-gecko`), barely changed, and runs the
Pico at the 250 MHz they are timed for. Its bytes are on TCP 2828 instead of
USB, one client at a time; the console's latest 16 KiB wait for one.

It starts listening only: GP13 is an input and every transfer the console
makes in the slot is recorded. That shows whether the wiring works before
anything drives the bus.

```sh
rig.py HOST gecko            # counts and the latest transfers, in hex
rig.py HOST gecko answer     # be a USB Gecko, until the Pico restarts
rig.py HOST gecko listen     # and back
rig.py HOST log              # what the console sends (or nc HOST 2828)
powerpc-eabi-gdb BlamGX.elf -ex 'target remote HOST:2828'
```

On the console that's slot 1 to libogc: `usb_isgeckoalive(1)`,
`CON_EnableGecko(1, false)`, `DEBUG_Init(GDBSTUB_DEVICE_USB, 1)`.

- Swiss logs to it too, when the Pico answers before it starts. Its SD card
  check of slot B shows up as a run of `FF` bytes, which `log` leaves out.
- Only the fastest EXI clock works ("32 MHz"), which is what libogc uses.
- As in pico-gecko, `usb_checkrecv()` always says yes; reading tells whether
  there was anything.
- The recorded transfers are whole only at that clock; slower ones, as of an
  SD card probe, come out in pieces.
- `gecko answer` again gets the programs back in step, should some other
  software's transfers have thrown them off.

`test_gecko_pio.py` runs the PIO programs against a simulated console.
