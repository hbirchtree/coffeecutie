"""The GameCube in the test rig: its Pico (pad, power sense, USB Gecko), the
capture card, and Swiss with the FSP share it runs programs from."""

import contextlib
import fcntl
import os
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import power
from gdb import Gdb, GdbError, same_program

RIG_PORT, GECKO_PORT = 27900, 2828
MAGIC = b"GCR1"
PAD, STATUS, GECKO = 1, 3, 5
ANSWER = 2
BUTTONS = {
    "A": 0x0001, "B": 0x0002, "X": 0x0004, "Y": 0x0008, "START": 0x0010,
    "LEFT": 0x0100, "RIGHT": 0x0200, "DOWN": 0x0400, "UP": 0x0800,
    "Z": 0x1000, "R": 0x2000, "L": 0x4000,
}

LOCK = "/tmp/gamecube-console.lock"
LOG_KEPT = 4 << 20
# Ours in the share, before anything else in Swiss's list
DOL_NAME = "0-mcp-{}.dol"
OURS = re.compile(r"0-mcp-\d+\.dol")
# In the lock's file while a server has the console on: should it die, the
# next one knows to switch it off
LEFT_ON = "[switched it on]"
# Swiss says when it has read its settings, not when its list is up
SWISS_READY = re.compile(r"config_file_read: reading|Config file not found", re.I)
SWISS_STARTS = re.compile(r"GIT Revision|Testing device")
SWISS_LISTS_S = 6
SWISS_DEVICES_S = 2


class ConsoleError(Exception):
    pass


class Crashed(ConsoleError):
    """The rig's Pico saw the program say it crashed"""


def load_env():
    """.gamecube_env, as gamecube_control.py reads it: from here upwards"""
    given = os.environ.get("GAMECUBE_ENV")
    places = [Path(given)] if given else [
        d / ".gamecube_env" for start in (Path.cwd(), Path(__file__).resolve().parent)
        for d in (start, *start.parents)] + [Path.home() / ".gamecube_env"]
    for path in places:
        with contextlib.suppress(OSError):
            for line in path.read_text().splitlines():
                if "=" in line and not line.lstrip().startswith("#"):
                    key, value = line.split("=", 1)
                    os.environ.setdefault(key.strip(), value.strip().strip("'\""))
            return


def axis(v):
    return max(0, min(255, round(128 + v * 127)))


