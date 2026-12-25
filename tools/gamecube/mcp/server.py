#!/usr/bin/env python3
"""MCP server for the GameCube in the test rig, over stdin and stdout, or HTTP.
See README.md."""

import argparse
import base64
import json
import os
import re
import select
import signal
import sys
import tempfile
import time
from pathlib import Path

from console import Console, ConsoleError
from gdb import GdbError
from power import PowerError
from web import Web

TOOLS = {}


def tool(description, claims=True, **properties):
    """Arguments without a default are required"""
    def add(f):
        required = [n for n, p in properties.items() if "default" not in p]
        TOOLS[f.__name__] = f, claims, {
            "name": f.__name__, "description": description,
            "inputSchema": {"type": "object", "properties": properties,
                            "required": required, "additionalProperties": False}}
        return f
    return add


def text(s):
    return {"type": "text", "text": s}


def excerpt(console, at, lines):
    kept = console.log_from(at).rstrip("\n").split("\n")
    left = len(kept) - lines
    return (f"[{left} earlier lines left out]\n" if left > 0 else "") + "\n".join(kept[-lines:])


NUMBER = {"type": "number"}
WHOLE = {"type": "integer"}
STRING = {"type": "string"}


@tool("Whether the console is on, what runs on it, who has it, where the log is at,"
      " and whether the program has crashed (the rig's Pico watching the USB Gecko for"
      " libogc's exception dump or a gdb stub's fault). Changes nothing.", claims=False)
def status(c):
    c.pump()
    state = c.status()
    g = c.gdb
    state |= {"gdb": "not attached" if not (g and g.attached()) else
              "attached, running" if g.running else "attached, stopped"}
    program = Path(c.program).name if c.program and c.user else c.program
    state |= {"program": program, "ours": c.lock is not None and not c.others,
              "log_position": c.log_end(), "power_control": c.power_name}
    if c.others:
        state["in_use_by"] = c.others
    if (left := c.idle_left()) is not None:
        state["released_when_idle_in_s"] = round(left)
    return [text(json.dumps(state))]


@tool("Runs a GameCube program (.dol) on the real console: puts it in the FSP share,"
      " brings the console to Swiss from whatever it was doing, switching it on if"
      " needed, and starts it. Takes 30-60 s, plus the wait. Returns the program's log"
      " so far, if it logs to the USB Gecko as BlamGX does.",
      dol={**STRING, "description": "Path of the .dol"},
      wait_for={**STRING, "default": "", "description":
                "Regular expression to wait for in its log, e.g. 'fps='"},
      timeout_s={**NUMBER, "default": 60, "description": "How long to wait for that"},
      debug={"type": "boolean", "default": False, "description":
             "Attach gdb as it starts and let it go on, so that a crash stops in gdb"
             " (then `wait_stop`). Needs the .elf of the same build beside the .dol"})
def run(c, dol, wait_for="", timeout_s=60, debug=False):
    at, first, found = c.run(dol, wait_for or None, timeout_s, debug)
    said = f"Running; its log starts at position {at} with: {first}\n"
    if wait_for:
        said += (f"Matched: {found}\n" if found is not None
                 else f"NOT seen in {timeout_s} s: {wait_for}\n")
    return [text(said + "\n" + excerpt(c, at, 60))]


@tool("The console's log: of Swiss and of programs that log to the USB Gecko. Without"
      " `since` the latest lines. It is kept from when this server first used the"
      " console.",
      since={**WHOLE, "default": -1, "description":
             "Only what came after this position, as earlier answers gave it"},
      lines={**WHOLE, "default": 100, "description": "At most this many, the latest"},
      match={**STRING, "default": "", "description": "Only lines with this regular expression"})
def log(c, since=-1, lines=100, match=""):
    c.open_gecko()
    c.pump(0.1)
    kept = c.log_from(max(since, 0)).rstrip("\n").split("\n")
    if match:
        kept = [l for l in kept if re.search(match, l)]
    left = max(0, len(kept) - lines)
    head = f"Now at position {c.log_end()}."
    if left:
        head += f" {left} earlier lines left out."
    return [text(head + "\n\n" + "\n".join(kept[-lines:] if lines > 0 else []))]


@tool("Waits until the log has a line with a regular expression, and returns it. Looks"
      " only at what comes from now on, or after `since`.",
      pattern=STRING,
      timeout_s={**NUMBER, "default": 30},
      since={**WHOLE, "default": -1, "description": "A log position from an earlier answer"})
def wait_for(c, pattern, timeout_s=30, since=-1):
    c.open_gecko()
    at = since if since >= 0 else c.log_end()
    found = c.wait_for(pattern, timeout_s, at, crash=True)
    if found is None:
        raise ConsoleError(f"not seen in {timeout_s} s. The latest:\n" + excerpt(c, at, 15))
    return [text(f"{found}\n(the log is at position {c.log_end()})")]


