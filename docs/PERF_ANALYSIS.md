# Performance analysis: why the TCP backend trails NIXL/UCX on large transfers

Analysis of the NIXLBench comparison recorded in
[`benchmarks/results/20261204T152811Z_nixlbench_tcp`](../benchmarks/results/20261204T152811Z_nixlbench_tcp):
omnikv-transfer is 1.6x NIXL (UCX, TCP) up to 64 KiB and level at 256 KiB, but
falls behind from 512 KiB on, levelling off at 3.1 to 3.6 GB/s against 3.9 to
4.4. This report finds the cause with Linux tooling on the benchmark host and
quantifies it with controlled experiments. **No code was changed** for it; the
experiments use an `LD_PRELOAD` shim and a plain-socket microbenchmark that
live under `benchmarks/nixlbench/analysis/`, outside the library's build.

Evidence: [`benchmarks/results/20261204T162440Z_perf_analysis`](../benchmarks/results/20261204T162440Z_perf_analysis)
(summaries, syscall counts, capture summaries, CSVs, figures). The scripts
that produced it are in [`benchmarks/nixlbench/analysis/`](../benchmarks/nixlbench/analysis).

## Summary

1. **Cause: the bulk path makes one blocking `send()` per 64 KiB, and one
   `recv()` per 64 KiB.** `WriteExact` and `ReadExact` in
   `include/omnikv-transfer/backend/tcp.hh` call `asio::write` / `asio::read`
   with `transfer_exactly(n)`, and ASIO's completion conditions never ask a
   stream for more than 65,536 bytes per operation
   (`asio::detail::default_max_transfer_size`). A 64 MiB frame therefore costs
   1,025 `send()` calls on the sender's worker thread and 1,024 `recv()` calls
   on the target's serve thread; UCX issues about one `sendmsg` and 32
   `recv()` calls for the same frame.
2. **A 65,536-byte write is not a whole number of segments.** The loopback MSS
   is 65,483 (65,536-byte MTU minus headers), so every write becomes one
   full-size segment plus a 53-byte segment, each with its own ACK. The
   data path pushes **twice the segments and 2 to 7 times the ACKs per byte**
   of UCX through the same kernel code, and the sender's thread, which is
   100% busy in the kernel, pays for both.
3. **Measured on the unmodified binary:** handing the kernel the same 64 KiB
   buffers in one `sendmsg` per frame raises throughput by **14 to 19%**
   (512 KiB to 64 MiB) and cuts latency by 13 to 16%, bringing it within a few
   percent of UCX: 3.96 vs 4.03 GB/s at 4 MiB, 3.68 vs 3.61 at 64 MiB
   (same-session baselines).
4. **Decomposed with plain sockets** (no library): removing the remainder
   segment alone (65,483-byte writes instead of 65,536) gives +11 to +14%;
   reducing 64 `send()` calls per MiB to one gives a further +3%.
5. **Not the cause:** socket buffer sizes (both engines autotune to the same
   limits), flow control (`sndbuf_limited` 0, `rwnd_limited` under 1%),
   retransmissions (0 bytes), cgroup CPU throttling (0 periods).
6. **Tail latency is not engine-specific.** Measured on the same footing
   (whole transfer, 4,096 iterations), omnikv-transfer's p99 at 4 MiB is
   1.52 ms against a 1.26 ms median and NIXL's 1.13 vs 1.03 ms; both have rare
   outliers of the same size (max 6.5 vs 6.4 ms). The sweep's "p99 4.3 ms" came
   from 63 samples per trial.
7. **Small transfers are already ahead** because the path is leaner: 2 `send()`
   + 4 futex per 4 KiB transfer on the initiator against UCX's 3 `sendmsg`,
   4.4 `epoll_wait`, 1.4 `recv()` and 1.4 `sched_yield`.

![Throughput vs transfer size, with and without the experiment](../benchmarks/results/20261204T162440Z_perf_analysis/plots/throughput_and_fix.png)

## Method and constraints

Same host, binary, command line and CPU pinning as the recorded sweep
(`benchmarks/nixlbench/run_sweep.sh`); `analysis/run_focused.sh` runs one
initiator + target pair at a single block size with more iterations and hooks
for observability. Sizes 4 KiB, 4 MiB and 64 MiB, two repeats per engine with
engine order swapped between repeats.