class Console:
    def __init__(self):
        load_env()
        self.power_name, self.power = power.chosen()
        self.idle_s = float(os.environ.get("GC_IDLE_MINUTES", "10")) * 60
        self.lock = None
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.settimeout(0.5)
        self.gecko = None
        self.log, self.log_start = "", 0  # text kept, and where it begins
        self.we_switched_on = False
        self.program = self.elf = None
        self.gdb = None
        self.kept = tempfile.TemporaryDirectory(prefix="gamecube-mcp-")
        self.used = time.monotonic()
        # Over HTTP: whom the lock is held for, and who that is if it isn't
        # the session that asks
        self.user = self.others = None

    # One at a time

    def claim(self):
        self.used = time.monotonic()
        if self.lock:
            return
        held = open(LOCK, "a+")
        try:
            fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            held.seek(0)
            raise ConsoleError(f"the console is in use by {held.read().strip()}") from None
        held.seek(0)
        self.we_switched_on = LEFT_ON in held.read()
        self.lock = held
        self.sign()

    def sign(self):
        self.lock.truncate(0)
        self.lock.write((self.user or f"process {os.getpid()} in {os.getcwd()}") + ", since"
                        f" {time.strftime('%H:%M')}")
        if self.we_switched_on:
            self.lock.write(" " + LEFT_ON)
        self.lock.flush()

    def clean_up(self):
        """Off again, if a server died with it on"""
        with contextlib.suppress(ConsoleError, OSError, power.PowerError):
            if LEFT_ON in Path(LOCK).read_text():
                self.claim()
                self.release()

    def release(self):
        """Off, if it was us who switched it on, and free for others"""
        said = "released"
        if self.we_switched_on:
            try:
                self.switch(False)
                said = "switched off and released"
            except (ConsoleError, power.PowerError) as e:
                said = f"released, but still on: {e}"
        self.close_gecko()
        if self.lock:
            if not self.we_switched_on:
                self.lock.truncate(0)
            self.lock.close()
            self.lock = None
        return said

    def idle_left(self):
        if not self.lock or not self.idle_s:
            return None
        return max(0.0, self.used + self.idle_s - time.monotonic())

    # The rig's Pico

    def send(self, kind, body=b""):
        host = os.environ.get("RIG_HOST")
        if not host:
            raise ConsoleError("RIG_HOST is not set")
        self.udp.sendto(MAGIC + bytes([kind]) + body, (host, RIG_PORT))

    def ask(self, kind, body=b""):
        for _ in range(4):
            self.send(kind, body)
            end = time.monotonic() + 0.5
            while time.monotonic() < end:
                try:
                    data = self.udp.recv(256)
                except TimeoutError:
                    break
                if data[:5] == MAGIC + bytes([kind]):
                    return data
        raise ConsoleError("the rig's Pico doesn't answer")

    def status(self):
        data = self.ask(STATUS)
        on, plugged, rumble, _, polls, since, errors = struct.unpack_from("<4BIII", data, 5)
        return {"on": bool(on), "pad_plugged": bool(plugged), "rumble": bool(rumble),
                "pad_polls": polls, "ms_since_poll": since, "pad_errors": errors,
                # Firmware from before it looked for crashes leaves it out
                "crashed": len(data) > 21 and bool(data[21])}

    def pad(self, buttons=0, stick=(0.0, 0.0), c=(0.0, 0.0), l=0.0, r=0.0):
        self.send(PAD, struct.pack(
            "<H6B", buttons, axis(stick[0]), axis(stick[1]), axis(c[0]), axis(c[1]),
            round(max(0.0, min(1.0, l)) * 255), round(max(0.0, min(1.0, r)) * 255)))

    def hold(self, ms, **state):
        """The Pico lets go by itself after a second without word"""
        end = time.monotonic() + ms / 1000
        while (left := end - time.monotonic()) > 0:
            self.pad(**state)
            self.pump(min(0.1, left))
        self.pad()

    def press(self, names, ms=150, gap_ms=350):
        """One after another; several at once as A+START"""
        masks = []
        for name in names:
            mask = 0
            for part in name.upper().split("+"):
                if part not in BUTTONS:
                    raise ConsoleError(f"no button {part}: {', '.join(BUTTONS)}")
                mask |= BUTTONS[part]
            masks.append(mask)
        for mask in masks:
            self.hold(ms, buttons=mask)
            self.pump(gap_ms / 1000)

    # The log, off the Gecko

    def open_gecko(self):
        if self.gecko:
            return
        self.ask(GECKO, bytes([ANSWER]))  # it only listens after a restart
        try:
            self.gecko = socket.create_connection(
                (os.environ["RIG_HOST"], GECKO_PORT), timeout=3)
        except OSError:
            raise ConsoleError("the Gecko's port is taken: is gdb or rig.py log"
                               " still connected?") from None
        self.gecko.settimeout(0)
        self.pump(0.4)  # what it kept from before

    def close_gecko(self):
        self.close_gdb()
        if self.gecko:
            self.gecko.close()
            self.gecko = None

    def sources(self):
        """What to read from, for who waits by select()"""
        found = [self.gecko] if self.gecko else []
        return found + (self.gdb.sources() if self.gdb else [])

    def take(self, ready):
        for source in ready:
            if source is not self.gecko:
                try:
                    self.gdb.ready(source)
                except (GdbError, OSError):
                    self.close_gdb()
                    raise
                return  # what there is to read may be another now
            try:
                data = self.gecko.recv(65536)
            except (TimeoutError, BlockingIOError):
                continue
            except OSError:
                data = b""
            if data == b"":
                self.close_gecko()
            elif self.gdb and self.gdb.attached():
                self.gdb.from_console(data)
            else:
                self.keep(data)

    def pump(self, seconds=0.0, until=lambda: False):
        """Takes in the log, and serves gdb, for that long or until then; every
        wait goes through here"""
        end = time.monotonic() + seconds
        while not until():
            left = max(0.0, end - time.monotonic())
            sources = self.sources()
            if not sources:
                time.sleep(left)
                return
            ready, _, _ = select.select(sources, [], [], left)
            if not ready:
                return
            self.take(ready)

    def keep(self, data):
        # An SD card probe of the slot comes out as ff
        text = data.replace(b"\xff", b"").decode("utf-8", "replace")
        self.log += text.replace("\r\n", "\n").replace("\r", "\n")
        if extra := len(self.log) - LOG_KEPT:
            if extra > 0:
                self.log = self.log[extra:]
                self.log_start += extra

    def log_end(self):
        return self.log_start + len(self.log)

    def log_from(self, at):
        return self.log[max(0, at - self.log_start):]

    def wait_for(self, pattern, seconds, at, crash=False):
        """The line it matches in, or None; at: where in the log to begin.
        crash: raises Crashed as soon as the Pico has seen a crash"""
        pattern = re.compile(pattern) if isinstance(pattern, str) else pattern
        end = time.monotonic() + seconds
        asked = 0.0
        while True:
            if crash and time.monotonic() - asked >= 1.0:
                asked = time.monotonic()
                if self.status()["crashed"]:
                    self.pump(0.5)  # the rest of its dump
                    tail = "\n".join(self.log_from(at).splitlines()[-30:])
                    raise Crashed("it crashed, as the rig's Pico saw from what it sent."
                                  " The log ends:\n" + tail)
            text = self.log_from(at)
            # To the line's end, unless nothing more comes
            if m := pattern.search(text):
                if "\n" not in text[m.end():]:
                    self.pump(0.2)
                    text = self.log_from(at)
                first = text.rfind("\n", 0, m.start()) + 1
                return text[first:].split("\n", 1)[0]
            if time.monotonic() >= end:
                return None
            self.pump(min(0.1, max(0.0, end - time.monotonic())))

    # Power

    def switch(self, on):
        if self.status()["on"] == on:
            return
        (self.power.on if on else self.power.off)()
        end = time.monotonic() + 10
        while self.status()["on"] != on:
            if time.monotonic() > end:
                raise ConsoleError(f"{self.power_name} did it, but the console is"
                                   f" still {'off' if on else 'on'}")
            self.pump(0.3)
        self.we_switched_on = on
        if self.lock:
            self.sign()
        if not on:
            self.program = None

    def restart(self):
        self.switch(False)
        self.pump(3)
        self.switch(True)

    # The screen

    def screenshot(self, width=1280):
        url = os.environ.get("VIDEO_HOST")
        if not url:
            raise ConsoleError("VIDEO_HOST is not set")
        try:
            done = subprocess.run(
                ["ffmpeg", "-loglevel", "error", "-live_start_index", "-1", "-i", url,
                 "-frames:v", "1", "-vf", f"scale={width}:-2", "-f", "image2",
                 "-c:v", "mjpeg", "-q:v", "4", "-"],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        except subprocess.TimeoutExpired:
            raise ConsoleError("no picture from the capture card in 20 s") from None
        if not done.stdout:
            raise ConsoleError(f"no picture: {done.stderr.decode()[-300:]}")
        return done.stdout

    # Programs

    def to_swiss(self):
        """Swiss starting up, with its list read anew"""
        at = self.log_end()
        self.close_gdb()
        if self.program and self.status()["on"]:
            # What gdb sends to kill it, stopped first if it runs: it goes back
            # to Swiss by itself. From its crash screen Z does that
            self.send_gecko(b"\x03+$k#6b")
            if not self.wait_for(SWISS_STARTS, 5, at):
                self.press(["Z"])
            if self.wait_for(SWISS_STARTS, 5, at) and self.wait_for(SWISS_READY, 20, at):
                return
        at = self.log_end()
        if self.status()["on"]:
            self.restart()
        else:
            self.switch(True)
        if not self.wait_for(SWISS_READY, 60, at):
            raise ConsoleError("Swiss didn't come up, or doesn't log to the Gecko")

    def share(self, dol):
        """A name of its own each time, as Swiss and the FSP server remember
        a file's size and Swiss the last file it ran"""
        folder = Path(os.environ.get("GC_FSP_DIR", "/tmp/fsp_root"))
        if not folder.is_dir():
            raise ConsoleError(f"{folder}, what FSP shares (GC_FSP_DIR), isn't there")
        for old in folder.iterdir():
            if OURS.fullmatch(old.name):
                old.unlink()
        name = DOL_NAME.format(int(time.time()))
        shutil.copyfile(dol, folder / name)
        # Folders come first in Swiss's list, below the way up
        return name, 1 + sum(p.is_dir() for p in folder.iterdir())

    def run(self, dol, wait_for=None, seconds=60, debug=False):
        dol = Path(dol).expanduser().resolve()
        if dol.suffix.lower() != ".dol" or not dol.is_file():
            raise ConsoleError(f"{dol} isn't a .dol file")
        # As they are now, whatever gets built meanwhile
        elf, self.elf = dol.with_suffix(".elf"), None
        if elf.is_file() and same_program(dol, elf):
            self.elf = Path(self.kept.name) / elf.name
            shutil.copyfile(elf, self.elf)
        elif debug:
            raise ConsoleError(f"to debug it, {elf} has to be there, of the same build")
        self.open_gecko()
        name, down = self.share(dol)
        self.to_swiss()
        self.program = None
        self.pump(SWISS_LISTS_S)
        # It may stand on the file it ran last. Choosing the device again, it
        # is at the top: to the bar, its first icon, the same device
        self.press(["B", "A"])
        self.pump(SWISS_DEVICES_S)
        self.press(["A"])
        self.pump(SWISS_LISTS_S)
        at = self.log_end()
        self.press(["DOWN"] * down + ["A"])
        first = self.wait_for(r"\S", 25, at)
        if first is None:
            raise ConsoleError(
                f"{name} didn't log anything in 25 s. Either it doesn't log to a USB"
                " Gecko and runs, or Swiss showed something else: take a screenshot")
        self.program = str(dol)
        if debug:
            self.debug()
            self.gdb.command("continue")
        found = self.wait_for(wait_for, seconds, at, crash=True) if wait_for else None
        return at, first, found

    # gdb

    def send_gecko(self, data):
        self.gecko.settimeout(2)
        self.gecko.sendall(data)
        self.gecko.settimeout(0)

    def close_gdb(self):
        if self.gdb:
            self.gdb.close()
            self.gdb = None

    def debug(self, elf=None, seconds=30):
        """gdb on what runs, which stops"""
        if self.gdb and self.gdb.attached():
            return
        self.close_gdb()
        if elf:
            elf = Path(elf).expanduser().resolve()
            if not elf.is_file():
                raise ConsoleError(f"{elf} isn't there")
            if self.program and not same_program(self.program, elf):
                raise ConsoleError(f"{elf} isn't the program that runs")
        elif not (elf := self.elf):
            raise ConsoleError("which .elf is it? Only of what `run` started, with the"
                               " .elf beside the .dol, is that known")
        if not self.status()["on"]:
            raise ConsoleError("the console is off")
        self.open_gecko()
        self.gdb = Gdb(elf, self.pump, self.send_gecko, self.keep)
        try:
            self.gdb.connect(seconds)
        except GdbError as e:
            self.close_gdb()
            raise ConsoleError("the program didn't let gdb in. It has to draw frames or"
                               f" log, and to take gdb on a USB Gecko. gdb said: {e}") from None

    def debugger(self):
        if not (self.gdb and self.gdb.attached()):
            raise ConsoleError("gdb isn't attached: `debug` first")
        return self.gdb

    def core_dump(self, path):
        """Of what runs, which then goes on, or of what is stopped in gdb"""
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        import gccore

        stopped = bool(self.gdb and self.gdb.attached())
        if stopped and self.gdb.running:
            raise ConsoleError("it runs in gdb: `interrupt` first")
        self.open_gecko()
        self.pump(0.1)
        # gdb is silent while the program is stopped: its line is free
        stub = gccore.Stub(self.gecko)
        try:
            said = gccore.save(stub, path, stay=stopped)
            if stopped and self.gdb.thread:
                stub.ask(self.gdb.thread)
        finally:
            self.gecko.settimeout(0)
            self.keep(stub.data)
        return said
