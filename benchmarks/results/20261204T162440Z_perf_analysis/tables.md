## Baseline: observed runs, medians of the repeats

| Transfer | Engine | GB/s | latency us | post us | post->completion us | p99 us | initiator CPU (share of one CPU) | initiator CPU-s/GiB user + sys | target CPU-s/GiB user + sys | context switches/iteration I / T | segs out per GiB (sender socket) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 4 KiB | omnikv-transfer | 0.282 | 14.5 | 2.5 | 11.9 | 18 | 185% | 3.254 + 3.279 | 0.281 + 3.170 | 0.7 / 1.9 | 416491 |
| 4 KiB | NIXL (UCX/TCP) | 0.165 | 24.8 | 8.9 | 15.8 | 22 | 95% | 1.167 + 5.799 | 1.231 + 5.799 | 0.0 / 0.0 | 959121 |
| 4 MiB | omnikv-transfer | 3.299 | 1271.5 | 3.5 | 1268.0 | 1519 | 199% | 0.291 + 0.290 | 0.003 + 0.210 | 0.7 / 30.3 | 25046 |
| 4 MiB | NIXL (UCX/TCP) | 4.026 | 1041.8 | 1024.5 | 17.2 | 31 | 93% | 0.004 + 0.270 | 0.040 + 0.255 | 0.0 / 0.0 | 11980 |
| 64 MiB | omnikv-transfer | 2.990 | 22444.1 | 3.0 | 22441.0 | 25842 | 200% | 0.354 + 0.350 | 0.002 + 0.294 | 1.1 / 981.1 | 31421 |
| 64 MiB | NIXL (UCX/TCP) | 3.609 | 18595.7 | 18301.9 | 293.5 | 14234 | 98% | 0.001 + 0.297 | 0.022 + 0.282 | 0.4 / 0.1 | 15743 |

Initiator CPU split per GiB (medians): main thread user, main thread sys, all other threads; NIXLBench's benchmark thread busy-polls the completion API on the main thread.

| Transfer | Engine | main thread user | main thread sys | other threads |
|---|---|---:|---:|---:|
| 4 KiB | omnikv-transfer | 2.874 | 0.655 | 3.002 |
| 4 KiB | NIXL (UCX/TCP) | 1.166 | 5.797 | 0.000 |
| 4 MiB | omnikv-transfer | 0.290 | 0.001 | 0.290 |
| 4 MiB | NIXL (UCX/TCP) | 0.004 | 0.270 | 0.000 |
| 64 MiB | omnikv-transfer | 0.352 | 0.000 | 0.351 |
| 64 MiB | NIXL (UCX/TCP) | 0.001 | 0.297 | 0.000 |

Per-iteration latency of the baseline runs (post + post->completion, the whole transfer for either engine), medians of the repeats:

| Transfer | Engine | p50 us | p90 us | p99 us | max us | >1.5x p50 | >2x p50 | samples |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| 4 KiB | omnikv-transfer | 15 | 17 | 22 | 4856 | 1531 | 129 | 262144 |
| 4 KiB | NIXL (UCX/TCP) | 24 | 26 | 30 | 6636 | 312 | 122 | 262144 |
| 4 MiB | omnikv-transfer | 1260 | 1319 | 1524 | 6486 | 13 | 8 | 4096 |
| 4 MiB | NIXL (UCX/TCP) | 1032 | 1068 | 1131 | 6350 | 10 | 9 | 4096 |
| 64 MiB | omnikv-transfer | 22336 | 22991 | 25778 | 37332 | 2 | 0 | 1024 |
| 64 MiB | NIXL (UCX/TCP) | 18252 | 19368 | 27169 | 39998 | 11 | 2 | 1024 |

Sender socket over the run (`ss -i`), medians of the repeats:

| Transfer | Engine | send buffer B | rcv buffer B (target) | sndbuf-limited | rwnd-limited | bytes retransmitted | cgroup throttled periods |
|---|---|---:|---:|---|---|---:|---:|
| 4 KiB | omnikv-transfer | 2626560 | 6291456 | 0 (not reported) | 0 (not reported) | 0 | 0 |
| 4 KiB | NIXL (UCX/TCP) | 2626560 | 131072 | 0 (not reported) | 0 (not reported) | 0 | 0 |
| 4 MiB | omnikv-transfer | 4194304 | 6291456 | 0 (not reported) | 0 (not reported) | 0 | 0 |
| 4 MiB | NIXL (UCX/TCP) | 4194304 | 131072 | 0 (not reported) | 4ms(0.1%) | 0 | 0 |
| 64 MiB | omnikv-transfer | 4194304 | 6291456 | 0 (not reported) | 152ms(0.7%) | 0 | 0 |
| 64 MiB | NIXL (UCX/TCP) | 4194304 | 6291456 | 0 (not reported) | 168ms(0.9%) | 0 | 0 |

