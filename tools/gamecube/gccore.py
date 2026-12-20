#!/usr/bin/env python3
"""Core dumps of a GameCube program, through a USB Gecko it takes gdb on.

  gccore.py dump HOST:PORT FILE [--stay]   stop it, save all threads' registers
                                           and its memory, let it go on
  gccore.py serve FILE                     a saved one, as a stopped target:
      powerpc-eabi-gdb PROGRAM.elf -ex 'set architecture powerpc:750' \\
          -ex 'target remote | gccore.py serve FILE'

A Gecko has one client: in gdb, `disconnect` (not detach or quit) leaves the
program stopped for a dump, and --stay leaves it so for gdb to come back.

The file is an ELF core as Linux writes them on 32-bit PowerPC. gdb built for
powerpc-eabi can't make or read those, hence serve."""

import argparse
import os
import re
import socket
import struct
import sys
import time

MEM1, MEM1_SIZE = 0x80000000, 24 << 20
# libogc's stub answers at most 1022 at once, in hex. An answer doesn't say what
# it is to: those on their way at a time are all of different sizes
BLOCKS = [1020 - 4 * i for i in range(8)]
# Nothing slows the console down when the Gecko's buffer, 16 KiB on the rig's
# Pico, is full: never have more than fits on its way
AHEAD = 7
assert AHEAD < len(BLOCKS)

PACKET = re.compile(rb"\$([^$#]*)#([0-9a-fA-F]{2})", re.S)
NT_PRSTATUS, NT_FPREGSET = 1, 2
GPRS = 32 * 4
G_SIZE = GPRS + 32 * 8 + 7 * 4
THREAD = re.compile(rb"thread:([0-9a-f]+);")


def packet(body):
    return b"$" + body + b"#%02x" % (sum(body) & 0xFF)


class Stub:
    def __init__(self, connection):
        self.sock = connection
        self.sock.settimeout(1)
        self.data, self.resyncs = b"", 0

    def reply(self):
        """The next packet's body; None for one that came in damaged. What
        isn't a packet is the program's log"""
        while True:
            if m := PACKET.search(self.data):
                self.data = self.data[m.end():]
                good = sum(m[1]) & 0xFF == int(m[2], 16)
                return m[1] if good else None
            more = self.sock.recv(65536)
            if not more:
                raise ConnectionError("the Gecko closed the connection")
            self.data += more

    def ask(self, body):
        for _ in range(5):
            try:
                self.sock.sendall(packet(body))
                got = self.reply()
                self.sock.sendall(b"+")
                if got is not None:
                    return got
            except TimeoutError:
                pass
            self.resync()
        raise ConnectionError(f"no good answer to {body!r}")

    def resync(self):
        """Until nothing more comes, and the stub isn't waiting for a +"""
        self.resyncs += 1
        self.sock.settimeout(0.3)
        for _ in range(2):
            try:
                while self.sock.recv(65536):
                    pass
            except TimeoutError:
                pass
            self.sock.sendall(b"+")
        self.sock.settimeout(1)
        self.data = b""

    def memory(self, start, size, progress):
        """Acknowledges ahead of the answers"""
        out = bytearray(size)
        todo, at = [], 0
        while at < size:
            n = min(BLOCKS[len(todo) % len(BLOCKS)], size - at)
            todo.append((at, n))
            at += n
        todo.reverse()
        waiting, done = [], 0
        while todo or waiting:
            while todo and len(waiting) < AHEAD:
                at, n = todo.pop()
                self.sock.sendall(packet(b"m%x,%x" % (start + at, n)) + b"+")
                waiting.append((at, n))
            at, n = waiting[0]
            try:
                got = self.reply()
            except TimeoutError:
                got = None
            if got is None or len(got) != 2 * n:
                # Something got lost, and what follows may be to anything
                self.resync()
                self.ask(b"?")
                todo += reversed(waiting)
                waiting = []
                continue
            waiting.pop(0)
            out[at:at + n] = bytes.fromhex(got.decode())
            done += n
            progress(done)
        return bytes(out)


def note(kind, body):
    return struct.pack(">III", 5, len(body), kind) + b"CORE\0\0\0\0" + body


def thread_notes(number, signal, g):
    """From the stub's order: GPRs, FPRs, pc, msr, cr, lr, ctr, xer, fpscr"""
    pc, msr, cr, lr, ctr, xer, fpscr = struct.unpack(">7I", g[-28:])
    status = bytearray(268)
    struct.pack_into(">i", status, 0, signal)
    struct.pack_into(">h", status, 12, signal)
    struct.pack_into(">I", status, 24, number)
    status[72:72 + GPRS] = g[:GPRS]
    struct.pack_into(">7I", status, 72 + GPRS, pc, msr, 0, ctr, lr, xer, cr)
    floats = g[GPRS:GPRS + 256] + struct.pack(">II", 0, fpscr)
    return note(NT_PRSTATUS, bytes(status)) + note(NT_FPREGSET, floats)


def write_core(path, threads, signal, memory):
    notes = b"".join(thread_notes(n, signal, g) for n, g in threads)
    at = 52 + 2 * 32
    where = (at + len(notes) + 4095) & ~4095
    header = b"\x7fELF\x01\x02\x01" + bytes(9) + struct.pack(
        ">HHIIIIIHHHHHH", 4, 20, 1, 0, 52, 0, 0, 52, 32, 2, 0, 0, 0)
    segments = struct.pack(">8I", 4, at, 0, 0, len(notes), 0, 0, 4)
    segments += struct.pack(
        ">8I", 1, where, MEM1, 0, len(memory), len(memory), 7, 4096)
    with open(path + ".part", "wb") as f:
        f.write(header + segments + notes)
        f.seek(where)
        f.write(memory)
    os.replace(path + ".part", path)


