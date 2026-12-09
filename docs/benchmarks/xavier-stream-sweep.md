# Xavier transcodes at one through six streams

Each stream used its own FFmpeg process and VA display. The generalized scheduler (`4d8953a`) and the preceding scheduler (`694f46d`) ran the same clips in alternating order, twice per cell. The preceding scheduler already overlaps private AVC and Main/Main10 decode with AVC encode. All outputs were 854×480. The two AVC-input workloads used 96 frames per stream, and the others used 48. Every timed worker had to emit the requested packet count. Single-stream encoded SHA-256 checks matched on both drivers for all eight pairs.

Across all 192 timed batches the worker timestamps confirm a common interval during which every requested FFmpeg process was alive. A start barrier inside the container aligned multi-stream workers before the packet timer. Hardware engine utilization was not measured.

## Aggregate throughput on the generalized scheduler (fps)

| Input → output | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---:|---:|---:|---:|---:|---:|
| 720p VP9 → AVC | 104.8 | 225.9 | 286.0 | 341.5 | 348.7 | 292.6 |
| 720p AVC → HEVC | 127.4 | 239.4 | 279.0 | 215.9 | 358.9 | 303.9 |
| 720p MPEG-2 → VP9 | 68.4 | 129.7 | 182.1 | 185.0 | 204.7 | 223.2 |
| 4K Main10 → AVC | 42.4 | 76.1 | 116.9 | 121.0 | 121.0 | 118.5 |
| 720p VP9 → HEVC | 104.3 | 197.5 | 277.1 | 300.0 | 327.6 | 336.7 |
| 720p AVC → MJPEG | 66.1 | 151.2 | 246.7 | 210.9 | 231.2 | 214.1 |
| 4K Main10 → VP9 | 47.9 | 76.0 | 96.8 | 103.6 | 129.1 | 122.0 |
| 4K Main10 → HEVC | 52.8 | 104.9 | 111.6 | 102.8 | 100.5 | 113.7 |

## Aggregate throughput on the preceding scheduler (fps)

| Input → output | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---:|---:|---:|---:|---:|---:|
| 720p VP9 → AVC | 93.2 | 189.4 | 244.9 | 279.9 | 290.8 | 340.8 |
| 720p AVC → HEVC | 87.5 | 180.1 | 236.6 | 253.3 | 269.9 | 358.5 |
| 720p MPEG-2 → VP9 | 55.8 | 113.9 | 146.0 | 205.5 | 203.4 | 201.9 |
| 4K Main10 → AVC | 46.3 | 79.9 | 91.3 | 127.6 | 122.1 | 111.9 |
| 720p VP9 → HEVC | 76.4 | 163.3 | 237.6 | 277.2 | 252.4 | 291.9 |
| 720p AVC → MJPEG | 66.7 | 137.3 | 190.7 | 224.9 | 235.9 | 251.0 |
| 4K Main10 → VP9 | 30.3 | 63.9 | 87.0 | 89.2 | 121.8 | 120.1 |
| 4K Main10 → HEVC | 43.1 | 87.0 | 102.3 | 80.4 | 92.5 | 115.6 |

## Throughput change from the preceding scheduler

| Input → output | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---:|---:|---:|---:|---:|---:|
| 720p VP9 → AVC | +12% | +19% | +17% | +22% | +20% | -14% |
| 720p AVC → HEVC | +46% | +33% | +18% | -15% | +33% | -15% |
| 720p MPEG-2 → VP9 | +23% | +14% | +25% | -10% | +1% | +11% |
| 4K Main10 → AVC | -8% | -5% | +28% | -5% | -1% | +6% |
| 720p VP9 → HEVC | +36% | +21% | +17% | +8% | +30% | +15% |
| 720p AVC → MJPEG | -1% | +10% | +29% | -6% | -2% | -15% |
| 4K Main10 → VP9 | +58% | +19% | +11% | +16% | +6% | +2% |
| 4K Main10 → HEVC | +23% | +21% | +9% | +28% | +9% | -2% |

## First-packet latency in milliseconds (preceding → generalized)

| Input → output | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---:|---:|---:|---:|---:|---:|
| 720p VP9 → AVC | 176 → 196 | 178 → 176 | 203 → 193 | 214 → 204 | 289 → 231 | 257 → 306 |
| 720p AVC → HEVC | 206 → 187 | 188 → 188 | 216 → 224 | 239 → 361 | 290 → 263 | 273 → 338 |
| 720p MPEG-2 → VP9 | 162 → 164 | 164 → 161 | 178 → 170 | 179 → 243 | 218 → 275 | 243 → 249 |
| 4K Main10 → AVC | 290 → 293 | 326 → 348 | 458 → 336 | 406 → 399 | 478 → 500 | 606 → 460 |
| 720p VP9 → HEVC | 186 → 171 | 167 → 178 | 177 → 185 | 194 → 203 | 232 → 213 | 295 → 247 |
| 720p AVC → MJPEG | 198 → 330 | 193 → 202 | 204 → 190 | 220 → 245 | 240 → 232 | 282 → 354 |
| 4K Main10 → VP9 | 318 → 292 | 291 → 310 | 322 → 331 | 371 → 406 | 371 → 358 | 450 → 446 |
| 4K Main10 → HEVC | 294 → 312 | 286 → 284 | 337 → 311 | 579 → 475 | 480 → 535 | 482 → 554 |

FPS includes FFmpeg startup and drain and uses the wall time from the first process start to the last exit. First packet is timed from each process start, taking the median within each batch and then across batches. With two observations per driver and a shared host, small differences and the exact best stream count can move on repeat. VP9 output used CQP, AVC and HEVC output used 2 Mb/s CBR, and MJPEG used global quality 85. Compare like workloads across drivers or stream counts.

In the preliminary sweep, 16 batches lacked full process overlap, and a six-stream HEVC batch needed a retry after Podman encountered a full home filesystem. The tables use the synchronized rerun throughout for two through six streams. The [per-trial CSV](xavier-stream-sweep.csv) includes each batch measurement. Reproduce with `tools/compare-vaapi-variants.py`, `--rounds 2 --sync-start --streams 1 2 3 4 5 6`, case 4 for 720p or case 5 for 4K, plus the input and output options. The exact invocations, fixture paths, hashes, and worker timestamps are in the Xavier profiling archive under `paired-media-profile/three-XCEGQw/stream-sweep-mzbBa4`.

## Focused 4K Main10 → AVC repeat

Both schedulers already admitted independent Main10 decode and AVC encode on private surfaces. The repeat used the same 48-frame input, synchronized workers and alternating driver order. At one and two streams, each driver won five of ten paired throughput comparisons.

| Streams | Pairs | Median fps, preceding → generalized | Median first packet, ms | Median paired fps change |
|---|---:|---:|---:|---:|
| 1 | 10 | 54.62 → 54.68 | 285.9 → 287.8 | +0.21% |
| 2 | 10 | 101.93 → 101.26 | 285.0 → 288.0 | −0.22% |
| 3 | 8 | 126.17 → 120.69 | 305.3 → 330.4 | −5.19% |

The initial low-stream throughput deficits and the initial three-stream gain did not reproduce. The raw worker timestamps and hashes are under `main10-avc-low` and `main10-avc-repeat` in the same archive.