## Experiments: the same binary with the send-gathering shim

Throughput (GB/s) and latency (us) per transfer; `sendmsg per MiB` is what the initiator's TCP path issues, the frame header included.

| Transfer | run | sendmsg per MiB | GB/s | vs plain | latency us | p99 us | max us | initiator CPU-s/GiB (sys) | target CPU-s/GiB (sys) | segs out per GiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 512 KiB | plain | 16 + 1/size | 3.771 | +0.3% | 139.0 | 145 | 4034 | 0.548 (0.272) | 0.193 (0.189) | 29956 |
| 512 KiB | stash1 | 16 + 1/size | 3.766 | +0.2% | 139.2 | 142 | 4014 | 0.562 (0.276) | 0.193 (0.187) | 33852 |
| 512 KiB | stash2 | 8 | 3.990 | +6.1% | 131.4 | 136 | 4019 | 0.474 (0.235) | 0.163 (0.158) | 21066 |
| 512 KiB | stash16 | 1 | 4.268 | +13.5% | 122.9 | 126 | 4119 | 0.461 (0.229) | 0.158 (0.155) | 17330 |
| 512 KiB | stash1024 | max(1/16, 1/size) | 4.300 | +14.4% | 121.9 | 126 | 4034 | 0.462 (0.230) | 0.161 (0.155) | 17996 |
| 512 KiB | plain2 | 16 + 1/size | 3.746 | -0.3% | 140.0 | 170 | 4103 | 0.525 (0.262) | 0.188 (0.182) | 29812 |
| 1 MiB | plain | 16 + 1/size | 3.536 | -0.1% | 296.5 | 369 | 4460 | 0.599 (0.297) | 0.200 (0.197) | 31241 |
| 1 MiB | stash1 | 16 + 1/size | 3.568 | +0.8% | 293.9 | 346 | 4290 | 0.547 (0.269) | 0.184 (0.181) | 30116 |
| 1 MiB | stash2 | 8 | 3.788 | +7.0% | 276.8 | 284 | 4168 | 0.557 (0.279) | 0.189 (0.184) | 24651 |
| 1 MiB | stash16 | 1 | 4.122 | +16.5% | 254.4 | 261 | 4196 | 0.506 (0.253) | 0.175 (0.172) | 17078 |
| 1 MiB | stash1024 | max(1/16, 1/size) | 4.147 | +17.2% | 252.9 | 258 | 4031 | 0.468 (0.234) | 0.162 (0.159) | 15363 |
| 1 MiB | plain2 | 16 + 1/size | 3.542 | +0.1% | 296.0 | 337 | 4961 | 0.570 (0.285) | 0.191 (0.188) | 30452 |
| 4 MiB | plain | 16 + 1/size | 3.462 | +0.5% | 1211.7 | 1322 | 4969 | 0.517 (0.257) | 0.176 (0.174) | 26193 |
| 4 MiB | stash1 | 16 + 1/size | 3.531 | +2.6% | 1187.7 | 1229 | 4458 | 0.567 (0.281) | 0.184 (0.183) | 26615 |
| 4 MiB | stash2 | 8 | 3.677 | +6.8% | 1140.6 | 1246 | 7639 | 0.491 (0.244) | 0.169 (0.167) | 21050 |
| 4 MiB | stash16 | 1 | 3.905 | +13.4% | 1074.1 | 1194 | 7673 | 0.508 (0.253) | 0.169 (0.166) | 16369 |
| 4 MiB | stash1024 | max(1/16, 1/size) | 3.958 | +15.0% | 1059.7 | 1110 | 4918 | 0.490 (0.245) | 0.168 (0.165) | 15320 |
| 4 MiB | plain2 | 16 + 1/size | 3.424 | -0.5% | 1224.9 | 1383 | 4928 | 0.569 (0.283) | 0.192 (0.190) | 24805 |
| 64 MiB | plain | 16 + 1/size | 3.104 | +0.6% | 21619.6 | 30141 | 37165 | 0.673 (0.335) | 0.288 (0.286) | 30604 |
| 64 MiB | stash1 | 16 + 1/size | 3.050 | -1.2% | 22000.0 | 28735 | 35926 | 0.686 (0.339) | 0.290 (0.288) | 31276 |
| 64 MiB | stash2 | 8 | 3.299 | +6.9% | 20342.0 | 29059 | 34715 | 0.619 (0.307) | 0.272 (0.269) | 23122 |
| 64 MiB | stash16 | 1 | 3.545 | +14.9% | 18928.3 | 26860 | 33693 | 0.596 (0.296) | 0.253 (0.251) | 16792 |
| 64 MiB | stash1024 | max(1/16, 1/size) | 3.677 | +19.1% | 18251.3 | 27191 | 33528 | 0.551 (0.274) | 0.239 (0.238) | 15500 |
| 64 MiB | plain2 | 16 + 1/size | 3.070 | -0.6% | 21860.5 | 28510 | 37986 | 0.688 (0.342) | 0.294 (0.291) | 31530 |

