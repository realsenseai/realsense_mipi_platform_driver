#!/usr/bin/env python3
"""Serial console helper. Usage: uart.py <dev> <listen seconds> [line to send]...
Listens, then sends each line (with CR) and prints what comes back."""
import sys
import time

import serial

dev, listen = sys.argv[1], float(sys.argv[2])
lines = sys.argv[3:]
s = serial.Serial(dev, 115200, timeout=0.2)


def drain(seconds):
    end = time.time() + seconds
    out = b""
    while time.time() < end:
        out += s.read(4096)
    return out


def show(tag, data):
    print("--- %s (%d bytes)" % (tag, len(data)))
    sys.stdout.write(data.decode("utf-8", "replace").replace("\r", ""))
    print()


show("listen", drain(listen))
for ln in lines:
    s.write(ln.encode() + b"\r")
    show("after %r" % ln, drain(3.0))
