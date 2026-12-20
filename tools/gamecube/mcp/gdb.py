"""gdb on the console's program. gdb connects here instead of to the Gecko: so
the log it gets in between goes on into ours."""

import glob
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
from pathlib import Path

PACKET = re.compile(rb"\$([^$#]*)#[0-9a-fA-F]{2}", re.S)
LOG_PACKET = re.compile(rb"O(?:[0-9a-fA-F]{2})+")
THREAD_CHOICE = re.compile(rb"\$(Hg[-0-9a-fA-F]+)#")
RESULT = re.compile(r"(\d+)\^(\w+)(.*)")
STREAM = re.compile(r'([~&])"(.*)"')
ESCAPE = re.compile(r"\\([0-7]{3}|.)")
ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "e": "\033"}


class GdbError(Exception):
    pass


def find_gdb():
    if given := os.environ.get("GC_GDB"):
        return given
    name = "powerpc-eabi-gdb"
    if found := shutil.which(name):
        return found
    for d in (*Path(__file__).resolve().parents, Path.cwd(), *Path.cwd().parents):
        if found := glob.glob(f"{d}/multi_build/compilers/gamecube-powerpc-eabi/*/bin/{name}"):
            return found[0]
    raise GdbError(f"no {name}: set GC_GDB to it")


def same_program(dol, elf):
    """Whether the code in both is the same"""
    d, e = Path(dol).read_bytes(), Path(elf).read_bytes()
    if e[:6] != b"\x7fELF\x01\x02":
        return False
    words = struct.unpack_from(">54I", d, 0)  # offsets, addresses and sizes of 18
    parts = [(words[18 + i], d[words[i]:words[i] + words[36 + i]]) for i in range(18)]
    first, = struct.unpack_from(">I", e, 28)
    size, count = struct.unpack_from(">HH", e, 42)
    compared = 0
    for i in range(count):
        kind, at, address, _, length, _, flags, _ = struct.unpack_from(
            ">8I", e, first + i * size)
        if kind != 1 or not flags & 1 or not length:
            continue
        for start, data in parts:
            if start <= address < start + len(data):
                # A part may end on padding, or within the segment
                there = data[address - start:][:length]
                if e[at:at + len(there)] != there:
                    return False
                compared += len(there)
    return compared > 0


def unescape(s):
    def one(m):
        c = m[1]
        return chr(int(c, 8)) if len(c) == 3 else ESCAPES.get(c, c)
    return ESCAPE.sub(one, s).encode("latin1", "replace").decode("utf-8", "replace")


class Gdb:
    """Everything that waits does so in `pump`, the console's, which calls
    from_console, from_gdb and from_process as there is something"""

    def __init__(self, elf, pump, send, log):
        self.pump, self.send, self.log = pump, send, log
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.conn = None
        self.incoming = b""
        self.thread = b""  # gdb's last choice of one, for who borrows the stub
        self.output, self.lines = [], b""
        self.number, self.results = 0, {}
        self.running, self.stop, self.stops = False, "", 0
        self.process = subprocess.Popen(
            [find_gdb(), "-nx", "-q", "--interpreter=mi3", str(elf)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            start_new_session=True)
        os.set_blocking(self.process.stdout.fileno(), False)

    def connect(self, seconds):
        for c in ("set pagination off", "set confirm off", "set width 0",
                  "set architecture powerpc:750",
                  # The program may take this long to look for gdb
                  f"set remotetimeout {int(seconds)}"):
            self.command(c)
        self.command(f"target remote 127.0.0.1:{self.listener.getsockname()[1]}",
                     seconds + 5)
        self.command("set remotetimeout 5")

    def attached(self):
        return self.conn is not None

    def close(self):
        """Without a word to the program"""
        self.process.kill()
        self.process.wait()
        for s in (self.conn, self.listener):
            if s:
                s.close()
        self.conn = None

    # What there is to read

    def sources(self):
        if not self.conn:
            waiting = [self.listener] if self.listener.fileno() >= 0 else []
        else:
            waiting = [self.conn]
        return waiting + [self.process.stdout]

    def ready(self, source):
        if source is self.listener:
            self.conn, _ = self.listener.accept()
            self.listener.close()
        elif source is self.conn:
            data = self.conn.recv(65536)
            if not data:  # detached, or gone
                self.conn.close()
                self.conn = None
                self.running = False
                return
            for m in THREAD_CHOICE.finditer(data):
                self.thread = m[1]
            self.send(data)
        else:
            self.from_process()

    def from_console(self, data):
        self.incoming += data
        while self.incoming:
            at = self.incoming.find(b"$")
            outside = self.incoming if at < 0 else self.incoming[:at]
            if outside:
                acks = bytes(c for c in outside if c in b"+-")
                if acks:
                    self.conn.sendall(acks)
                self.log(bytes(c for c in outside if c not in b"+-"))
                self.incoming = self.incoming[len(outside):]
                continue
            m = PACKET.match(self.incoming)
            if not m:
                again = self.incoming.find(b"$", 1)
                if again < 0:
                    return  # the rest is to come
                self.incoming = self.incoming[again:]  # that one's end got lost
                continue
            self.incoming = self.incoming[m.end():]
            if LOG_PACKET.fullmatch(m[1]):
                self.log(bytes.fromhex(m[1][1:].decode()))
            else:
                self.conn.sendall(m[0])

    def from_process(self):
        data = self.process.stdout.read()
        if data == b"":
            self.running = False
            raise GdbError("gdb ended")
        *lines, self.lines = (self.lines + (data or b"")).split(b"\n")
        for line in lines:
            self.line(line.decode("utf-8", "replace").rstrip("\r"))

    def line(self, line):
        if m := STREAM.fullmatch(line):
            self.output.append((m[1], unescape(m[2])))
        elif m := RESULT.fullmatch(line):
            self.results[int(m[1])] = m[2], m[3]
            if m[2] == "running":
                self.running = True
        elif line.startswith("*running"):
            self.running = True
        elif line.startswith("*stopped"):
            self.running = False
            self.stops += 1
            get = lambda k: m[1] if (m := re.search(rf'[,{{]{k}="([^"]*)"', line)) else ""
            self.stop = " ".join(filter(None, (
                get("reason") or "stopped", get("signal-name"), get("signal-meaning"),
                get("bkptno") and f"breakpoint {get('bkptno')}",
                f"at {get('addr')} in {get('func') or '?'}")))

    # What to have it do

    def wait(self, until, seconds):
        self.pump(seconds, until)
        return until()

    def command(self, text, seconds=20):
        """One as typed in gdb; what it printed"""
        self.output = []
        self.number += 1
        me = self.number
        quoted = text.replace("\\", "\\\\").replace('"', '\\"')
        self.process.stdin.write(
            f'{me}-interpreter-exec console "{quoted}"\n'.encode())
        self.process.stdin.flush()
        if not self.wait(lambda: me in self.results, seconds):
            raise GdbError(f"gdb hasn't finished `{text}` in {seconds:g} s")
        kind, rest = self.results.pop(me)
        said = "".join(s for where, s in self.output if where == "~")
        if kind == "error":
            m = re.search(r'msg="((?:[^"\\]|\\.)*)"', rest)
            raise GdbError(said + (unescape(m[1]) if m else rest))
        return said

    def interrupt(self, seconds):
        if self.running:
            # It takes no commands after a `continue`
            self.process.send_signal(signal.SIGINT)
        return self.wait(lambda: not self.running, seconds)
