# NIXL API Review and Compatibility Map

Review target: `/home/gc/nixl` on `gc@100.71.215.27` (WSL2, `ai-dynamo/nixl`,
git `4c0260e4`), plus `/home/gc/nixl-tutorial` and `benchmark/nixlbench`
(NIXLBench now ships inside the NIXL repo).

## NIXL in one paragraph

NIXL separates *what to move* from *how to move it*: an **agent** owns memory
registrations and descriptor lists, *plugins* (UCX, Libfabric, Mooncake,
UCCL, GDS, HF3FS, ...) implement pairwise transfers, and a metadata exchange
between agents (opaque blobs over an application channel) wires remote
descriptors to a backend before `transfer()` is called. NIXLBench
benchmarks the plugins with a two-worker pair coordinated over ASIO TCP
sockets (or etcd) — notably, ASIO is NIXL's own choice for benchmark
coordination, which validates our use of ASIO for the data plane.

## The canonical usage model (from nixl-tutorial/cpu-2-cpu)

```python
from nixl._api import nixl_agent, nixl_agent_config

agent = nixl_agent("cpu_sender", nixl_agent_config(backends=["UCX"]))
registration = agent.register_memory(tensor)              # keep-alive handle
remote_name = agent.add_remote_agent(remote_metadata)      # bytes -> name
remote_descs = agent.deserialize_descs(serialized_descs)   # remote ranges
handle = agent.initialize_xfer("WRITE", local_descs, remote_descs, remote_name)
state = agent.transfer(handle)                             # "PROC" | "DONE" | "ERR"
while state == "PROC":
    state = agent.check_xfer_state(handle)
agent.release_xfer_handle(handle)
agent.deregister_memory(registration)
agent.remove_remote_agent(remote_name)
```

Full `nixl_agent` surface (`src/api/python/_api.py`, 1333 lines):
plugin/backend introspection (`get_plugin_list`, `get_backend_params`,
`create_backend`), memory (`register_memory`, `deregister_memory`,
`query_memory`), remote agents (`get_agent_metadata`, `add_remote_agent`,
`remove_remote_agent`, `make_connection`, `send_local_metadata`,
`fetch_remote_metadata`), descriptors (`get_xfer_descs`, `get_reg_descs`,
`get_remote_descs`, `get_serialized_descs`, `deserialize_descs`,
`prep_xfer_dlist`, `make_prepped_xfer`), transfers (`initialize_xfer`,
`transfer`, `check_xfer_state`, `cancel_xfer_handle`,
`release_xfer_handle`, `estimate_xfer_cost`), notifications
(`get_new_notifs`, `update_notifs`, `send_notif`, `check_remote_xfer_done`),
telemetry (`get_xfer_telemetry`, `get_xfer_trace_info`, `query_xfer_backend`).

## omnikv-transfer compatibility status

`python/omnikv_transfer.cc` implements the same flow, method-for-method
where it matters for porting NIXL scripts:

| NIXL (`nixl._api`) | omnikv (`omnikv_transfer`) | status |
|---|---|---|
| `nixl_agent(name, config)` | `omnikv_agent(name, config)` | done |
| `nixl_agent_config(backends=[...])` | `omnikv_agent_config(backends=["TCP"])` | done; backends by name: `CPU`, `FILE`, `TCP` |
| `register_memory(obj)` / `deregister_memory` | same names; buffer-protocol objects (numpy) | done; v0: one range per registration |
| `get_xfer_descs(obj)` | same name and shape | done |
| `get_serialized_descs` / `deserialize_descs` | same | done; blob is `"offset,size"` text |
| `get_agent_metadata` / `add_remote_agent` / `remove_remote_agent` | same | done; metadata is the agent name (NIXL: opaque backend blob) |
| `initialize_xfer("WRITE", src, dst, remote)` | same | done; WRITE only in v0, single range |
| `transfer(handle) -> "PROC"/"DONE"/"ERR"` | same states, same polling model | done |
| `check_xfer_state` / `release_xfer_handle` | same (+ `xfer_error(handle)` for diagnostics) | done |
| `listen(host, port)` / `connect(host, port)` | — | omnikv-specific: our TCP backend needs an explicit data-plane connection, so the agent metadata handshake is folded into `listen()`/`connect()` instead of being exchanged out-of-band |
| `wait_for_bytes(n, t)` / `bytes_received()` | — | omnikv-specific: TCP is not RMA, so the target confirms arrival (NIXL relies on backend completion semantics) |
| `make_connection`, `send_local_metadata`, `fetch_remote_metadata`, notifications, prepped lists, estimation, telemetry, cancellation | — | planned / future work |

Deliberate deviations, all documented in the module header:

1. **Connection model.** NIXL exchanges agent metadata out-of-band and the
   plugin wires up from it; our v0 TCP backend performs the handshake
   in-band (`listen`/`connect`) and auto-adds the remote agent on both sides.
2. **Descriptor granularity.** One (buffer, offset, size) per list in v0;
   NIXL lists carry many entries. The engine itself already batches
   (`Segment` lists), so extending the binding is mechanical.
3. **Completion semantics.** NIXL `transfer()` DONE is backend completion
   (RMA semantics); our TCP DONE means *sent*. The benchmark therefore
   measures both `t_send` (initiator-side, nixlbench-comparable) and
   `t_round` (arrival-confirmed via the target).

## C++ layer mapping (no breaking changes)

- `RemoteDesc{handle=offset, endpoint=connection, protocol=kTcp}` is the
  TCP analog of a NIXL remote descriptor; `StorageKind::kRemote` routing
  already existed.
- `TcpTransport` (ASIO, synchronous) ≈ a NIXL plugin's connection +
  progress path: it registers the `(Cpu -> Remote[kTcp])` WRITE path into
  the `TransferEngine`, exactly like `RegisterCpuPaths`/`RegisterFilePaths`.
  Frames: `[u64 dst_offset][u64 length][payload]`, TCP_NODELAY on.
- The receiver's serve thread writes frames directly into the registered
  window (zero copy into the target buffer).

## Benchmark methodology (NIXLBench-aligned)

`benchmarks/` implements NIXLBench's pairwise p2p pattern — target serving a
DRAM window, initiator sweeping block sizes — with a plain-TCP control
channel for coordination (NIXLBench: ASIO sockets), warmup iterations,
per-iteration raw timings preserved as CSV, data validation each round, and
system metrics captured beside the results. The same script and protocol
run both implementations (`--impl omnikv|nixl`, NIXL side via its UCX
backend with `UCX_TLS=tcp`), so the only difference under test is the data
plane. See `benchmarks/run_benchmarks.sh`.

NIXLBench itself — the C++ `benchmark/nixlbench` of the NIXL repo — is driven
directly by `benchmarks/nixlbench/`: an added `--worker_type omnikv` worker
maps `createXferReq` / `postXferReq` / `getXferStatus` onto a segment list,
`TransferEngine::Submit()` and `TransferFuture::Ready()`, so both engines run
the same stock benchmark loop and timers. Recorded results, configuration and
caveats: `benchmarks/nixlbench/README.md`.