The benchmark host is an unprivileged container (Xeon Platinum 8255C VM,
kernel 5.4, 96 logical CPUs visible, 12-CPU cgroup quota), which decides what
an observer may do (`tools.txt` in the evidence directory):

| Tool | Available | Note |
|---|---|---|
| `perf` | no | `perf_event_open` fails with EPERM, even for user-space-only events: `kernel.perf_event_paranoid=3` and no `CAP_SYS_ADMIN`/`CAP_PERFMON` |
| sysctls | no | no `CAP_NET_ADMIN`; socket buffers above 208 KiB cannot be forced either (`SO_SNDBUF` clamps to `net.core.wmem_max`) |
| `strace` | yes | as parent of the traced process (`ptrace_scope=1`); inflates syscall times, counts and lengths exact |
| `ss`, `/proc` | yes | per-thread CPU time, context switches, runqueue wait; `tcp_info` via `ss -i` |
| `tcpdump` | yes | `CAP_NET_RAW` is present; loopback captures |
| `ftrace`, BPF, eBPF-based profilers | no | need `CAP_SYS_ADMIN` |

Without `perf`, kernel time is attributed through syscall accounting
(`strace -c -w`, timestamped timelines), `/proc` per-thread counters, kernel
TCP counters and `tcp_info`, and — decisively — controlled experiments that
change one parameter and watch throughput move.

### Baseline of this session

Observed runs, medians of two repeats (`tables.md`). Both engines came out 8
to 10% below the recorded sweep; the ratios did not move.

| Transfer | Engine | GB/s | latency us | initiator share of one CPU | CPU-s per GiB, initiator + target | segments out per GiB (sender socket) |
|---|---|---:|---:|---:|---:|---:|
| 4 KiB | omnikv-transfer | 0.282 | 14.5 | 185% | 6.53 + 3.45 | 416,491 |
| 4 KiB | NIXL (UCX/TCP) | 0.165 | 24.8 | 95% | 6.97 + 7.03 | 959,121 |
| 4 MiB | omnikv-transfer | 3.299 | 1,272 | 199% | 0.581 + 0.213 | 25,046 |
| 4 MiB | NIXL (UCX/TCP) | 4.026 | 1,042 | 93% | 0.274 + 0.295 | 11,980 |
| 64 MiB | omnikv-transfer | 2.990 | 22,444 | 200% | 0.704 + 0.294 | 31,421 |
| 64 MiB | NIXL (UCX/TCP) | 3.609 | 18,596 | 98% | 0.297 + 0.304 | 15,743 |

The initiator share counts every thread of the process. For omnikv-transfer
one of its two cores is the benchmark thread spinning on `Ready()` (Finding
4); for UCX the benchmark thread itself does the transfer.

## Finding 1: one syscall per 64 KiB, in both directions

### Source

`include/omnikv-transfer/backend/tcp.hh`:

```cpp
Status WriteExact(const void* data, std::size_t n) {                 // line 75
  ...
  asio::write(socket_, asio::buffer(data, n), asio::transfer_exactly(n), ec);
}
Status ReadExact(void* data, std::size_t n) {                        // line 66
  ...
  asio::read(socket_, asio::buffer(data, n), asio::transfer_exactly(n), ec);
}
```

ASIO's synchronous `write` is a loop around `write_some`, and the completion
condition bounds every pass (`asio/impl/write.hpp`, `asio/completion_condition.hpp`):

```cpp
enum default_max_transfer_size_t { default_max_transfer_size = 65536 };   // line 31
...
std::size_t operator()(const Error& err, std::size_t bytes_transferred)   // transfer_exactly_t, line 92
{
  return (!!err || bytes_transferred >= size_) ? 0 :
    (size_ - bytes_transferred < default_max_transfer_size
      ? size_ - bytes_transferred : std::size_t(default_max_transfer_size));
}
```

