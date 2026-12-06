# GameCube rig Pico

Firmware for the rig's Waveshare RP2350-POE-ETH (RP2350A, W6300 Ethernet,
PoE). It is a standard controller on the console's port 1 and presses the
reset button, both driven from the host over UDP, so tests on the real
console don't need hands.

## Wiring

![Wiring](wiring.svg)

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
LED, so the rig uses GP2-4. Pins are in `config.h`.

## Building

Not part of the main build: the Pico SDK's own CMake project, with the
standard bare-metal Arm GCC (`arm-none-eabi`, Arm GNU Toolchain 14.2 as
Waveshare's examples use) and Pico SDK 2.2.0. Waveshare's W6300 port of
WIZnet's ioLibrary is fetched from their examples repository, pinned.

```sh
export PICO_SDK_PATH=/path/to/pico-sdk      # 2.2.0, with lib/tinyusb
export PICO_TOOLCHAIN_PATH=/path/to/arm-gnu-toolchain-14.2.rel1-x86_64-arm-none-eabi
cmake -S tools/gamecube/rig-pico -B build-rig -G Ninja
ninja -C build-rig
# hold BOOT, plug in USB, copy build-rig/gc_rig.uf2 to the drive that appears
```

The USB port prints its log (`rig: <address>, udp 27900`). It takes an
address over DHCP, else the static one in `config.h`.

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

Core 0 runs the network and the reset pulse.