By size, medians of the two plain runs against the best shim run:

| Transfer | plain GB/s | plain latency us | whole frame per sendmsg | GB/s | vs plain | latency us |
|---|---:|---:|---|---:|---:|---:|
| 512 KiB | 3.759 | 139.5 | one | 4.300 | +14.4% | 121.9 |
| 1 MiB | 3.539 | 296.2 | one | 4.147 | +17.2% | 252.9 |
| 4 MiB | 3.443 | 1218.3 | one | 3.958 | +15.0% | 1059.7 |
| 64 MiB | 3.087 | 21740.0 | one | 3.677 | +19.1% | 18251.3 |

## Syscalls per GiB transferred (strace -f -c, both roles; whole run incl. warmup and setup)

| Transfer | Engine | Role | send calls/GiB | recv calls/GiB | epoll_wait/GiB | futex/GiB | sched_yield/GiB | payload carrier | its calls/GiB | mean bytes per call | wall us per call |
|---|---|---|---:|---:|---:|---:|---:|---|---:|---:|---:|
| 4 KiB | omnikv-transfer | initiator | 526850 | 693 | 347 | 1049706 | 0 | sendto | 524394 | 2 KiB | 12.3 |
| 4 KiB | omnikv-transfer | target | 271 | 524921 | 317 | 786779 | 0 | recvfrom | 524559 | 2 KiB | 28.7 |
| 4 MiB | omnikv-transfer | initiator | 16703 | 61 | 32 | 1028 | 0 | sendto | 16649 | 63 KiB | 25.6 |
| 4 MiB | omnikv-transfer | target | 24 | 16697 | 24 | 799 | 0 | recvfrom | 16665 | 63 KiB | 26.2 |
| 64 MiB | omnikv-transfer | initiator | 16443 | 43 | 23 | 90 | 0 | sendto | 16407 | 64 KiB | 26.3 |
| 64 MiB | omnikv-transfer | target | 17 | 16440 | 17 | 70 | 0 | recvfrom | 16418 | 64 KiB | 26.4 |
| 4 KiB | NIXL (UCX/TCP) | initiator | 789658 | 361654 | 1145599 | 633 | 370848 | sendmsg | 786462 | 1 KiB | 11.2 |
| 4 KiB | NIXL (UCX/TCP) | target | 525177 | 544907 | 1228122 | 512 | 373275 | recvfrom | 522675 | 2 KiB | 10.8 |
| 4 MiB | NIXL (UCX/TCP) | initiator | 887 | 2719 | 3105 | 40 | 31264 | sendmsg | 772 | 1358 KiB | 340.6 |
| 4 MiB | NIXL (UCX/TCP) | target | 591 | 4759 | 6628 | 45 | 27443 | recvfrom | 2796 | 375 KiB | 65.1 |
| 64 MiB | NIXL (UCX/TCP) | initiator | 131 | 1589 | 441 | 36 | 23016 | sendmsg | 51 | 20632 KiB | 5449.0 |
| 64 MiB | NIXL (UCX/TCP) | target | 88 | 2852 | 3380 | 29 | 22794 | recvfrom | 1464 | 716 KiB | 145.9 |

## Loopback captures (tcpdump on lo; tracing inflates the gaps)

