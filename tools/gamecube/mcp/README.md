# GameCube MCP server

Gives Claude the console in the test rig: runs a build on it, reads its log,
looks at its screen, presses its buttons. Python's standard library only, and
`ffmpeg` for the screen.

```sh
claude mcp add gamecube -- python3 /path/to/tools/gamecube/mcp/server.py
```

| Tool | |
|---|---|
| `run` | A `.dol` on the console, from whatever it was doing: 30-45 s |
| `log`, `wait_for` | What Swiss and the program print to the USB Gecko |
| `screenshot` | The capture card's picture, several seconds behind |
| `press`, `hold` | The pad in port 1 |
| `power`, `status`, `release` | |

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

## One at a time, and off again

A server takes the console with its first tool that does something, and others
are told who has it. It gives it back on `release`, when unused for
`GC_IDLE_MINUTES`, or when its session ends, and switches it off then if it
had switched it on. If a server dies first, the next one to start does that.
A console that someone else switched on is left on.

The Gecko has one connection too: `rig.py log`, `gdb` and `gccore.py` can't
connect while a server has the console, nor it while they are.
