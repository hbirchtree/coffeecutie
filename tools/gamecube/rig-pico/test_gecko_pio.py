#!/usr/bin/env python3
"""Runs gecko.pio against a simulated console at the EXI clock it is made
for, over a sweep of phases. No hardware or SDK needed.

Pads and wires are taken as 4 ns in and 8 ns out, the inputs' synchronisers
as two cycles, the GC2SD's OR gate as 12 ns at its slowest, and the console
as wanting its bit 4 ns before the clock rises and as leaving the slot
deselected for 300 ns between transfers. With --card: the rig as a card in
the slot, with its pins, CS from the console and no OR gate."""

import re
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

CARD = "--card" in sys.argv
SRC = Path(__file__).with_name("gecko.pio").read_text()
DEFINES = {name: card if CARD and card else value for name, value, card in re.findall(
    r"^\.define (?:public )?(\w+)\s+(\w+)[^\n]*?(?:card: (\d+))?$", SRC, re.M)}

PAD_IN, PAD_OUT, SETUP, GAP = 4.0, 8.0, 4.0, 300.0
GATE = 0.0 if CARD else 12.0
EXI_MHZ, SYS_MHZ = 27.0, 250.0
CLK, CS, DATA, OUT, SYNC = (int(DEFINES[n]) for n in
                            ("EXI_CLK", "EXI_CS", "EXI_DATA", "EXI_REPLY", "EXI_BIT3"))
M32 = 0xFFFFFFFF


def load(name):
    defines = DEFINES
    body = re.search(rf"\.program {name}\n(.*?)(?=\n\.program|\Z)", SRC, re.S)[1]
    code, labels, target, wrap = [], {}, 0, None
    for line in body.splitlines():
        line = line.split(";")[0].strip()
        if line == ".wrap_target":
            target = len(code)
        elif line == ".wrap":
            wrap = len(code) - 1
        elif line.endswith(":"):
            labels[line[:-1].split()[-1]] = len(code)
        elif line and line[0] != ".":
            delay = re.search(r"\[(\w+)\]", line)
            side = re.search(r"side (\d)", line)
            op = re.sub(r"\[\w+\]|side \d", "", line).replace(",", " ").split()
            code.append(([defines.get(w, w) for w in op],
                         int(defines.get(delay[1], delay[1])) if delay else 0,
                         int(side[1]) if side else None))
    return code, labels, target, len(code) - 1 if wrap is None else wrap


class SM:
    """out_pins: the first pin and how many out, set and mov pins write"""

    def __init__(self, name, start=None, out_pins=(OUT, 1), autopush=0):
        self.code, self.labels, self.target, self.wrap = load(name)
        self.out_pins, self.autopush = out_pins, autopush
        self.pc = self.labels[start] if start else 0
        self.x = self.y = self.osr = self.isr = self.count = self.wait = 0
        self.tx, self.rx = [], []

    def step(self, pins, write):
        if self.wait:
            self.wait -= 1
            return
        (op, *a), delay, side = self.code[self.pc]
        if side is not None:
            write[self.out_pins[0]] = side
        nxt = self.target if self.pc == self.wrap else self.pc + 1
        if op == "wait":
            if pins[int(a[2])] != int(a[0]):
                return
        elif op == "jmp":
            cond, taken = a[0] if len(a) > 1 else None, True
            if cond == "!y":
                taken = self.y == 0
            elif cond == "x--":
                taken, self.x = self.x != 0, (self.x - 1) & M32
            if cond == "x!=y":
                taken = self.x != self.y
            elif cond == "pin":
                taken = pins[DATA]
            elif cond == "y--":
                taken, self.y = self.y != 0, (self.y - 1) & M32
            if taken:
                nxt = self.labels[a[-1]]
        elif op == "out":
            write[OUT] = self.osr >> 31
            self.osr = self.osr << 1 & M32
        elif op == "in":
            bit = pins[DATA] if a[0] == "pins" else self.x & 1
            self.isr, self.count = (self.isr << 1 | bit) & M32, self.count + 1
            if self.count == self.autopush:
                self.rx.append(self.isr)
                self.isr = self.count = 0
        elif op == "pull":
            if not self.tx:
                return
            self.osr = self.tx.pop(0)
        elif op == "push":
            self.rx.append(self.isr)
            self.isr = self.count = 0
        elif (op, a[0]) in (("set", "pins"), ("mov", "pins")):
            value = int(a[1], 0) if op == "set" else self.isr
            for i in range(self.out_pins[1]):
                write[self.out_pins[0] + i] = value >> i & 1
        elif op == "set":
            setattr(self, a[0], int(a[1], 0))
        elif op == "mov":
            setattr(self, a[0], {"null": 0, "pins": pins[CLK]}.get(
                a[1], getattr(self, a[1], None)))
            self.count = 0 if a[0] == "isr" else self.count
        else:
            raise ValueError(op)
        self.pc, self.wait = nxt, delay


