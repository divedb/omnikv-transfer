#!/usr/bin/env python3
"""Pairwise p2p bandwidth benchmark (NIXLBench-style) for CPU-to-CPU TCP.

Two processes, mirroring NIXLBench's worker pair: a target that serves a
registered DRAM window, and an initiator that submits WRITE transfers of
increasing block sizes. A plain-TCP control channel coordinates rounds
(NIXLBench uses ASIO sockets for the same purpose).

Timings recorded per iteration:
  t_send:  initiator-side completion of the transfer API (nixlbench-style)
  t_round: t_send + confirmed arrival at the target + ack round trip

Both implementations run the identical protocol and measurement code:
  --impl omnikv : omnikv_transfer (ASIO TCP data plane)
  --impl nixl   : NIXL agent API (UCX backend, UCX_TLS=tcp)

Raw per-iteration rows are preserved as CSV for later profiling.
"""

import argparse
import csv
import json
import os
import socket
import struct
import sys
import threading
import time

DEFAULT_SIZES = "8K,64K,512K,4M,32M,128M"
DEFAULT_COMM_PORTS = (47830, 47831)  # data, control
TIMEOUT = 300.0


def parse_size(text):
    mult = 1
    for suffix, factor in (("K", 1024), ("M", 1024**2), ("G", 1024**3)):
        if text.endswith(suffix):
            text, mult = text[:-1], factor
            break
    return int(text) * mult


def parse_sizes(spec):
    return [parse_size(part) for part in spec.split(",") if part]