@tool("What is on the console's screen. The capture runs several seconds behind: after"
      " pressing something, give `after_s` about 6.", claims=False,
      after_s={**NUMBER, "default": 0, "description": "Wait this long first"},
      width={**WHOLE, "default": 1280, "minimum": 160, "maximum": 1920})
def screenshot(c, after_s=0, width=1280):
    c.pump(after_s)
    return [{"type": "image", "mimeType": "image/jpeg",
             "data": base64.b64encode(c.screenshot(width)).decode()}]


@tool("Presses buttons on the pad in port 1, one after another. Join those to press"
      " together: A+START.",
      buttons={"type": "array", "items": STRING, "minItems": 1, "description":
               "A B X Y START Z L R UP DOWN LEFT RIGHT"},
      ms={**WHOLE, "default": 150, "description": "How long each is held"},
      gap_ms={**WHOLE, "default": 350, "description": "Between them"})
def press(c, buttons, ms=150, gap_ms=350):
    c.press(buttons, ms, gap_ms)
    return [text("Pressed " + ", ".join(buttons))]


@tool("Holds the pad's sticks and triggers, buttons too if given, then lets go.",
      x={**NUMBER, "default": 0, "description": "Main stick, -1 left to 1 right"},
      y={**NUMBER, "default": 0, "description": "-1 down to 1 up"},
      c_x={**NUMBER, "default": 0}, c_y={**NUMBER, "default": 0},
      l={**NUMBER, "default": 0, "description": "Left trigger, 0 to 1"},
      r={**NUMBER, "default": 0},
      buttons={"type": "array", "items": STRING, "default": []},
      ms={**WHOLE, "default": 500, "maximum": 60000})
def hold(c, x=0, y=0, c_x=0, c_y=0, l=0, r=0, buttons=(), ms=500):
    from console import BUTTONS
    mask = 0
    for b in buttons:
        if b.upper() not in BUTTONS:
            raise ConsoleError(f"no button {b}")
        mask |= BUTTONS[b.upper()]
    c.hold(ms, buttons=mask, stick=(x, y), c=(c_x, c_y), l=l, r=r)
    return [text(f"Held for {ms} ms")]


STOPS = ("It is stopped until `gdb` is given `continue`, or `detach`.")


def where(c, stops=None):
    g = c.debugger()
    if g.running:
        return "It runs."
    return f"Stopped: {g.stop or 'it was already'}\n{g.command('bt 25')}{STOPS}"


@tool("Attaches gdb to the program that runs on the console, which stops it. What `run`"
      " started is known; for another give its .elf.",
      elf={**STRING, "default": "", "description": "Path of the program's .elf"})
def debug(c, elf=""):
    c.debug(elf or None)
    return [text(where(c))]


@tool("A command as typed in gdb, and what it printed: bt, info registers, break, x/8i"
      " $pc, thread apply all bt. After one that lets the program run (continue, next,"
      " finish) it waits 2 s for it to stop again; if it hasn't, `wait_stop` or"
      " `interrupt`. The console's stub can't write memory or registers. Release builds"
      " have function names only.",
      command=STRING,
      timeout_s={**NUMBER, "default": 20})
def gdb(c, command, timeout_s=20):
    g = c.debugger()
    if g.running:
        raise ConsoleError("it runs: `interrupt` it or `wait_stop` first")
    stops = g.stops
    said = g.command(command, timeout_s)
    if g.running:
        g.wait(lambda: not g.running, 2)
    if not g.attached():
        said += "\nIt is no longer attached."
    elif g.running:
        said += "\nIt runs."
    elif g.stops != stops:
        said += f"\nStopped: {g.stop}"
    return [text(said.strip() or "(nothing printed)")]


@tool("Waits for the program in gdb to stop, at a breakpoint or a crash; its backtrace.",
      timeout_s={**NUMBER, "default": 60})
def wait_stop(c, timeout_s=60):
    g = c.debugger()
    if not g.wait(lambda: not g.running, timeout_s):
        raise ConsoleError(f"still running after {timeout_s} s")
    return [text(where(c))]


@tool("Stops the program in gdb where it is, as Ctrl-C does: at its next frame or log"
      " line.", timeout_s={**NUMBER, "default": 10})
def interrupt(c, timeout_s=10):
    if not c.debugger().interrupt(timeout_s):
        raise ConsoleError(f"it didn't stop in {timeout_s} s: it is busy with something"
                           " that neither draws nor logs")
    return [text(where(c))]


@tool("Takes gdb off the program, which goes on.")
def detach(c):
    g = c.debugger()
    if g.running and not g.interrupt(10):
        raise ConsoleError("it can't be stopped to take gdb off it")
    g.command("detach")
    c.close_gdb()
    return [text("Detached; it goes on")]


@tool("Saves the program's memory (24 MiB) and all threads' registers to a file, in"
      " about 2 min 20 s. It may be running, and then goes on after, or stopped in gdb,"
      " and then stays so. Opened with tools/gamecube/gccore.py serve.",
      path={**STRING, "description": "The file to write"})
