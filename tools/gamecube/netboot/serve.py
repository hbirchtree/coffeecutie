#!/usr/bin/env python3
"""Serves a DOL to GCNetboot on the console.

  serve.py multi_build/console-powerpc-eabi-cube/bin/BlamGX.elf.dol

Answers the console's broadcast on UDP 27791 with the port to fetch from,
then hands out the DOL over UDP on that port. The console asks, big-endian:

  BGXS                       the size, answered with BGXZ <u32 size>
  BGXG <u32 offset> <u16 n>  n 1 KiB blocks from offset, each sent as
                             BGXD <u32 offset> <data>
  BGXK                       it has all of it

The file is read again for every console, so a rebuild is picked up without
restarting this. --once exits after the first complete transfer."""

import argparse
import select
import socket
import struct
import sys

DISCOVERY_PORT = 27791
BLOCK = 1024
ASK = b"BGXNETBOOT?"
ANSWER = b"BGXNETBOOT!"


def udp(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", port))
    return s


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dol")
    ap.add_argument("--port", type=int, default=27792, help="UDP port to serve on")
    ap.add_argument("--once", action="store_true")
    args = ap.parse_args()

    discovery = udp(DISCOVERY_PORT)
    serve = udp(args.port)
    print(f"serving {args.dol} on UDP {args.port}, discovery on UDP {DISCOVERY_PORT}",
          flush=True)

    data = {}  # by console, what it is being sent
    while True:
        ready, _, _ = select.select([discovery, serve], [], [])
        if discovery in ready:
            msg, peer = discovery.recvfrom(64)
            if msg.startswith(ASK):
                discovery.sendto(ANSWER + b" %d" % args.port, peer)
        if serve not in ready:
            continue
        msg, peer = serve.recvfrom(64)
        kind = msg[:4]
        if kind == b"BGXS":
            with open(args.dol, "rb") as f:
                data[peer] = f.read()
            print(f"{peer[0]} asks, sending {len(data[peer]) // 1024} KiB", flush=True)
            serve.sendto(b"BGXZ" + struct.pack(">I", len(data[peer])), peer)
        elif kind == b"BGXG" and peer in data and len(msg) >= 10:
            offset, count = struct.unpack(">IH", msg[4:10])
            blob = data[peer]
            for i in range(count):
                at = offset + i * BLOCK
                if at >= len(blob):
                    break
                serve.sendto(b"BGXD" + struct.pack(">I", at) + blob[at:at + BLOCK], peer)
        elif kind == b"BGXK" and peer in data:
            print(f"{peer[0]} has it all", flush=True)
            del data[peer]
            if args.once:
                return 0


if __name__ == "__main__":
    sys.exit(main())