`transfer_all()` returns the same 65,536. So `WriteExact(payload, 64 MiB)`
is 1,024 blocking `send()` calls of 65,536 bytes each, and `ReadExact` mirrors
it on the target. (Read from the vendored ASIO 1.39.0; the trace below is from
the benchmark binary, built against NIXLBench's 1.38.2.)

### Syscalls (strace)

Per 64 MiB frame (`strace/*/trace_summary.txt`):

| | omnikv-transfer | NIXL / UCX |
|---|---|---|
| sender | 1 `sendto` 16 B + **1,024 `sendto` of 64 KiB** | ~1 `sendmsg` of 64 MiB + 25 B (at times split in two) |
| receiver | **1,024 `recvfrom`, each asking for 64 KiB** | ~32 `recvfrom`, about 2 MiB returned each |
| sender waits | `futex` 0 to 3 per frame | `futex`, `epoll_wait`, `sched_yield` |

Per GiB transferred, including warmup (`strace_counts.csv`):

| Transfer | Engine | role | send calls | recv calls | payload carrier: calls/GiB, mean bytes |
|---|---|---|---:|---:|---|
| 64 MiB | omnikv-transfer | initiator | 16,443 | 43 | `sendto`: 16,407, 64 KiB |
| 64 MiB | omnikv-transfer | target | 17 | 16,440 | `recvfrom`: 16,418, 64 KiB |
| 64 MiB | NIXL (UCX/TCP) | initiator | 131 | 1,589 | `sendmsg`: 51, 20 MiB |
| 64 MiB | NIXL (UCX/TCP) | target | 88 | 2,852 | `recvfrom`: 1,464, 716 KiB |
| 4 MiB | omnikv-transfer | initiator | 16,703 | 61 | `sendto`: 16,649, 63 KiB |
| 4 MiB | NIXL (UCX/TCP) | initiator | 887 | 2,719 | `sendmsg`: 772, 1,358 KiB |

No `EAGAIN` ever occurs: the socket is blocking, the sender's thread sits in
the kernel for the whole frame, and it is the bottleneck. At 4 MiB the
worker thread shows 5.0 s of system time over a 5.3 s run, all but 0.02 s of
its CPU time. That is 19.8 us per 64 KiB write (the 1.27 ms transfer over
64 writes) and 21.9 us at 64 MiB, against 16.0 and 17.9 us per 64 KiB inside
UCX's `postXferReq`.

### On the wire (tcpdump on `lo`)

| 64 MiB run | omnikv-transfer | NIXL / UCX |
|---|---|---|
| data packets | 67,313 | 33,586 |
| most common lengths | **65,483 B x 33,637 and 53 B x 33,637** | 65,483 B x 33,472, plus 64 header packets |
| pure ACKs from the receiver | 33,665 | 16,707 |

65,536 = 65,483 + 53: each write is one MSS-sized segment plus a 53-byte
remainder segment, and the receiver ACKs both. Kernel counters agree
(`baseline/*/summary.txt`, 4 MiB): 806,126 segments sent against 427,783 for
the same 16 GiB, 804,642 `NET_RX` softirqs against 421,667, 268,407 ACKs
against 36,532; the sender socket reports 25,046 to 31,421 segments out per
GiB against NIXL's 11,980 to 15,743.

Each 53-byte segment costs a full pass through the loopback stack on the
sender's CPU (transmit, `NET_RX` softirq, receive-queue processing, wakeup of
the receiver) plus an ACK, for 0.08% of the data. That is the work UCX does
not do.

## Finding 2: what removing it is worth

### A/B on the unmodified binary

`shims/gather_send.c` is an `LD_PRELOAD` shim, loaded into the initiator
only, that keeps the 64 KiB buffers aside and hands them to the kernel
together in one `sendmsg` with many iovecs (no copy; order on the connection
unchanged; verified byte-exact against a run without it). Everything else is
the same binary, arguments and pinning. `stash1` is the control: the same
number of `sendmsg` calls as the plain run, each deferred by one, which
isolates the effect of the shim reporting a buffered call as sent.

