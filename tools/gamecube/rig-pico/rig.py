#!/usr/bin/env python3
"""Drive the GameCube rig's Pico (protocol.h): the pad on port 1 and the
reset button.

  rig.py HOST status
  rig.py HOST reset [--ms 250]
  rig.py HOST plug on|off
  rig.py HOST press A START ... [--ms 150]
  rig.py HOST stick X Y [--c X Y] [--ms 500]     sticks -1..1, up positive
  rig.py HOST play plug.json [--index 0]

`play` sends a dummy plug's controller events as they happen, mapped as
examples/blam/gx-bsp/plug_to_dtm.py maps them for Dolphin."""

import argparse
import json
import socket
import struct
import time

PORT = 27900
MAGIC = b"GCR1"
PAD, RESET, STATUS, PLUG = 1, 2, 3, 4

BUTTONS = {
    "A": 0x0001, "B": 0x0002, "X": 0x0004, "Y": 0x0008, "START": 0x0010,
    "LEFT": 0x0100, "RIGHT": 0x0200, "DOWN": 0x0400, "UP": 0x0800,
    "Z": 0x1000, "R": 0x2000, "L": 0x4000,
}
# Dummy plug names, as plug_to_dtm.py takes them
PLUG_BUTTONS = {
    "START": "START", "A": "A", "B": "B", "X": "X", "Y": "Y", "RB": "Z",
    "POV_UP": "UP", "POV_DOWN": "DOWN", "POV_LEFT": "LEFT", "POV_RIGHT": "RIGHT",
}
# The Pico lets go of the pad after a second of silence
KEEPALIVE = 0.1


def axis(v):
    return max(0, min(255, round(128 + v * 127)))


class Rig:
    def __init__(self, host):
        self.addr = (host, PORT)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(1.0)

    def send(self, kind, body=b""):
        self.sock.sendto(MAGIC + bytes([kind]) + body, self.addr)

    def pad(self, buttons=0, stick=(0.0, 0.0), c=(0.0, 0.0), l=0.0, r=0.0):
        self.send(PAD, struct.pack(
            "<H6B", buttons, axis(stick[0]), axis(stick[1]),
            axis(c[0]), axis(c[1]),
            round(max(0.0, min(1.0, l)) * 255), round(max(0.0, min(1.0, r)) * 255)))

    def hold(self, seconds, **pad):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            self.pad(**pad)
            time.sleep(min(KEEPALIVE, max(0.0, end - time.monotonic())))
        self.pad()

    def status(self):
        self.send(STATUS)
        data, _ = self.sock.recvfrom(64)
        on, plugged, rumble, resetting, polls, since, errors = struct.unpack_from(
            "<4BIII", data, 5)
        return {"console_on": bool(on), "plugged": bool(plugged),
                "rumble": bool(rumble), "resetting": bool(resetting),
                "polls": polls, "ms_since_poll": since, "errors": errors}


def play(rig, path, index):
    plug = json.load(open(path))
    events = [e for e in plug.get("events", [])
              if e.get("type") in ("controller_button", "controller_axis")
              and e.get("index", 0) == index]
    end = max([plug.get("end_time", 0)] +
              [e["time"] + e.get("duration", 0) for e in events]) / 1000.0
    start = time.monotonic()
    while (now := time.monotonic() - start) < end:
        ms = now * 1000.0
        buttons, axes = 0, {}
        for e in events:
            if not e["time"] <= ms < e["time"] + max(e.get("duration", 1), 1):
                continue
            if e["type"] == "controller_button":
                buttons |= BUTTONS.get(PLUG_BUTTONS.get(e.get("button", ""), ""), 0)
            else:
                axes[e.get("axis", "")] = float(e.get("value", 0.0))
        tl, tr = axes.get("TRIGGER_LEFT", 0.0), axes.get("TRIGGER_RIGHT", 0.0)
        if tl > 0.9:
            buttons |= BUTTONS["L"]
        if tr > 0.9:
            buttons |= BUTTONS["R"]
        rig.pad(buttons,
                (axes.get("LEFT_X", 0.0), -axes.get("LEFT_Y", 0.0)),
                (axes.get("RIGHT_X", 0.0), -axes.get("RIGHT_Y", 0.0)), tl, tr)
        time.sleep(1 / 120)
    rig.pad()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    p = sub.add_parser("reset")
    p.add_argument("--ms", type=int, default=250)
    p = sub.add_parser("plug")
    p.add_argument("state", choices=("on", "off"))
    p = sub.add_parser("press")
    p.add_argument("buttons", nargs="+", choices=sorted(BUTTONS))
    p.add_argument("--ms", type=int, default=150)
    p = sub.add_parser("stick")
    p.add_argument("x", type=float)
    p.add_argument("y", type=float)
    p.add_argument("--c", type=float, nargs=2, default=(0.0, 0.0))
    p.add_argument("--ms", type=int, default=500)
    p = sub.add_parser("play")
    p.add_argument("plug")
    p.add_argument("--index", type=int, default=0)
    args = ap.parse_args()

    rig = Rig(args.host)
    if args.cmd == "status":
        print(json.dumps(rig.status(), indent=1))
    elif args.cmd == "reset":
        rig.send(RESET, struct.pack("<H", args.ms))
    elif args.cmd == "plug":
        rig.send(PLUG, bytes([args.state == "on"]))
    elif args.cmd == "press":
        mask = 0
        for b in args.buttons:
            mask |= BUTTONS[b]
        rig.hold(args.ms / 1000.0, buttons=mask)
    elif args.cmd == "stick":
        rig.hold(args.ms / 1000.0, stick=(args.x, args.y), c=tuple(args.c))
    elif args.cmd == "play":
        play(rig, args.plug, args.index)


if __name__ == "__main__":
    main()