def iterations_for(size, iters, cap):
    return max(3, min(iters, cap // size))


def recv_exact(conn, n):
    data = bytearray()
    while len(data) < n:
        chunk = conn.recv(n - len(data))
        if not chunk:
            raise ConnectionError("peer closed control connection")
        data.extend(chunk)
    return bytes(data)


def send_blob(conn, blob):
    conn.sendall(struct.pack("!I", len(blob)) + blob)


def recv_blob(conn):
    (n,) = struct.unpack("!I", recv_exact(conn, 4))
    if n > 64 * 1024 * 1024:
        raise ValueError("control blob too large")
    return recv_exact(conn, n)


def make_control(host, port, listen):
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if listen:
        sock.bind((host, port))
        sock.listen(1)
        conn, _ = sock.accept()
        sock.close()
    else:
        for _ in range(2000):  # retry while the target binds
            try:
                sock.connect((host, port))
                break
            except OSError:
                time.sleep(0.01)
        else:
            raise ConnectionError(f"cannot reach control {host}:{port}")
        conn = sock
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return conn


def poll_state(agent, handle, deadline):
    state = "PROC"
    while state == "PROC" and time.monotonic() < deadline:
        time.sleep(0.0002)
        state = agent.check_xfer_state(handle)
    return state


# ---------------------------------------------------------------- target ---

def run_target(args):
    import numpy as np

    if args.impl == "omnikv":
        import omnikv_transfer as okv

        agent = okv.omnikv_agent("target", okv.omnikv_agent_config(backends=["TCP"]))
        window = np.zeros(args.window, dtype=np.uint8)
        agent.register_memory(window)
        threading.Thread(target=agent.listen, args=(args.host, args.data_port),
                         daemon=True).start()
    else:
        import torch

        from nixl._api import nixl_agent, nixl_agent_config

        agent = nixl_agent("target", nixl_agent_config(backends=["UCX"]))
        window = torch.zeros(args.window, dtype=torch.uint8)
        agent.register_memory(window)

    conn = make_control(args.host, args.ctrl_port, listen=True)
    print(f"[target] control up on {args.host}:{args.ctrl_port}", flush=True)
    with conn:
        send_blob(conn, agent.get_agent_metadata())

        if args.impl == "nixl":
            agent.add_remote_agent(recv_blob(conn))

        sizes = json.loads(recv_blob(conn))
        descs = {}
        for size in sizes:
            size = int(size)
            blob = agent.get_serialized_descs(agent.get_xfer_descs(window[:size]))
            blob = blob if isinstance(blob, bytes) else blob.encode()
            descs[str(size)] = blob.decode("latin-1")  # bytes-safe JSON payload
        send_blob(conn, json.dumps(descs).encode())

        received = 0
        while True:
            msg = recv_blob(conn)
            if msg == b"Q":
                break
            size = int(msg)  # b"<bytes of one round>"
            if args.impl == "omnikv":
                if not agent.wait_for_bytes(received + size, TIMEOUT):
                    print("[target] ERROR: bytes did not arrive", file=sys.stderr, flush=True)
                    sys.exit(1)
                received += size
            if window[0] != 0xA7 or window[size - 1] != 0xA7:
                print("[target] ERROR: data validation failed", file=sys.stderr, flush=True)
                sys.exit(1)
            conn.sendall(b"A")
    print(f"[target] done; received {received} bytes; serve_clean={agent.serve_clean()}"
          if args.impl == "omnikv" else f"[target] done; received {received} bytes",
          flush=True)
    agent.close() if args.impl == "omnikv" else None


# ------------------------------------------------------------ initiator ---

def run_initiator(args):
    import numpy as np

    if args.impl == "nixl":
        import torch

    if args.impl == "omnikv":
        import omnikv_transfer as okv

        agent = okv.omnikv_agent("initiator", okv.omnikv_agent_config(backends=["TCP"]))
        for _ in range(2000):
            try:
                peer = agent.connect(args.host, args.data_port)
                break
            except RuntimeError:
                time.sleep(0.01)
        else:
            raise ConnectionError("cannot reach data port")
        print(f"[initiator] data plane connected to {peer}", flush=True)
    else:
        from nixl._api import nixl_agent, nixl_agent_config

        agent = nixl_agent("initiator", nixl_agent_config(backends=["UCX"]))

    conn = make_control(args.host, args.ctrl_port, listen=False)
    with conn:
        remote_name = agent.add_remote_agent(recv_blob(conn))
        if args.impl == "nixl":
            send_blob(conn, agent.get_agent_metadata())

        sizes = [str(size) for size in args.sizes]
        send_blob(conn, json.dumps(sizes).encode())
        descs = json.loads(recv_blob(conn))

        rows = []
        for size in args.sizes:
            src = np.full(size, 0xA7, dtype=np.uint8)
            registration = agent.register_memory(src)
            remote_descs = agent.deserialize_descs(descs[str(size)].encode("latin-1"))
            iters = iterations_for(size, args.iters, args.total_cap)
            warmup = min(2, iters)
            for i in range(iters + warmup):
                handle = agent.initialize_xfer("WRITE", agent.get_xfer_descs(src),
                                               remote_descs, remote_name)
                t0 = time.perf_counter()
                state = agent.transfer(handle)
                if state == "PROC":
                    state = poll_state(agent, handle, time.monotonic() + TIMEOUT)
                t1 = time.perf_counter()
                if state != "DONE":
                    detail = agent.xfer_error(handle) if args.impl == "omnikv" else state
                    print(f"[initiator] ERROR: transfer state {state} at {size}B: {detail}",
                          file=sys.stderr, flush=True)
                    sys.exit(1)
                agent.release_xfer_handle(handle)
                if i < warmup:
                    continue
                send_blob(conn, str(size).encode())
                if recv_exact(conn, 1) != b"A":
                    raise ConnectionError("target did not ack")
                t2 = time.perf_counter()
                rows.append((size, i - warmup, (t1 - t0) * 1e3, (t2 - t0) * 1e3))
            agent.deregister_memory(registration)
            print(f"[initiator] size={size} iters={iters} done", flush=True)
        send_blob(conn, b"Q")

    with open(args.out, "w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["impl", "size_bytes", "iteration", "t_send_ms", "t_round_ms"])
        for size, iteration, t_send, t_round in rows:
            writer.writerow([args.impl, size, iteration, f"{t_send:.4f}", f"{t_round:.4f}"])

    summary = []
    for size in args.sizes:
        rs = [r for r in rows if r[0] == size]
        if not rs:
            continue
        send = sorted(r[2] for r in rs)
        rnd = sorted(r[3] for r in rs)
        mid = len(rs) // 2
        summary.append({
            "impl": args.impl,
            "size_bytes": size,
            "iterations": len(rs),
            "send_ms_median": round(send[mid], 4),
            "send_gbps_median": round(size / (send[mid] / 1e3) / 1e9, 3),
            "round_ms_median": round(rnd[mid], 4),
            "round_gbps_median": round(size / (rnd[mid] / 1e3) / 1e9, 3),
        })
    with open(args.summary, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(summary[0]))
        writer.writeheader()
        writer.writerows(summary)

    print(f"[initiator] wrote {args.out} and {args.summary}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--role", choices=("target", "initiator"), required=True)
    parser.add_argument("--impl", choices=("omnikv", "nixl"), default="omnikv")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--data-port", type=int, default=DEFAULT_COMM_PORTS[0])
    parser.add_argument("--ctrl-port", type=int, default=DEFAULT_COMM_PORTS[1])
    parser.add_argument("--sizes", default=DEFAULT_SIZES,
                        help="comma list like 8K,64K,512K,4M,32M,128M")
    parser.add_argument("--iters", type=int, default=10)
    parser.add_argument("--total-cap", type=int, default=512 * 1024 * 1024,
                        help="per-size total bytes cap (bounds large sizes)")
    parser.add_argument("--window", type=lambda s: parse_size(s), default="128M")
    parser.add_argument("--out", default="p2p_raw.csv")
    parser.add_argument("--summary", default="p2p_summary.csv")
    args = parser.parse_args()

    args.sizes = parse_sizes(args.sizes)
    args.window = max(args.window, max(args.sizes))

    if args.impl == "nixl":
        os.environ.setdefault("UCX_TLS", "tcp")  # force the TCP transport

    if args.role == "target":
        run_target(args)
    else:
        run_initiator(args)


if __name__ == "__main__":
    main()