| Transfer | `sendmsg` the TCP path issues | GB/s | vs plain | latency us |
|---|---|---:|---:|---:|
| 512 KiB | plain, 9 per frame | 3.759 | | 139.5 |
| 512 KiB | stash1 (control) | 3.766 | +0.2% | 139.2 |
| 512 KiB | 8 per MiB | 3.990 | +6.1% | 131.4 |
| 512 KiB | 1 per MiB | 4.268 | +13.5% | 122.9 |
| 512 KiB | one per frame | **4.300** | **+14.4%** | **121.9** |
| 1 MiB | plain, 17 per frame | 3.539 | | 296.2 |
| 1 MiB | stash1 (control) | 3.568 | +0.8% | 293.9 |
| 1 MiB | 8 per MiB | 3.788 | +7.0% | 276.8 |
| 1 MiB | 1 per MiB | 4.122 | +16.5% | 254.4 |
| 1 MiB | one per frame | **4.147** | **+17.2%** | **252.9** |
| 4 MiB | plain, 65 per frame | 3.443 | | 1218.3 |
| 4 MiB | stash1 (control) | 3.531 | +2.6% | 1187.7 |
| 4 MiB | 8 per MiB | 3.677 | +6.8% | 1140.6 |
| 4 MiB | 1 per MiB | 3.905 | +13.4% | 1074.1 |
| 4 MiB | one per frame | **3.958** | **+15.0%** | **1059.7** |
| 64 MiB | plain, 1,025 per frame | 3.087 | | 21740 |
| 64 MiB | stash1 (control) | 3.050 | -1.2% | 22000 |
| 64 MiB | 8 per MiB | 3.299 | +6.9% | 20342 |
| 64 MiB | 1 per MiB | 3.545 | +14.9% | 18928 |
| 64 MiB | one per frame | **3.677** | **+19.1%** | **18251** |

Plain is the median of a run before and after the shim runs. With one
`sendmsg` per frame the sender's kernel CPU time drops from 0.26 to 0.34
CPU-seconds per GiB to 0.23 to 0.27, the target's from 0.17 to 0.29 to 0.16
to 0.24, and the sender socket's segment count from 24,805 to 31,530 per GiB
to 15,320 to 17,996, the same as NIXL's.

![Dose-response of the sendmsg batch size](../benchmarks/results/20261204T162440Z_perf_analysis/plots/sendmsg_gathering.png)

Against the baselines of the same session (NIXL 4.026 GB/s at 4 MiB and
3.609 at 64 MiB; it was not run at 512 KiB and 1 MiB) the shimmed binary is
within 2%: 3.958 against 4.026 and 3.677 against 3.609. The within-session
comparison is the one to read: both engines measured 8 to 10% below the
recorded sweep during this session. Against the recorded 7-trial medians
(NIXL 4.14 to 4.40 GB/s from 512 KiB to 4 MiB, 4.02 at 64 MiB) the shimmed
binary is 4% ahead at 512 KiB and 3 to 10% behind from 1 MiB up. The receive
side still makes 64 `recv()` calls per MiB in every shim run, which the shim
does not touch.

The control is flat at 512 KiB and 1 MiB, +2.6% at 4 MiB and -1.2% at 64 MiB,
so the deferral itself accounts for at most about 2% of the effect.

### Decomposition with plain sockets

`microbench/tcp_stream_bench.c` replicates the write pattern with no library:
two threads over loopback TCP, a 16-byte header, then the payload in
`send()` calls of a chosen size, the receiver reading straight into the
destination.

