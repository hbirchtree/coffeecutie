# GameCube MCP server

Gives Claude the console in the test rig: runs a build on it, reads its log,
looks at its screen, presses its buttons, debugs it. Python's standard library only, and
`ffmpeg` for the screen.

```sh
claude mcp add gamecube -- python3 /path/to/tools/gamecube/mcp/server.py
```

| Tool | |
|---|---|
| `run` | A `.dol` on the console, from whatever it was doing: 30-45 s |
| `log`, `wait_for` | What Swiss and the program print to the USB Gecko; `wait_for` (and `run`'s) gives up as soon as the rig's Pico sees a crash |
| `screenshot` | The capture card's picture, several seconds behind |
| `press`, `hold` | The pad in port 1 |
| `debug`, `gdb`, `wait_stop`, `interrupt`, `detach` | gdb on the program, below |
| `core_dump` | Its memory and registers to a file, about 2 min 20 s |
| `power`, `status`, `release` | |
| `files` | Over HTTP only: how to send builds and fetch dumps |

It needs the rig's Pico with its USB Gecko in slot B
(`tools/gamecube/rig-pico`), Swiss set to open its FSP share, and the folder
that FSP shares on this machine. Programs that don't log to a Gecko start too,
but `run` can't tell that they did.

## Settings

From `.gamecube_env`, as `gamecube_control.py` has it: looked for upwards from
the working directory and from here, then in the home directory. The
environment wins.

| | |
|---|---|
| `RIG_HOST` | The rig's Pico |
| `VIDEO_HOST` | The capture, anything `ffmpeg` opens |
| `GC_FSP_DIR` | What FSP shares; `/tmp/fsp_root` |
| `GC_GDB` | `powerpc-eabi-gdb`, else from `PATH` or a `multi_build` upwards of here |
| `GC_IDLE_MINUTES` | Let go of the console after this long unused; 10, 0 for never |
| `GC_POWER` | What switches it on and off, below |

`GC_POWER` is one of, with `homeassistant` when there is a `HASS_TOKEN` and
`none` otherwise:

- `homeassistant`: a switch there. `HASS_HOST`, `HASS_TOKEN`, and
  `HASS_ENTITY` (`switch.gamecube_power`).
- `command`: the shell commands `GC_POWER_ON` and `GC_POWER_OFF`.
- `none`: a person. The rest works when they have switched it on.

Another is a class with `on()` and `off()` in `power.py`. Whether the console
is on comes from the Pico, whatever switches it.

## Over HTTP

For a server that others reach over the network, on a machine that is always on:

```sh
GC_MCP_TOKEN=... server.py --http HOST:8544 --cert cert.pem --key key.pem
claude mcp add --transport http gamecube https://HOST:8544/mcp \
    --header "Authorization: Bearer ..."
```

`GC_MCP_TOKEN` may be in `.gamecube_env` too. Without `--cert` the token goes
over the network in the clear. Paths are then on the server, from a folder that
each session has for itself. `files` has the `curl` commands to send a build
there and fetch a core dump. Their address is a secret of its own, so nobody
needs the token for it, and goes with the session.

Who has the token has gdb, and with that a shell as the server's user, its
settings included. Run it as a user that may do nothing else.

## gdb

For programs that take gdb on a USB Gecko, as BlamGX does. `debug` attaches to
what runs, and `run` with `debug` right as it starts, so that a crash stops in
gdb: `wait_stop` then has the backtrace. `gdb` takes any command; after
`continue` the program runs on between calls, and `interrupt` is Ctrl-C.

`run` keeps its own copy of the `.elf` beside the `.dol`, if the code in both
is the same, so a rebuild doesn't get in the way. Release builds have function
names only.

gdb connects to this server, which passes it on to the Gecko and picks the
log out, so `log` and `wait_for` work as usual. `core_dump` of a program
stopped in gdb leaves it stopped there; of a running one, running. Open the
file with `gccore.py serve`.

## One at a time, and off again

A server, over HTTP a session, takes the console with its first tool that does
something, and others are told who has it. It gives it back on `release`, when unused for
`GC_IDLE_MINUTES`, or when its session ends, and switches it off then if it
had switched it on. If a server dies first, the next one to start does that.
A console that someone else switched on is left on.

The Gecko has one connection too: `rig.py log`, another `gdb` and `gccore.py`
can't connect while a server has the console, nor it while they are.
