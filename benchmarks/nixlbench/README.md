# NIXLBench comparison: omnikv-transfer vs NIXL, CPU-to-CPU over TCP

This directory runs [NIXLBench](https://github.com/ai-dynamo/nixl/tree/main/benchmark/nixlbench)
itself, the C++ benchmark that ships with NIXL, against both transfer engines:

| engine | NIXLBench selection | data plane |
|---|---|---|
| `nixl` | `--worker_type=nixl --backend=UCX` | NIXL agent + UCX plugin, `UCX_TLS=tcp,cuda_copy` |
| `omnikv` | `--worker_type=omnikv` | `omnikv-transfer `TransferEngine` + `TcpTransport` |

Both run the same `nixlbench` binary with the same command line apart from the
worker selection, so the benchmark loop, timers, barriers and reporting are the
same stock code for both. Only the worker differs, the same way
`xferBenchNixlWorker` and `xferBenchNvshmemWorker` differ upstream.

## Contents

```
omnikv_worker/            the worker added to NIXLBench (src/worker/omnikv/)
patches/                  hooks into the stock NIXLBench files (76 added lines)
env/                      build scripts: host deps, UCX, NIXL, NIXLBench, omnikv-transfer
run_all.sh                one campaign: environment, UCX trace, correctness, sweep, plots
run_sweep.sh              N trial pairs of both engines with one configuration
ucx_proto_trace.sh        proves which UCX transport carries the NIXL transfers
system_info.sh            hardware / kernel / version record
collect_results.py        NIXLBench logs + raw samples -> CSVs and a table
plot_nixlbench.py         the Matplotlib figures
analysis/                 Linux-tool analysis of the gap: run_focused.sh, battery.sh,
                          analyzers, the LD_PRELOAD experiment and the plain-socket
                          microbenchmark (docs/PERF_ANALYSIS.md)
../results/<run>/         everything a campaign produced (see below)
```

## How the omnikv worker maps onto NIXLBench

| NIXLBench step | NIXL worker | omnikv worker |
|---|---|---|
| create a request | `createXferReq` | a slot's segment list |
| post | `postXferReq` | `TransferEngine::Submit()` |
| completion | poll `getXferStatus` | poll `TransferFuture::Ready()` |
| target-side progress | count notifications | count payload bytes landed in the window |
| peer wiring | metadata over the control socket, lazy UCX wireup | TCP handshake on a data-plane connection |

The stock files are touched only through `patches/`: a `--worker_type omnikv`
branch, the meson option `-Domnikv_transfer_path=<this repo>`, and an optional
dump of every per-iteration sample (`NIXLBENCH_RAW_SAMPLES=<file>`), which is
engine-neutral and runs after the timed loop.

The omnikv worker supports what the TCP backend supports: a pairwise DRAM to
DRAM `WRITE` run under the ASIO runtime (one initiator, one target). It rejects
`READ`, VRAM, other schemes, `--use_hugepages`, `--reregister_mem`,
`--prepared_xfer` and `--use_device_api`.

## Reproduce

On the benchmark host, with this repository and a NIXL checkout at the
revision recorded in the results (`NIXL_SRC`) whose `subprojects/` wraps are
resolved:

```sh
bash benchmarks/nixlbench/env/build-all.sh          # deps, UCX, NIXL, NIXLBench, this repo
bash benchmarks/nixlbench/run_all.sh [results_dir] [trials]
python3 benchmarks/nixlbench/collect_results.py <results_dir>
python3 benchmarks/nixlbench/plot_nixlbench.py <results_dir>
```

Paths default to `/home/gc/{nixl,omnikv-transfer,deps}`; every script lists
its overrides in its header. `env/10-deps.sh` installs two apt packages
(`libgflags-dev`, `libnuma-dev`) and puts meson, ninja and pybind11 in a venv
under `$DEPS`. UCX is built from the official release tarball (copied to
`$DEPS` or downloaded), NIXL CPU-only with just the UCX plugin, and NIXLBench
with the patch applied. Step `50-build-omnikv` is a health check of this
repository on the host: a Release build plus its unit tests.

To sweep something else, set the knobs documented at the top of
`run_sweep.sh`, for example `MAX_BLOCK_SIZE=67108864 NUM_ITER=2000`.

### What a results directory holds

```
environment.txt                 host, kernel, TCP settings, exact versions
ucx_proto_info.log              UCX protocol trace of the NIXL side
sweep_config.txt                every knob of the measured sweep
trialNN/<engine>/command.txt    the exact command line and environment
trialNN/<engine>/{initiator,target}.log   full stdout/stderr, incl. the NIXLBench table
trialNN/<engine>/samples.csv    every per-iteration sample (long format)
consistency/                    the same sizes run with --check_consistency
summary.csv aggregate.csv samples_summary.csv summary.md
plots/*.png
build/                          configure logs and compiler commands
```

## The recorded run

[results/20261204T152811Z_nixlbench_tcp](../results/20261204T152811Z_nixlbench_tcp),
medians of 7 interleaved trials, both engines alternating first place. GB/s
means 10^9 B/s; latency is NIXLBench's "Avg Lat.", the timed loop divided by
its iterations.

| Transfer | NIXL GB/s | omnikv-transfer GB/s | ratio | NIXL lat. us | omnikv-transfer lat. us |
|---|---|---|---|---|---|
| 4 KiB | 0.168 | 0.270 | 1.60 | 24.3 | 15.2 |
| 8 KiB | 0.323 | 0.516 | 1.60 | 25.4 | 15.9 |
| 16 KiB | 0.609 | 0.960 | 1.58 | 26.9 | 17.1 |
| 32 KiB | 1.023 | 1.625 | 1.59 | 32.0 | 20.2 |
| 64 KiB | 1.536 | 2.442 | 1.59 | 42.7 | 26.8 |
| 128 KiB | 2.544 | 3.007 | 1.18 | 51.5 | 43.6 |
| 256 KiB | 3.486 | 3.379 | 0.97 | 75.2 | 77.6 |
| 512 KiB | 4.139 | 3.658 | 0.88 | 126.7 | 143.3 |
| 1 MiB | 4.271 | 3.590 | 0.84 | 245.5 | 292.1 |
| 2 MiB | 4.335 | 3.533 | 0.82 | 483.8 | 593.6 |
| 4 MiB | 4.402 | 3.392 | 0.77 | 952.8 | 1236.7 |
| 8 MiB | 4.290 | 3.563 | 0.83 | 1955.3 | 2354.4 |
| 16 MiB | 4.313 | 3.470 | 0.80 | 3890.0 | 4834.3 |
| 32 MiB | 4.135 | 3.254 | 0.79 | 8114.0 | 10312.1 |
| 64 MiB | 4.016 | 3.179 | 0.79 | 16710.1 | 21108.5 |
| 128 MiB | 3.902 | 3.083 | 0.79 | 34398.6 | 43541.7 |

- Up to 64 KiB omnikv-transfer delivers about 1.6x NIXL's throughput and needs
  8 to 16 us less per transfer.
- The two are level at 256 KiB.
- From 512 KiB up, NIXL is ahead: 14 to 30% more throughput, with
  omnikv-transfer levelling off at 3.1 to 3.6 GB/s against 3.9 to 4.4 GB/s.
- Trial spread: the min and max over the 7 trials stayed within about 10% of
  the median for most points and never exceeded 14% (per point in
  `aggregate.csv`); for example 4 KiB throughput 0.162 to 0.172 GB/s for NIXL
  and 0.265 to 0.278 GB/s for omnikv-transfer.
- The consistency pass found no data error for either engine at any size.

![Throughput vs transfer size](../results/20261204T152811Z_nixlbench_tcp/plots/throughput_vs_size.png)

![Latency vs transfer size](../results/20261204T152811Z_nixlbench_tcp/plots/latency_vs_size.png)

Further figures in the same directory: `relative_comparison.png`,
`latency_breakdown.png`, `iteration_latency_percentiles.png`.

### Configuration

Pairwise, one process per role on one host, DRAM to DRAM `WRITE`, 1 thread,
batch 1, pipeline depth 1, ASIO runtime on port 12345 (the omnikv data plane
uses 12346). Sizes 4 KiB to 128 MiB in powers of two, 256 MiB of buffer per
process. NIXLBench's default iteration profile: 112 warmup + 1008 timed
iterations up to 1 MiB, divided by 16 above (`--large_blk_iter_ftr`). Initiator
pinned to CPUs 8-10 and target to 4-6, both on NUMA node 0, in a container
limited to 12 CPUs.

Host: a rented container (Xeon Platinum 8255C, 96 logical CPUs visible, kernel
5.4, Ubuntu 22.04), so both engines went through the kernel's loopback TCP
path, not a NIC. Software: gcc 11.4, UCX 1.23.0, NIXL `4c0260e4` built
CPU-only with the UCX plugin, this repository at `395a992` plus its
uncommitted TCP backend. Details in `environment.txt`.

## Reading the numbers

- **Latency is per transfer, back to back.** Each transfer is posted alone and
  polled until the initiator sees it complete; the next one is not posted
  before that. It is not a round trip and does not include the target.
- **Completion means the initiator's API says so.** For UCX that is
  `getXferStatus` returning done; for omnikv-transfer that the submitted
  batch finished writing its payload to the socket. For large transfers over
  loopback the data has necessarily been consumed by the peer (socket buffers
  are a few MiB); for small ones, some bytes can still be in flight for either
  engine.
- **`UCX_TLS` carries a `cuda_copy` that does not exist in this UCX build.**
  NIXL refuses a `UCX_TLS` without a CUDA entry on any host with an NVIDIA GPU,
  DRAM run or not; UCX warns and ignores the missing transport. The recorded
  `ucx_proto_info.log` shows every remote write on `tcp`.
- **NIXLBench attaches a notification to each NIXL request** (its stock way
  for the target to count iterations), a cost omnikv-transfer does not pay
  because its target counts payload bytes instead.
- **ASIO differs by a minor version.** The omnikv data plane inside NIXLBench
  compiles against NIXLBench's ASIO 1.38.2; the library's own build vendors
  1.39.0.

## Where the time goes

Observations from the recorded data. The large-transfer gap and the tails
were followed up with Linux tooling on the benchmark host; the cause, the
experiments and the evidence are in
[docs/PERF_ANALYSIS.md](../../docs/PERF_ANALYSIS.md) and
[results/20261204T162440Z_perf_analysis](../results/20261204T162440Z_perf_analysis).

- **Small transfers.** At 4 KiB omnikv-transfer spends about 2.4 us in
  `Submit()` and 12.7 us until completion; NIXL spends 8.3 us in the post call
  and 15.8 us until completion. For UCX the post call itself grows with the
  size and does most of the transfer; `Submit()` stays near 2.5 us at every
  size and the transfer runs on the engine's worker thread
  (`plots/latency_breakdown.png`).
- **Large transfers.** omnikv-transfer's time is almost entirely the worker
  thread's blocking send. Its plateau of 3.1 to 3.6 GB/s is 12 to 23% under
  UCX's. The cause, measured in `analysis/`: `asio::write(...,
  transfer_exactly(n))` hands the socket 64 KiB per call, so a frame costs
  one blocking `send()` per 64 KiB, and each 65,536-byte call leaves a
  53-byte remainder segment on loopback. Handing the kernel the same buffers
  in one `sendmsg` per frame gives +14 to 19% on the unmodified binary.
  Socket buffer sizes are not the difference: both engines autotune to the
  same limits.
- **Tails.** omnikv-transfer's p99 at 4 MiB is 4.3 ms against a median of
  1.17 ms. NIXL's p99 spikes at 8 MiB and above 32 MiB because some posts
  return before the transfer is finished (`samples_summary.csv`,
  `plots/iteration_latency_percentiles.png`). With 4,096 iterations per
  engine instead of 63, omnikv-transfer's p99 is 1.52 ms and both engines
  show rare outliers of the same size.
