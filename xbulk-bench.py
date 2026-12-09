#!/usr/bin/env python3
"""xbulk-bench.py - host-side throughput test for the glasses' raw bulk channel.

Needs libusb + pyusb. The glasses must run `xbulkd -b` (bench mode: discards
what we send, streams zeros back).

  xbulk-bench.py [seconds] [chunk_KB]
  xbulk-bench.py ping [count]      (glasses run `xbulkd -e`: round-trip latency)
"""
import sys
import time

import usb.backend.libusb1
import usb.core
import usb.util

VID, PIDS = 0x3318, (0x0436, 0x0438)
PING = len(sys.argv) > 1 and sys.argv[1] == "ping"
if PING:
    sys.argv.pop(1)
SECS = float(sys.argv[1]) if len(sys.argv) > 1 else 10
CHUNK = (int(sys.argv[2]) if len(sys.argv) > 2 else 1024) * 1024

be = usb.backend.libusb1.get_backend(
    find_library=lambda _: "/opt/homebrew/lib/libusb-1.0.dylib")
dev = None
for pid in PIDS:
    dev = usb.core.find(idVendor=VID, idProduct=pid, backend=be)
    if dev:
        break
if not dev:
    sys.exit("glasses not found")

cfg = dev.get_active_configuration()
intf = usb.util.find_descriptor(
    cfg, bInterfaceClass=0xFF, bInterfaceSubClass=0x58, bInterfaceProtocol=0x01)
if intf is None:
    sys.exit("no xbulk interface (is xbulk-up.sh running?)")
print(f"interface {intf.bInterfaceNumber}, speed code {dev.speed}")
usb.util.claim_interface(dev, intf)
ep_out = usb.util.find_descriptor(
    intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
ep_in = usb.util.find_descriptor(
    intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)

if PING:
    n = int(SECS) if SECS >= 10 else 1000
    rb = usb.util.create_buffer(512)
    lat = []
    for k in range(n):
        msg = k.to_bytes(4, "little") * 16
        t = time.perf_counter()
        ep_out.write(msg, timeout=1000)
        ep_in.read(rb, timeout=1000)
        lat.append((time.perf_counter() - t) * 1e6)
    lat.sort()
    print(f"round trip, 64 B x {n}: min {lat[0]:.0f} us, median {lat[n // 2]:.0f} us, "
          f"p99 {lat[int(n * 0.99)]:.0f} us, max {lat[-1]:.0f} us")
    usb.util.release_interface(dev, intf)
    sys.exit(0)

buf = bytes(CHUNK)
t0 = time.time(); n = 0
while time.time() - t0 < SECS:
    n += ep_out.write(buf, timeout=5000)
dt = time.time() - t0
print(f"host -> glasses: {n / dt / 1e6:.1f} MB/s = {n * 8 / dt / 1e6:.0f} Mbit/s")

rb = usb.util.create_buffer(CHUNK)
t0 = time.time(); n = 0
while time.time() - t0 < SECS:
    n += ep_in.read(rb, timeout=5000)
dt = time.time() - t0
print(f"glasses -> host: {n / dt / 1e6:.1f} MB/s = {n * 8 / dt / 1e6:.0f} Mbit/s")
usb.util.release_interface(dev, intf)