def core_dump(c, path):
    return [text(c.core_dump(os.path.abspath(os.path.expanduser(path))))]


@tool("Switches the console on or off, or both. `run` does what it needs of this"
      " itself.", action={**STRING, "enum": ["on", "off", "restart"]})
def power(c, action):
    if action == "restart":
        c.restart()
    else:
        c.switch(action == "on")
    return [text(f"The console is {'off' if action == 'off' else 'on'}")]


@tool("Done with the console: switches it off if this server switched it on, and lets"
      " others have it. Call this when finished.", claims=False)
def release(c):
    return [text(c.release())]


OVER_HTTP = (" This server is on another machine: call `files` first for the curl command that"
             " sends it a build, .dol and .elf, then give `run` the bare file name.")


def add_files_tool():
    @tool("How to send files to this server and fetch them from it, with curl, and which are"
          " here. The other tools' paths are names of these files: send a .dol before `run`,"
          " and its .elf too for gdb; fetch what `core_dump` wrote.", claims=False)
    def files(_):
        """Answered in web.py, which knows the address"""


def answer(console, method, params):
    if method == "initialize":
        return {"protocolVersion": params.get("protocolVersion", "2025-06-18"),
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "gamecube", "version": "0.1"},
                "instructions":
                "The real GameCube in the test rig. `run` a .dol, watch it with `log`,"
                " `wait_for` and `screenshot`, drive it with `press` and `hold`, debug it"
                " with `debug` and `gdb`, and `release` the console when done. To look"
                " into a crash `run` it with debug. One user at a time."
                + (OVER_HTTP if "files" in TOOLS else "")}
    if method == "ping":
        return {}
    if method == "tools/list":
        return {"tools": [t[2] for t in TOOLS.values()]}
    if method == "tools/call":
        f, claims, _ = TOOLS[params["name"]]
        try:
            if claims:
                console.claim()
            content = f(console, **params.get("arguments") or {})
            console.used = time.monotonic()
            return {"content": content}
        except (ConsoleError, GdbError, PowerError, OSError, TypeError, ValueError,
                re.error) as e:
            return {"content": [text(f"{type(e).__name__}: {e}"
                                     if isinstance(e, (TypeError, ValueError, OSError))
                                     else str(e))], "isError": True}
    raise LookupError(method)


def handle(console, line):
    try:
        request = json.loads(line)
    except ValueError:
        return {"jsonrpc": "2.0", "id": None,
                "error": {"code": -32700, "message": "not JSON"}}
    if "id" not in request:
        return None  # a notification
    reply = {"jsonrpc": "2.0", "id": request["id"]}
    try:
        reply["result"] = answer(console, request.get("method"), request.get("params") or {})
    except (LookupError, AttributeError) as e:
        reply["error"] = {"code": -32601, "message": f"no such method or tool: {e}"}
    return reply


def web(console, args):
    token = os.environ.pop("GC_MCP_TOKEN", "")
    if len(token) < 20:
        sys.exit("GC_MCP_TOKEN, what clients log in with, needs at least 20 characters")
    add_files_tool()
    with tempfile.TemporaryDirectory(prefix="gamecube-mcp-files-") as files:
        Web(console, lambda c, message: handle(c, json.dumps(message)),
            lambda name: name in TOOLS and TOOLS[name][1],
            args.http, token, args.files or files, args.cert, args.key).run()


def main():
    ap = argparse.ArgumentParser(description="MCP server for the GameCube in the test rig,"
                                 " over stdin and stdout unless told otherwise")
    ap.add_argument("--http", metavar="ADDRESS:PORT", help="over HTTP at /mcp;"
                    " clients need the token in GC_MCP_TOKEN")
    ap.add_argument("--cert", help="PEM certificate, for HTTPS")
    ap.add_argument("--key", help="its key")
    ap.add_argument("--files", help="folder for what clients send, else a temporary one")
    args = ap.parse_args()
    try:
        console = Console()
    except PowerError as e:
        sys.exit(str(e))
    for s in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, lambda *_: sys.exit())
    console.clean_up()
    waiting = b""
    try:
        if args.http:
            web(console, args)
        while True:
            # The log is taken in meanwhile, and the console let go when idle
            ready, _, _ = select.select(
                [sys.stdin.buffer, *console.sources()], [], [], console.idle_left())
            if console.idle_left() == 0:
                console.release()
            try:
                console.pump()
            except (GdbError, OSError):
                pass  # the next call finds gdb gone
            if sys.stdin.buffer not in ready:
                continue
            data = sys.stdin.buffer.raw.read(65536)
            if not data:
                break
            *lines, waiting = (waiting + data).split(b"\n")
            for line in filter(bytes.strip, lines):
                if (reply := handle(console, line)) is not None:
                    sys.stdout.write(json.dumps(reply) + "\n")
                    sys.stdout.flush()
    except KeyboardInterrupt:
        pass
    finally:
        if console.lock:
            console.release()


if __name__ == "__main__":
    main()