| Run | data packets | data MiB | most common data packet lengths | pure ACKs from the receiver | ACK per data packet | ACK covers a data packet after (median us) | gaps between data packets p50 / p99 us |
|---|---:|---:|---|---:|---:|---:|---:|
| NIXL (UCX/TCP) 4 KiB | 15,349 | 21 | 4121 B x5116, 25 B x5115, 64 B x5115, 42 B x1 | 5,640 | 0.367 | 6.9 | 6.0 / 19.1 |
| NIXL (UCX/TCP) 64 MiB | 33,586 | 2,092 | 65483 B x33472, 25 B x32, 64 B x32, 54297 B x31 | 16,707 | 0.497 | 16.2 | 16.0 / 31.9 |
| omnikv-transfer 4 KiB | 10,239 | 20 | 16 B x5119, 4096 B x5118, 4 B x1, 9 B x1 | 5,143 | 0.502 | 4.1 | 7.2 / 12.2 |
| omnikv-transfer 64 MiB | 67,313 | 2,102 | 65483 B x33637, 53 B x33637, 16 B x33, 32768 B x4 | 33,665 | 0.500 | 16.0 | 12.9 / 20.0 |

## Plain sockets (tcp_stream_bench.c): 16 B header, then the payload in send() calls of `chunk` bytes; receiver reads into the destination

| Message | send chunk | recv request | GB/s | sender CPU-s/GiB | receiver CPU-s/GiB |
|---|---|---:|---:|---:|---:|
| 4 MiB | 64 KiB | all remaining | 3.012 | 0.350 | 0.294 |
| 4 MiB | 64 KiB | 1 MiB | 2.887 | 0.364 | 0.301 |
| 4 MiB | 65483 B | all remaining | 3.348 | 0.315 | 0.265 |
| 4 MiB | 65483 B | 1 MiB | 3.342 | 0.315 | 0.266 |
| 4 MiB | 65472 B | all remaining | 3.374 | 0.312 | 0.264 |
| 4 MiB | 65472 B | 1 MiB | 3.343 | 0.315 | 0.266 |
| 4 MiB | 32 KiB | all remaining | 2.634 | 0.401 | 0.328 |
| 4 MiB | 32 KiB | 1 MiB | 2.630 | 0.401 | 0.329 |
| 4 MiB | 128 KiB | all remaining | 3.141 | 0.335 | 0.286 |
| 4 MiB | 128 KiB | 1 MiB | 3.074 | 0.341 | 0.288 |
| 4 MiB | 256 KiB | all remaining | 3.266 | 0.322 | 0.272 |
| 4 MiB | 256 KiB | 1 MiB | 3.266 | 0.322 | 0.270 |
| 4 MiB | 1 MiB | all remaining | 3.374 | 0.312 | 0.263 |
| 4 MiB | 1 MiB | 1 MiB | 3.385 | 0.310 | 0.261 |
| 4 MiB | whole message | all remaining | 3.465 | 0.303 | 0.261 |
| 4 MiB | whole message | 1 MiB | 3.485 | 0.301 | 0.262 |
| 4 MiB | whole message | all remaining | 3.431 | 0.306 | 0.263 |
| 4 MiB | whole message | 1 MiB | 3.459 | 0.303 | 0.262 |
| 64 MiB | 64 KiB | all remaining | 2.873 | 0.366 | 0.299 |
| 64 MiB | 64 KiB | 1 MiB | 2.965 | 0.354 | 0.297 |
| 64 MiB | 65483 B | all remaining | 3.270 | 0.322 | 0.266 |
| 64 MiB | 65483 B | 1 MiB | 3.272 | 0.322 | 0.266 |
| 64 MiB | 65472 B | all remaining | 3.202 | 0.328 | 0.270 |
| 64 MiB | 65472 B | 1 MiB | 3.193 | 0.328 | 0.272 |
| 64 MiB | 32 KiB | all remaining | 2.600 | 0.406 | 0.329 |
| 64 MiB | 32 KiB | 1 MiB | 2.598 | 0.406 | 0.329 |
| 64 MiB | 128 KiB | all remaining | 3.148 | 0.333 | 0.284 |
| 64 MiB | 128 KiB | 1 MiB | 3.154 | 0.332 | 0.284 |
| 64 MiB | 256 KiB | all remaining | 3.264 | 0.323 | 0.273 |
| 64 MiB | 256 KiB | 1 MiB | 3.226 | 0.325 | 0.275 |
| 64 MiB | 1 MiB | all remaining | 3.436 | 0.306 | 0.263 |
| 64 MiB | 1 MiB | 1 MiB | 3.351 | 0.314 | 0.266 |
| 64 MiB | 16 MiB | all remaining | 3.567 | 0.295 | 0.256 |
| 64 MiB | 16 MiB | 1 MiB | 3.476 | 0.302 | 0.261 |
| 64 MiB | whole message | all remaining | 3.494 | 0.301 | 0.257 |
| 64 MiB | whole message | 1 MiB | 3.464 | 0.303 | 0.261 |