| Bytes per `send()` | 4 MiB message GB/s | 64 MiB message GB/s | sender CPU-s/GiB (4 MiB) |
|---|---:|---:|---:|
| 32,768 | 2.63 | 2.60 | 0.401 |
| **65,536** (ASIO's step) | **3.01** | **2.87** | **0.350** |
| 65,472 | 3.37 | 3.20 | 0.312 |
| **65,483** (one MSS) | **3.35** | **3.27** | **0.315** |
| 131,072 | 3.14 | 3.15 | 0.335 |
| 262,144 | 3.27 | 3.26 | 0.322 |
| 1,048,576 | 3.37 | 3.44 | 0.312 |
| 16,777,216 | whole message | 3.57 | |
| whole message, one call | 3.43 to 3.47 | 3.49 | 0.301 to 0.306 |

- 65,536 against 65,483 is the remainder segment alone, at an identical 64
  `send()` calls per MiB: **+11 to +14%**.
- 65,483 against one call for the whole message is the syscall count alone:
  **+3%** at 4 MiB, **+7%** at 64 MiB.
- Halving the segment size (32,768 against 65,483) costs 21%: the cost is per
  segment.

Caveat: the microbenchmark's absolute numbers sit 10 to 15% below the
library's at the same write pattern (3.0 against 3.4 GB/s at 4 MiB), and
thread placement alone moves them by about 10% (`microbench_placement.txt`).
The reason for the offset was not identified; the table is therefore read for
its relative steps, which are far larger than that spread and reproduce in
the A/B on the real binary.

![Plain sockets: chunk size sweep](../benchmarks/results/20261204T162440Z_perf_analysis/plots/microbench_chunk_sweep.png)

## Finding 3: what was ruled out

| Hypothesis | Evidence | Verdict |
|---|---|---|
| Socket buffer sizes | UCX leaves them on kernel autotuning too (`UCX_TCP_SNDBUF=auto`, `UCX_TCP_RCVBUF=auto`); both senders reach the 4 MiB autotune maximum (`skmem tb=4194304`), omnikv-transfer's receiver the 6 MiB one | same for both |
| Send buffer or receive window limits the sender | `tcp_info` over 4 s at 4 MiB: `busy 4308ms`, `sndbuf_limited` not reported (0), `rwnd_limited` 0 to 0.9% at 64 MiB | no |
| Retransmissions, drops | `bytes_retrans` 0 on the sender socket; `RetransSegs` unchanged; cgroup throttling 0 periods | no |
| Congestion control or ACK behaviour of the stack | cubic for both; same MSS 65,483 and pmtu 65,535 on both connections | same |
| Thread handoff per transfer (`Submit` to worker) | 2.5 to 3.5 us per transfer, flat with size; 0.7 voluntary context switches per iteration on the sender | negligible at large sizes |
| Tail latency from the engine | see below | no |

One difference on the side: Hystart (delay-based slow-start exit) settled at
`ssthresh` 26 segments for omnikv-transfer and 97 for UCX, an effect of the
extra small segments and ACKs. With in-flight demand of about 100 KiB at
these rates, 28 segments are not a limit.

## Finding 4: CPU cost

Per-thread `/proc` counters over the transfers, CPU-seconds per GiB
(`cpu_per_thread.png`; NIXLBench's benchmark thread busy-polls the completion
API, `getXferStatus` for UCX and `TransferFuture::Ready()` for omnikv-transfer):

| Transfer | Engine | initiator main thread user + sys | initiator worker threads | target threads | initiator share of one CPU |
|---|---|---:|---:|---:|---:|
| 4 MiB | omnikv-transfer | 0.290 + 0.001 | 0.290 | 0.003 + 0.210 | 199% |
| 4 MiB | NIXL (UCX/TCP) | 0.004 + 0.270 | 0 | 0.040 + 0.255 | 93% |
| 64 MiB | omnikv-transfer | 0.352 + 0.000 | 0.351 | 0.002 + 0.294 | 200% |
| 64 MiB | NIXL (UCX/TCP) | 0.001 + 0.297 | 0 | 0.022 + 0.282 | 98% |

- omnikv-transfer runs the transfer on the engine's worker thread while the
  benchmark thread spins on `Ready()`: **two busy cores against one**. The
  spinning half (0.29 to 0.35 CPU-s per GiB of pure user time) moves no data.
  It is the stock NIXLBench poll loop; a caller that blocks (`Get()`) would
  not pay it, but a poller does.
- The half that moves data, the worker, is entirely system time and fully
  busy; UCX's sender thread does the same job on 7 to 15% less kernel time
  per GiB because it hands the kernel fewer, larger requests.
- On the target, omnikv-transfer's serve thread sleeps and wakes once per
  64 KiB `recv()`: 981 voluntary context switches per 64 MiB transfer, 30 per
  4 MiB transfer. UCX's progress thread busy-polls (`epoll_wait`,
  `sched_yield`) and makes 0.1. Neither side's receive path is the
  bottleneck here, but the receive side carries the same 64 KiB granularity.

![CPU-seconds per GiB per thread](../benchmarks/results/20261204T162440Z_perf_analysis/plots/cpu_per_thread.png)

## Finding 5: latency

Per-iteration latency of one transfer, post + post-to-completion, which is
the whole transfer for both engines (UCX moves data inside `post`,
omnikv-transfer after it):