def save(stub, path, stay, progress=lambda done: None):
    """The dump; a line about it"""
    began = time.monotonic()
    stopped = stub.ask(b"?")
    current = THREAD.search(stopped)
    if not current:
        raise ConnectionError(f"not a stopped program: {stopped!r}")
    signal = int(stopped[1:3], 16)

    listed = stub.ask(b"qfThreadInfo")[1:].split(b",")
    listed.sort(key=lambda t: t != current[1])  # the stopped one first
    threads = []
    for t in listed:
        stub.ask(b"Hg" + t)
        g = bytes.fromhex(stub.ask(b"g").decode())
        if len(g) != G_SIZE:
            raise ConnectionError(f"{len(g)} bytes of registers, not {G_SIZE}")
        threads.append((int(t, 16), g))
    stub.ask(b"Hg" + current[1])

    memory = stub.memory(MEM1, MEM1_SIZE, progress)
    if not stay:
        stub.ask(b"D")
    write_core(path, threads, signal, memory)
    return (f"{path}: signal {signal}, {len(threads)} threads, {len(memory) >> 20} MiB"
            f" in {time.monotonic() - began:.0f} s, {stub.resyncs} times out of step")


def dump(address, path, stay):
    host, port = address.rsplit(":", 1)
    stub = Stub(socket.create_connection((host, int(port)), timeout=5))
    began, shown = time.monotonic(), -1

    def progress(done):
        nonlocal shown
        if (percent := done * 100 // MEM1_SIZE) != shown:
            shown = percent
            rate = done / (time.monotonic() - began) / 1024
            print(f"\r{percent:3}% {rate:.0f} KiB/s", end="", file=sys.stderr)

    print("\r" + save(stub, path, stay, progress), file=sys.stderr)


def read_core(path):
    data = open(path, "rb").read()
    if data[:7] != b"\x7fELF\x01\x02\x01" or data[16:20] != b"\0\x04\0\x14":
        sys.exit(f"{path}: not a 32-bit PowerPC core")
    first, = struct.unpack_from(">I", data, 28)
    count, = struct.unpack_from(">H", data, 44)
    threads, segments = [], []
    for i in range(count):
        kind, at, address, _, size, *_ = struct.unpack_from(
            ">8I", data, first + 32 * i)
        if kind == 1:
            segments.append((address, data[at:at + size]))
        while kind == 4 and size >= 12:
            name, body, what = struct.unpack_from(">III", data, at)
            begin = at + 12 + (name + 3 & ~3)
            used = begin + (body + 3 & ~3) - at
            b = data[begin:begin + body]
            at, size = at + used, size - used
            if what == NT_PRSTATUS:
                pc, msr, _, ctr, lr, xer, cr = struct.unpack_from(
                    ">7I", b, 72 + GPRS)
                threads.append([struct.unpack_from(">I", b, 24)[0],
                                struct.unpack_from(">h", b, 12)[0], b[72:72 + GPRS],
                                bytes(256), (pc, msr, cr, lr, ctr, xer), 0])
            elif what == NT_FPREGSET and threads:
                threads[-1][3] = b[:256]
                threads[-1][5], = struct.unpack_from(">I", b, 260)
    return segments, [(n, signal, gprs + floats + struct.pack(">7I", *special, fpscr))
                      for n, signal, gprs, floats, special, fpscr in threads]


def answer(command, segments, threads, chosen):
    """(the answer, the thread chosen for registers)"""
    number, signal, g = threads[chosen]
    if command == b"?":
        number, signal, _ = threads[0]
        return b"T%02xthread:%x;" % (signal, number), chosen
    if command == b"g":
        return g.hex().encode(), chosen
    if command[:1] in (b"H", b"T"):
        wanted = command[2 if command[:1] == b"H" else 1:]
        if wanted in (b"0", b"-1"):
            return b"OK", 0 if command[:2] == b"Hg" else chosen
        for i, (n, *_) in enumerate(threads):
            if n == int(wanted, 16):
                return b"OK", i if command[:2] == b"Hg" else chosen
        return b"E01", chosen
    if command[:1] == b"m":
        at, size = (int(x, 16) for x in command[1:].split(b","))
        for start, data in segments:
            if start <= at < start + len(data):
                return data[at - start:at - start + size].hex().encode(), chosen
        return b"E01", chosen
    if command == b"qfThreadInfo":
        return b"m" + b",".join(b"%x" % n for n, *_ in threads), chosen
    if command == b"qsThreadInfo":
        return b"l", chosen
    if command == b"qC":
        return b"QC%x" % threads[0][0], chosen
    if command.startswith(b"qSupported"):
        return b"PacketSize=4000", chosen
    if command[:1] in (b"c", b"s", b"C", b"S", b"M", b"X", b"G", b"P", b"Z"):
        return b"E01", chosen  # it's a recording
    return b"", chosen


def serve(path):
    segments, threads = read_core(path)
    chosen, data = 0, b""
    while more := os.read(0, 65536):
        data += more
        while m := PACKET.search(data):
            data = data[m.end():]
            body, chosen = answer(m[1], segments, threads, chosen)
            os.write(1, b"+" + packet(b"OK" if m[1] == b"D" else body))
            if m[1] in (b"D", b"k"):
                return


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("dump")
    p.add_argument("address")
    p.add_argument("file")
    p.add_argument("--stay", action="store_true")
    p = sub.add_parser("serve")
    p.add_argument("file")
    args = ap.parse_args()
    if args.command == "dump":
        dump(args.address, args.file, args.stay)
    else:
        serve(args.file)


if __name__ == "__main__":
    main()
