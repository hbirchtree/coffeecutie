# BlamGX

Halo map viewer for the GameCube, for Xbox maps. With `ui.map` on the disc it
starts in a menu; without, it loads the server's map when the disc has it,
else `bloodgulch.map`, whichever map that file actually is.

Build it with:

```sh
./cb build console:powerpc-eabi:cube:rel/BlamGX
```

Without `:rel` it is a debug build, at about half the frame rate.

## 1. Prepare the map

Run the Xbox map, compressed or already inflated, through `MapTranscode`,
which every `./cb build` produces as a host tool:

```sh
T=multi_build/host-x64-linux-native/bin/MapTranscode
$T /mnt/blam/xbox/b30.map --target Gekko --gx-vertices --jobs 16 \
    --output-map out/bloodgulch.map
```

- The output files must not exist yet.
- `--gx-vertices` makes loading faster; a map written with it can only be read
  by BlamGX. Maps written by an older MapTranscode still load, but their
  bipeds stand unposed: transcode them again.

## 2. Put it on a disc

Put the map in the build's assets folder, then
build. Everything in it goes onto the disc folder and the `.gcm`, and changes
to it are picked up by the next build:

```sh
A=multi_build/console-powerpc-eabi-cube/examples/blam/gx-bsp/BlamGX_assets
mkdir -p $A && cp out/bloodgulch.map $A/
./cb build console:powerpc-eabi:cube/BlamGX
```

The disc ends up in `multi_build/console-powerpc-eabi-cube/packaged/gamecube/`:
`BlamGX.gcm` to boot directly, and the `BlamGX/` folder for Dolphin.

Run it in Dolphin. MMU emulation is required:

```sh
P=multi_build/console-powerpc-eabi-cube/packaged/gamecube/BlamGX
DVD_DIR=$P/sys/main.dol .github/tests/dolphin/dolphin.sh \
    multi_build/console-powerpc-eabi-cube/bin/BlamGX.elf \
    -C Dolphin.Core.MMU=True
```

In Dolphin's GUI, tick **Config > Advanced > Enable MMU** and open the `.gcm`.

## 3. Join a server

The GameCube joins BlamGraphics servers through `BlamGCGateway`, which runs on
a PC and needs a broadband adapter on the console. The server must run the
same map, from the Xbox version, before transcoding.

Start a server and the gateway (both built by the desktop target):

```sh
D=desktop:x86_64-buildroot-linux-gnu:multi
./cb build $D/BlamGraphics && ./cb build $D/BlamGCGateway

./cb run $D/BlamGraphics -- <assets> /mnt/blam/xbox/bloodgulch.map \
    --listen 0.0.0.0:27105
./cb run $D/BlamGCGateway -- --port 27790 --server 127.0.0.1:27105
```

Add `gateway.txt` to the assets folder next to the map, and build again. It
names the gateway, as the console reaches it, and optionally the server, as
the gateway reaches it:

```
192.168.1.20:27790 127.0.0.1:27105
```

Without a server, the gateway's `--server` is used. Without `gateway.txt`, the
viewer stays offline.

Once joined, Z switches between flying and walking. Walking, the server moves
the body and fires its weapons:

| Control | Walking |
|---------|---------|
| Left stick | walk |
| C-stick | look |
| R | fire |
| L | throw a grenade |
| A | reload, pick up, use |
| B | melee |
| X | jump |
| Y | swap weapons |

Weapons, impacts, explosions and the background make sound. Their samples
stream out of the mapped map file as they play, so the map stays mapped.

The console gets its address over DHCP. In Dolphin, use the HLE broadband
adapter, and point `gateway.txt` at the PC's LAN address rather than
`127.0.0.1`:

- GUI: **Config > GameCube > Device Settings > SP1: Broadband Adapter (HLE)**
- Command line:

```sh
DVD_DIR=$P/sys/main.dol .github/tests/dolphin/dolphin.sh \
    multi_build/console-powerpc-eabi-cube/bin/BlamGX.elf \
    -C Dolphin.Core.MMU=True -C Dolphin.Core.SerialPort1=12
```

## Menu and launch arguments

With `ui.map` (transcoded like the others) next to the maps, BlamGX starts in
a menu over it, with its title music. **Connect** joins through `gateway.txt`,
loading the server's map; **Freecam** lists the maps and loads one with no
network. In play, Start goes back to the menu.

Picking one runs BlamGX again with arguments, so the next map starts in clean
memory. It runs again from what is in memory (the code is never written, and
a copy of the data is kept from startup), so it works however it was booted.

The same arguments can be given at boot, as Swiss reads them from a
`BlamGX.cli` next to the DOL, one per line:

| Argument | |
|---|---|
| `--menu`, `--connect`, `--freecam` | what to do; the menu if `ui.map` is there, else connect |
| `--map NAME` | the map, `NAME` or `NAME.map` |
| `--server ADDRESS:PORT` | the server, over `gateway.txt`'s |

## Without a disc

Booted without one (say a DOL from Swiss), asset paths resolve to a `BlamGX`
folder on the SD card instead, so BlamGX finds its files there: the map,
`loading.tpl` and `gateway.txt`, as they are in the disc's `files/`. An SD2SP2
is tried first, then an adapter in either memory card slot.

## Scripted input

`plug_to_dtm.py` turns a dummy plug's `controller_button` and
`controller_axis` events into a Dolphin input movie, played with `-m`. Plug
times become pad polls at `--polls-per-second`, an estimate, so allow some
slack around them:

```sh
examples/blam/gx-bsp/plug_to_dtm.py --game-id ID-BlamGX plug.json walk.dtm
```

Dolphin's GUI build plays movies; `dolphin-emu-nogui` ignores `-m` unless
patched to start playback before booting.