| Transfer | Engine | p50 us | p90 us | p99 us | max us | iterations above 1.5x p50 |
|---|---|---:|---:|---:|---:|---:|
| 4 KiB | omnikv-transfer | 15 | 17 | 22 | 4,856 | 1,531 of 262,144 |
| 4 KiB | NIXL (UCX/TCP) | 24 | 26 | 30 | 6,636 | 312 of 262,144 |
| 4 MiB | omnikv-transfer | 1,260 | 1,319 | 1,524 | 6,486 | 13 of 4,096 |
| 4 MiB | NIXL (UCX/TCP) | 1,032 | 1,068 | 1,131 | 6,350 | 10 of 4,096 |
| 64 MiB | omnikv-transfer | 22,336 | 22,991 | 25,778 | 37,332 | 2 of 1,024 |
| 64 MiB | NIXL (UCX/TCP) | 18,252 | 19,368 | 27,169 | 39,998 | 11 of 1,024 |

- The large-transfer latency is the throughput: the same 1.2x factor as
  the bandwidth gap, and the shim removes it along with the gap
  (1.06 ms against 1.22 ms per 4 MiB transfer).
- omnikv-transfer's distribution is wider (p99 1.21x p50 at 4 MiB against
  1.10x), and both engines show rare outliers of several milliseconds of the
  same magnitude (6.5 against 6.4 ms). Their size does not scale with the
  engine, and nothing in the counters or traces ties them to the data path:
  no retransmission, no throttling, no buffer pressure in the runs they
  occur in.
- The sweep's "p99 4.3 ms at 4 MiB" is not reproduced with more samples: with
  63 iterations per trial, a p99 is one of the two slowest.
- At 4 KiB, 0.58% of omnikv-transfer's iterations exceed 1.5x the median
  against 0.12% for UCX: the thread handoff (`Submit` wakes the worker with a
  futex) exposes small transfers to scheduler noise more than UCX's in-thread
  progress does. The median is still 9 us lower.

![Latency distribution at 4 MiB](../benchmarks/results/20261204T162440Z_perf_analysis/plots/latency_distribution.png)

## Small transfers

Up to 64 KiB omnikv-transfer delivers 1.6x UCX's throughput. Syscalls per
4 KiB transfer (`strace_counts.csv`, timelines):

| | omnikv-transfer | NIXL / UCX |
|---|---|---|
| initiator | 2 `send` (16 B header, 4 KiB payload), 4 futex | 3 `sendmsg` (64 B, 25 B, 4,121 B), 4.4 `epoll_wait`, 1.4 `recv`, 1.4 `sched_yield` |
| target | 2 `recv`, 3 futex | 2 `recv`, 2 `send`, 4.7 `epoll_wait`, 1.4 `sched_yield` |
| CPU-s per GiB, initiator + target | 6.5 + 3.5 | 7.0 + 7.0 |

UCX pays for its own framing, two small control writes next to the data one
(UCX's PUT protocol, which also carries the notification NIXLBench attaches
to every request), and for progress through `epoll`; omnikv-transfer pays a
futex wake and one scheduler hop. What remains on its side:

- **Two writes per frame.** The 16-byte header is its own segment with its
  own ACK before the payload follows (capture: `16 B x 5,119`, `4,096 B x
  5,118`, 5,143 pure ACKs for 10,239 data packets).
- **The worker handoff**: `Submit` returns in 2.5 us, the worker then has to
  be scheduled; 3 thread wakeups per transfer (benchmark to worker, kernel to
  serve thread, serve thread to the target's `WaitForBytes`).

## Recommendations

Not applied; ordered by measured value.

1. **Do not go through `asio::write(..., transfer_exactly(n))` for bulk
   data.** Loop `socket_.write_some()` over the payload with a large step
   yourself, e.g. 1 MiB, and the matching `read_some()` on the receive side.
   `write_some` makes one syscall for whatever it is given; the 64 KiB cap
   lives in the completion conditions. Expected from the A/B: +14 to 19%
   throughput and -13 to -16% latency from 512 KiB up, on the send side alone.
2. **Choose a step that keeps the remainder rare.** Any step that is large
   against the path MSS does: with 1 MiB the leftover is one 53-byte segment
   per MiB instead of per 64 KiB. Forcing an exact multiple of one MSS is not
   needed (the microbenchmark gives 3.37 GB/s for 1 MiB steps against 3.35 for
   MSS-sized steps) and the MSS differs per path.
3. **Send header and payload in one syscall**: a two-element buffer sequence
   per frame. Saves a syscall and a segment per frame. Not measured; if the
   two sends cost alike, one of them is roughly a quarter of the 14.5 us per
   4 KiB transfer. The payload loop in 1 has to start at the first
   `write_some` then.
4. **Offer a blocking wait and use it where polling is not required.**
   `TransferFuture::Get()` exists; NIXLBench's worker could call it instead of
   spinning on `Ready()`, halving the initiator's CPU footprint (two cores to
   one) at equal throughput. A caller-side choice, not a library defect.