class Bus:
    """One console transfer at a time; returns what it read"""

    def __init__(self, phase):
        self.cycle = 1000.0 / SYS_MHZ
        self.tx = SM("exitx", "refill")
        self.rx = SM("exirx", "start", autopush=8)
        self.capture = SM("exi_capture")
        self.sms = [self.tx, self.rx, SM("exi9"), SM("exicd"),
                    SM("command", out_pins=(SYNC, 4)), self.capture,
                    SM("exi_cs") if CARD else SM("exi_frame", out_pins=(CS, 1))]
        self.command = self.sms[4]
        self.frame, self.restart = self.sms[-1], None
        self.t, self.phase = 0.0, phase * self.cycle
        self.driven = {OUT: 0, **({} if CARD else {CS: 0}), **{SYNC + i: 0 for i in range(4)}}
        self.synced = []
        self.transfer(0, 0)
        self.transfer(0, 0)

    def transfer(self, word, bits, mhz=EXI_MHZ):
        half = 500.0 / mhz
        # Against the Pico's cycles, all at multiples of one from 0
        start = self.t + GAP / 2 + self.phase
        rises = [start + 300.0 + (2 * i + 1) * half for i in range(bits)]
        end = (rises[-1] if bits else start) + half + 100.0
        history = [(0.0, self.driven[OUT])]
        while self.t < end + GAP / 2:
            at = self.t - PAD_IN
            selected = start <= at - GATE < end
            i = sum(r + half <= at - GATE for r in rises)
            self.synced.append({
                CLK: int(any(r <= at < r + half for r in rises)),
                DATA: (word >> max(bits - 1 - i, 0) & 1) if selected else 1,
                **({CS: int(not selected)} if CARD else {}),
                **self.driven})
            pins = self.synced.pop(0) if len(self.synced) > 2 else self.synced[0]
            # DMA takes a few cycles to carry the jmp
            if self.frame.rx:
                self.frame.rx.clear()
                self.restart = self.t + 10 * self.cycle
            if self.restart is not None and self.t >= self.restart:
                for sm in (self.capture, self.command):
                    sm.pc = sm.wait = 0
                self.restart = None
            write = {}
            for sm in self.sms:
                sm.step(pins, write)
            self.driven.update(write)
            self.t += self.cycle
            history.append((self.t + PAD_OUT, self.driven[OUT]))
        got = 0
        for n, r in enumerate(rises):
            v = {p for t, p in history if r - SETUP < t <= r}
            v.add([p for t, p in history if t <= r - SETUP][-1])
            # Only what libogc looks at has to be steady
            got = got << 2 | (2 if len(v) > 1 else v.pop())
        return got


def bits16(got):
    """Two bits a bit, the upper one for unsteady, to a string"""
    return "".join("01??"[got >> 2 * i & 3] for i in range(15, -1, -1))


def check(what, got, want):
    """want: - for bits the console ignores"""
    s = bits16(got)
    if any(w not in ("-", g) for g, w in zip(s, want)):
        raise AssertionError(f"{what}: read {s}, wanted {want}")


def run(phase):
    b = Bus(phase)
    t = b.transfer
    no, yes = "----0-----------", "-----1----------"
    # libogc first asks for the ID any EXI device has, wants 0, and holds its
    # own data at 1 while it reads; at its slowest clock
    got = t(0xFFFFFFFF, 48, 0.84) & (1 << 64) - 1
    if got:
        raise AssertionError(f"EXI ID: read {got:064b}, two bits a bit")
    if b.rx.rx:
        raise AssertionError("EXI ID: taken for a byte sent")
    check("ID", t(0x9000, 16), "0000010001110000")
    check("receive nothing", t(0xA000, 16), no)
    check("may send", t(0xC000, 16), yes)
    b.rx.rx.clear(), b.capture.rx.clear()
    for ch in b"\x00A\xff":
        check("send", t(0xB000 | ch << 4, 16), yes)
    if bytes(b.rx.rx) != b"\x00A\xff":
        raise AssertionError(f"sent: got {b.rx.rx}")
    t(0x9000, 16)  # the last one is recorded in the pause after it
    if b.capture.rx[-4:-1] != [0x1B000, 0x1B410, 0x1BFF0] and \
            b.capture.rx[-3:] != [0x1B000, 0x1B410, 0x1BFF0]:
        raise AssertionError(f"recorded {[hex(w) for w in b.capture.rx]}")
    b.tx.tx += [ch << 24 for ch in b"$\x00\xff"]
    for ch in b"$\x00\xff":
        check("may receive", t(0xD000, 16), yes)
        check("receive", t(0xA000, 16), f"----1---{ch:08b}")
    check("receive nothing more", t(0xA000, 16), no)
    check("ID again", t(0x9000, 16), "0000010001110000")


def attempt(phase):
    try:
        run(phase)
    except AssertionError as e:
        return str(e)


def main():
    phases = 16
    with ProcessPoolExecutor() as pool:
        bad = [e for e in pool.map(attempt, (p / phases for p in range(phases))) if e]
    print(f"{'Card' if CARD else 'GC2SD'}, EXI {EXI_MHZ} MHz, Pico {SYS_MHZ:.0f} MHz: "
          f"{phases - len(bad)}/{phases} phases")
    print("\n".join(sorted(set(bad))))
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
