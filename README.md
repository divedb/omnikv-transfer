# omnikv-transfer

A C++20 library for moving bytes between storage kinds — host DRAM, GPU VRAM,
files, remote peers — behind two small abstractions: a `MemoryRegion` that
describes *where bytes live*, and a `TransferEngine` of registered pairwise
paths that knows *how to move them*. Ships with googletest-based tests and
optional Python bindings via pybind11.

## Requirements

- C++20 compiler
- CMake 3.21 or newer
- Ninja
- git (the build vendors googletest and pybind11 as submodules)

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

The `omnikv_transfer` extension (built by default when Python development
headers are found; disable with `-DOMNIKV_BUILD_PYTHON=OFF`) exposes the CPU
side of the engine:

```python
import omnikv_transfer as okv

engine = okv.TransferEngine()
a, b = okv.CpuBuffer(4096), okv.CpuBuffer(4096)
memoryview(a)[:] = b"\x5a" * 4096
engine.SubmitCpu(a, 0, b, 0, 4096).Get()  # keep a and b alive until Get()
assert bytes(memoryview(b)) == b"\x5a" * 4096
```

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

## Layout

```
include/omnikv-transfer/
  core/      status.hh storage.hh                # Status; StorageKind/Location/Traits
  region/    region.hh buffer.hh                 # MemoryRegion + descriptors; owning Buffer
  backend/   provider.hh cpu.hh file.hh          # RegionProvider contract; CPU and POSIX file backends
  transfer/  future.hh engine.hh                 # TransferFuture; TransferEngine (paths, CPU pivot)
src/         main.cpp                            # executable entry point
python/      omnikv_transfer.cc                  # pybind11 extension module
tests/       core/ region/ backend/ transfer/    # googletest suites, one binary per module
benchmarks/  nixlbench/ ...                      # NIXLBench (C++) worker, env scripts, sweep driver, results,
             nixlbench/analysis/ ...              #   and the Linux-tool performance analysis
docs/        PERF_ANALYSIS.md                    # why the TCP backend trails UCX on large transfers
third_party/ pybind11/ googletest/               # pinned submodules (v3.0.1 / v1.17.0)
```

Dependencies flow strictly downward: `core` depends on nothing; `region` uses
`core`; the backend *contract* (`provider.hh`) builds on `region`;
`transfer/engine.hh` depends only on that contract. Concrete backends (`cpu.hh`,
`file.hh`, and future CUDA/remote ones) depend on the engine so they can
register their paths into it.
