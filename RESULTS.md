# xbulk bench, 2026-12-09 (Mac host, USB 2.0 high-speed, CPU policy as shipped)

| Path | Direction | Throughput | Glasses CPU busy (4 cores) |
|---|---|---|---|
| idle baseline | - | - | 8% |
| xbulk (FunctionFS, 8 x 64 KB AIO) | host -> glasses | 38.0 MB/s (319 Mbit/s) | 18% |
| xbulk | glasses -> host | 37.8 MB/s (317 Mbit/s) | 32% |
| NCM + TCP (iperf3) | host -> glasses | 30.7 MB/s (246 Mbit/s) | 57% |
| NCM + TCP (iperf3) | glasses -> host | 33.3 MB/s (266 Mbit/s) | 56% |

Bench mode does not copy to a local client; a real consumer adds one memcpy.
