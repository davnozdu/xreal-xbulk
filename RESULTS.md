# xbulk bench, 2026-12-09 (Mac host, USB 2.0 high-speed, CPU policy as shipped)

| Path | Direction | Throughput | Glasses CPU busy (4 cores) |
|---|---|---|---|
| idle baseline | - | - | 8% |
| xbulk (FunctionFS, 8 x 64 KB AIO) | host -> glasses | 38.0 MB/s (319 Mbit/s) | 18% |
| xbulk | glasses -> host | 37.8 MB/s (317 Mbit/s) | 32% |
| NCM + TCP (iperf3) | host -> glasses | 30.7 MB/s (246 Mbit/s) | 57% |
| NCM + TCP (iperf3) | glasses -> host | 33.3 MB/s (266 Mbit/s) | 56% |

Bench mode does not copy to a local client; a real consumer adds one memcpy.

## Round 2: request size, interrupts, latency (CPU from /proc/stat over 8 s, idle = 5%)

| Config | to glasses | from glasses | CPU busy out / in | dwc2 IRQ/s out / in |
|---|---|---|---|---|
| 16 x 16 KB | 38.5 MB/s | 38.6 MB/s | 13% / 17% | 2361 / 2075 |
| 8 x 64 KB | 39.8 MB/s | 39.5 MB/s | 9% / 8% | 615 / 535 |
| **4 x 256 KB (new default)** | **40.6 MB/s** | **40.1 MB/s** | **8% / 6%** | **160 / 138** |
| 4 x 1 MB | 41.0 MB/s | 40.2 MB/s | 13% / 12% | 123 / 104 |
| NCM + TCP (iperf3) | 30.7 MB/s | 33.8 MB/s | 38% / 55% | 3856 / 7317 |

One dwc2 interrupt per completed request: the controller DMAs the whole request.
The `top` figures of round 1 overstated xbulk CPU (top itself and phase overlap).

Round trip, 64 B message, `xbulkd -e`, pyusb on macOS, 2000 samples:
min 103 us, median 131 us, p99 336 us. ICMP ping over NCM: avg 1.16 ms, max 8.9 ms.

## Round 3: tunnel end to end (2026-12-09, Mac host running xbulk-host.py + python http.server)

`wget` on the glasses, 2 x 200 MB to /dev/null, CPU over 8 s (idle 5%):

| Path | Throughput | CPU busy | IRQ/s |
|---|---|---|---|
| tunnel: 127.0.0.1:8765 -> xbulk -> Mac | 36.2 MB/s | 26% | 296 |
| NCM: Mac 169.254.2.10:8767 | 28.6 MB/s | 44% | 3261 |

Tunnel CPU includes wget's own loopback TCP. Phone -> glasses stream (ssh to the
glasses' port 22 through the tunnel) works. Killing the host side ends the
session after 3 s (`/tmp/xbulk.app` removed); a new HELLO starts a new session.
Note: the stock firmware leaves `lo` down; xbulk-up.sh raises it.

## Round 4: the kernel path (2026-12-09, Mac host advertising CONNECT + DNS + UDP)

- media over the tunnel: 32 MB of /dev/urandom, md5 equal on both sides, 31.1 MB/s (short
  transfer, the start included).
- DNS through xbulkd's relay (first nameserver 127.0.0.1, DNSQ): `nslookup example.com`
  0.29 s.
- DNS through the kernel path (hev -> SOCKS5 UDP ASSOCIATE -> T_UDPOPEN/T_UDP): query to
  1.1.1.1 answered in 0.20 s. This is the path that used to time out: xbulkd answered
  "command not supported" to UDP ASSOCIATE.
- static `busybox wget http://example.com/` through hev (SOCKS5 CONNECT): 577 B, rc 0.
- host killed: `/tmp/xbulk.inet` gone, hev stopped, no xtun0 routes, the `# xbulk` line
  removed from resolv.conf, the NCM path still 20.8 MB/s. A DNS lookup then takes 30 s
  because the only nameserver left (`10.148.184.194`, from the phone's tether DHCP) is
  dead — that is the USB link's own state, not the tunnel's.