5. **Optional, for small transfers: run the path on the calling thread** when
   the engine is configured for it. Removes the `Submit` handoff (2.5 us plus
   a scheduling hop of the 14.5 us per 4 KiB transfer) and the futex pair.
6. **Re-check the receive side after 1.** The A/B only changed the sender;
   the receiver's 64 `recv()` calls per MiB and one sleep/wake per chunk
   remain; what is still behind UCX against the recorded sweep medians is
   most likely there, but that was not measured.

## Limitations

- One host, one session, loopback TCP only; the container's kernel is 5.4 and
  the neighbour load varies (both engines measured 8 to 10% below the
  recorded sweep during this session). Every claim rests on within-session
  comparisons, not on absolute numbers.
- Two repeats per point; the spread between repeats is a few percent, smaller
  than every effect quoted.
- `strace` and `tcpdump` inflate the times they show: syscall durations and
  packet gaps under tracing are not quoted as absolute costs. Counts, lengths
  and order are exact.
- The shim reports a buffered call as sent before the kernel has the bytes;
  its control (`stash1`) bounds the effect of that at 2%.
- The microbenchmark's offset against the library is unexplained (see above).
- `perf` being unavailable, there is no instruction-level profile; the
  kernel-side attribution is by syscall accounting and experiment.

## Reproduce

On the benchmark host with the environment of
`benchmarks/nixlbench/env/build-all.sh`:

```sh
bash benchmarks/nixlbench/analysis/battery.sh <results_dir>            # all phases
python3 benchmarks/nixlbench/analysis/collect_analysis.py <results_dir>  # tables.md, CSVs
python3 benchmarks/nixlbench/analysis/plot_analysis.py <results_dir>     # plots/
```

Phases: `tools baseline strace tcpdump experiments microbench`. A single
pair under a tool:

```sh
INITIATOR_WRAP='strace -f -ttt -T -o /tmp/i.strace -e trace=sendto,recvfrom,futex' \
  bash benchmarks/nixlbench/analysis/run_focused.sh /tmp/run omnikv 67108864 64 16
python3 benchmarks/nixlbench/analysis/analyze_trace.py /tmp/run
```

## Evidence index

All under [`benchmarks/results/20261204T162440Z_perf_analysis/`](../benchmarks/results/20261204T162440Z_perf_analysis):

| Path | Content |
|---|---|
| `tools.txt` | what the container allows an observer, sysctls, offloads, host |
| `tables.md` | every table of this report, generated |
| `baseline_runs.csv`, `baseline/*/summary.txt` | observed runs of both engines: per-thread CPU, context switches, socket state, kernel counters, latency percentiles |
| `baseline/*/ss_samples.txt`, `thread_samples.tsv` | raw `ss -tinpms` and `/proc` samples of the baseline |
| `experiments.csv`, `experiments/*/summary.txt`, `gather.log` | the A/B with the send-gathering shim |
| `strace_counts.csv`, `strace/*_counts/*.strace` | syscall counts and wall time per call |
| `strace/*/trace_summary.txt` | timelines summarized: per thread, per fd, per transfer |
| `captures.csv`, `tcpdump/*/capture_summary.txt`, `packets.txt.gz` | loopback captures (4 KiB, 64 MiB, both engines) |
| `microbench.csv`, `microbench_extra.csv`, `microbench_placement.txt` | plain-socket sweep and its placement check |
| `plots/*.png` | the figures |
| `battery_*.log` | the battery's console output |

Not kept (regenerable, 220 MB): raw strace timelines, pcap files, 4 KiB
per-iteration sample dumps.
