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
