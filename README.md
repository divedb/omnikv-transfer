# omnikv-transfer

A C++20 library for moving bytes between storage kinds — host DRAM, GPU VRAM,
files, remote peers — behind two small abstractions: a `MemoryRegion` that
describes *where bytes live*, and a `TransferEngine` of registered pairwise
paths that knows *how to move them*. Ships with googletest-based tests, a
TCP backend (standalone ASIO), a NIXL-compatible Python agent API, and an
NIXLBench-style benchmarking workflow.

## Requirements

- C++20 compiler
- CMake 3.21 or newer
- Ninja
- git (the build vendors pybind11, googletest, and ASIO as submodules)

## Build and run

```sh
git submodule update --init --recursive
cmake --preset debug
cmake --build --preset debug
./build/debug/omnikv-transfer
```

Use `release` in place of `debug` for an optimized build. The CMake presets also generate
`compile_commands.json` in each build directory for editor tooling.

## Tests

```sh
ctest --preset debug
```

## Python bindings

Two layers, built when Python development headers are found (disable with
`-DOMNIKV_BUILD_PYTHON=OFF`).

**NIXL-compatible agent API** (mirrors `nixl._api`'s usage model; see
[docs/NIXL_COMPATIBILITY.md](docs/NIXL_COMPATIBILITY.md) for the full
compatibility map):

```python
import numpy as np
import omnikv_transfer as okv

# Target side (process 1)
target = okv.omnikv_agent("target", okv.omnikv_agent_config(backends=["TCP"]))
window = np.zeros(1 << 20, dtype=np.uint8)
target.register_memory(window)
target.listen("127.0.0.1", 56700)   # blocks until the initiator connects

# Initiator side (process 2)
initiator = okv.omnikv_agent("initiator", okv.omnikv_agent_config(backends=["TCP"]))
src = np.full(65536, 0xA7, dtype=np.uint8)
initiator.register_memory(src)
initiator.connect("127.0.0.1", 56700)
remote_descs = initiator.deserialize_descs(b"0,65536")
handle = initiator.initialize_xfer("WRITE", initiator.get_xfer_descs(src),
                                   remote_descs, "target")
state = initiator.transfer(handle)          # "PROC" | "DONE" | "ERR"
while state == "PROC":
    state = initiator.check_xfer_state(handle)
initiator.release_xfer_handle(handle)
assert target.bytes_received() == 65536
```

**Low-level API** (CPU memcpy path): `CpuBuffer` with the Python buffer
protocol, `TransferEngine.SubmitCpu(...)`, `TransferFuture`.

## Benchmarks

### NIXLBench itself

[`benchmarks/nixlbench/`](benchmarks/nixlbench/README.md) runs NIXLBench, the
C++ benchmark that ships with NIXL, against both engines: a small patch adds
`--worker_type omnikv`, so the same binary, benchmark loop and timers drive
omnikv-transfer (`--worker_type omnikv`) and NIXL (`--worker_type nixl
--backend UCX`, TCP transport). Build scripts, the sweep driver, the collected
CSVs and the Matplotlib plots live there, together with the recorded results
under `benchmarks/results/`. A follow-up analysis with Linux tooling of why
the TCP backend trails UCX on large transfers, with experiments and evidence,
is in [docs/PERF_ANALYSIS.md](docs/PERF_ANALYSIS.md).

### NIXLBench-style Python harness

`benchmarks/p2p_pair.py` implements NIXLBench's pairwise p2p pattern for
CPU-to-CPU TCP transfers in Python and compares this library against NIXL
under identical conditions (same machine, same protocol, same measurement
code; NIXL side uses its UCX backend with `UCX_TLS=tcp`):

```sh
cd benchmarks
PYTHONPATH=<omnikv build dir> ./run_benchmarks.sh results/$(date -u +%Y%m%dT%H%M%SZ)
```

Outputs per implementation: raw per-iteration CSV, per-size summary CSV,
system-metrics JSON (CPU, kernel, memory, versions), and matplotlib
comparison plots. `run_benchmarks.sh` uses `python3` from the environment;
point `PYTHONPATH` at the build directory containing `omnikv_transfer*.so`.

## Layout

```
include/omnikv-transfer/
  core/      status.hh storage.hh                # Status; StorageKind/Location/Traits
  region/    region.hh buffer.hh                 # MemoryRegion + descriptors; owning Buffer
  backend/   provider.hh cpu.hh file.hh tcp.hh   # RegionProvider contract; CPU, POSIX file, TCP backends
  transfer/  future.hh engine.hh                 # TransferFuture; TransferEngine (paths, CPU pivot)
src/         main.cpp                            # executable entry point
python/      omnikv_transfer.cc                  # pybind11 module (low-level + NIXL-compatible agent)
tests/       core/ region/ backend/ transfer/    # googletest suites, one binary per module
benchmarks/  nixlbench/ ...                      # NIXLBench (C++) worker, env scripts, sweep driver, results,
             nixlbench/analysis/ ...              #   and the Linux-tool performance analysis
             p2p_pair.py run_benchmarks.sh ...   # NIXLBench-style Python comparison workflow
docs/        NIXL_COMPATIBILITY.md               # NIXL API review & compatibility map
             PERF_ANALYSIS.md                    # why the TCP backend trails UCX on large transfers
third_party/ pybind11/ googletest/ asio/         # pinned submodules
```

Dependencies flow strictly downward: `core` depends on nothing; `region` uses
`core`; the backend *contract* (`provider.hh`) builds on `region`;
`transfer/engine.hh` depends only on that contract. Concrete backends (`cpu.hh`,
`file.hh`, `tcp.hh`, and future CUDA/remote ones) depend on the engine so they
can register their paths into it.
