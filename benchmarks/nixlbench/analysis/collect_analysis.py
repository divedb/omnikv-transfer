#!/usr/bin/env python3
"""Collect the analysis battery into CSVs and tables for docs/PERF_ANALYSIS.md.

Re-runs analyze_run.py over every finished run of <results_dir> (so later
fixes to it apply), then writes next to the phases:

  baseline_runs.csv      one row per baseline run (both engines)
  experiments.csv        the LD_PRELOAD A/B, with the gain over the plain runs
  strace_counts.csv      calls and wall seconds per syscall, role and engine
  captures.csv           the loopback captures' numbers
  tables.md              the tables the report quotes

Units as in the sweep: GB/s = 1e9 B/s, times in microseconds, CPU-seconds per
GiB from /proc (10 ms ticks).

  collect_analysis.py <results_dir>
"""

import csv
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import collect_results as nixlbench  # noqa: E402  (the sweep's log parser)
LABEL = {"nixl": "NIXL (UCX/TCP)", "omnikv": "omnikv-transfer"}
COUNT_LINE = re.compile(r"^\s*([\d.]+)\s+([\d.]+)\s+(\d+)\s+(\d+)\s+(?:(\d+)\s+)?(\w+)\s*$")


def size_label(n):
    n = int(n)
    for factor, unit in ((1 << 20, "MiB"), (1 << 10, "KiB")):
        if n >= factor and n % factor == 0:
            return f"{n // factor} {unit}"
    return f"{n} B"


def runs_of(results, phase):
    base = os.path.join(results, phase)
    if not os.path.isdir(base):
        return []
    table = os.path.join(base, "runs.csv")
    if os.path.exists(table):
        os.remove(table)          # analyze_run.py appends; start it over
    runs = []
    for name in sorted(os.listdir(base)):
        run = os.path.join(base, name)
        if not os.path.exists(os.path.join(run, "finished")):
            continue
        subprocess.run([sys.executable, os.path.join(HERE, "analyze_run.py"), run], check=True,
                       stdout=subprocess.DEVNULL)
        with open(os.path.join(run, "summary.json")) as f:
            runs.append(json.load(f))
    return runs


def load(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def write_csv(path, rows, fields):
    with open(path, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)


def median(values):
    values = sorted(values)
    return values[len(values) // 2] if len(values) % 2 else (values[len(values) // 2 - 1] +
                                                             values[len(values) // 2]) / 2


def strace_counts(results):
    """Rows per (engine, size, role, syscall), plus `gib`: the GiB that run transferred."""
    rows = []
    base = os.path.join(results, "strace")
    if not os.path.isdir(base):
        return rows
    for name in sorted(os.listdir(base)):
        if not name.endswith("_counts"):
            continue
        engine, size, _ = name.split("_")
        # What this run moved: its own iteration counts, not the baseline's.
        log = os.path.join(base, name, "initiator.log")
        gib = None
        if os.path.exists(log):
            table, config = nixlbench.parse_initiator_log(log)
            if table:
                block = min(table)
                ftr = int(config.get("large_blk_iter_ftr", 1)) if block > nixlbench.LARGE_BLOCK_SIZE else 1
                gib = block * (nixlbench.iterations_for(block, config) + int(config["warmup_iter"]) // ftr) / (1 << 30)
        for role in ("initiator", "target"):
            path = os.path.join(base, name, f"{role}.strace")
            if not os.path.exists(path):
                continue
            with open(path) as f:
                for line in f:
                    m = COUNT_LINE.match(line)
                    if m and m.group(6) != "total":
                        rows.append({"engine": engine, "block_size": int(size), "role": role, "gib": gib,
                                     "syscall": m.group(6), "calls": int(m.group(4)),
                                     "seconds": float(m.group(2)), "errors": int(m.group(5) or 0)})
    return rows


def main():
    results = sys.argv[1]
    out = []

    # ---- baseline
    baseline = runs_of(results, "baseline")
    fields = ["run", "engine", "block_size", "iterations", "bw_gbs", "lat_us", "post_us", "tx_us",
              "tx_p50_us", "tx_p90_us", "tx_p99_us", "tx_max_us", "tx_over_1.5x_p50", "tx_over_2x_p50",
              "initiator_cpu_s_per_gib", "initiator_user_cpu_s_per_gib", "initiator_sys_cpu_s_per_gib",
              "initiator_cpu_share", "initiator_ctxt_per_iter", "target_cpu_s_per_gib",
              "target_user_cpu_s_per_gib", "target_sys_cpu_s_per_gib", "target_cpu_share",
              "target_ctxt_per_iter", "sender_sndbuf_tb", "receiver_rcvbuf_rb", "sender_sndbuf_limited",
              "sender_rwnd_limited", "sender_busy", "sender_bytes_retrans_delta", "sender_segs_per_gib",
              "cgroup_throttled"]
    write_csv(os.path.join(results, "baseline_runs.csv"), baseline, fields)
    sizes = sorted({r["block_size"] for r in baseline})
    by = {}
    for r in baseline:
        by.setdefault((r["engine"], r["block_size"]), []).append(r)

    def med(engine, size, field):
        rows = by.get((engine, size), [])
        values = [float(r[field]) for r in rows if r.get(field) not in (None, "")]
        return median(values) if values else None

    def thread_split(engine, size):
        """CPU-seconds per GiB of the initiator's main thread vs its other threads."""
        main_u = main_s = other = 0.0
        rows = by.get((engine, size), [])
        for r in rows:
            scale = 1 / r["gib"] / 1000.0
            for t in r["threads"]:
                if t["role"] != "initiator":
                    continue
                if t["main"]:
                    main_u += t["cpu_ms_u"] * scale
                    main_s += t["cpu_ms_s"] * scale
                else:
                    other += (t["cpu_ms_u"] + t["cpu_ms_s"]) * scale
        count = len(rows) or 1
        return main_u / count, main_s / count, other / count

    out.append("## Baseline: observed runs, medians of the repeats\n")
    out.append("| Transfer | Engine | GB/s | latency us | post us | post->completion us | p99 us | "
               "initiator CPU (share of one CPU) | initiator CPU-s/GiB user + sys | target CPU-s/GiB user + sys | "
               "context switches/iteration I / T | segs out per GiB (sender socket) |")
    out.append("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for size in sizes:
        for engine in ("omnikv", "nixl"):
            if (engine, size) not in by:
                continue
            out.append(
                f"| {size_label(size)} | {LABEL[engine]} | {med(engine, size, 'bw_gbs'):.3f} | "
                f"{med(engine, size, 'lat_us'):.1f} | {med(engine, size, 'post_us'):.1f} | "
                f"{med(engine, size, 'tx_us'):.1f} | {med(engine, size, 'tx_p99_us') or 0:.0f} | "
                f"{med(engine, size, 'initiator_cpu_share') * 100:.0f}% | "
                f"{med(engine, size, 'initiator_user_cpu_s_per_gib'):.3f} + "
                f"{med(engine, size, 'initiator_sys_cpu_s_per_gib'):.3f} | "
                f"{med(engine, size, 'target_user_cpu_s_per_gib'):.3f} + "
                f"{med(engine, size, 'target_sys_cpu_s_per_gib'):.3f} | "
                f"{med(engine, size, 'initiator_ctxt_per_iter'):.1f} / "
                f"{med(engine, size, 'target_ctxt_per_iter'):.1f} | "
                f"{med(engine, size, 'sender_segs_per_gib') and int(med(engine, size, 'sender_segs_per_gib')) or ''} |")
    out.append("\nInitiator CPU split per GiB (medians): main thread user, main thread sys, all other "
               "threads; NIXLBench's benchmark thread busy-polls the completion API on the main thread.\n")
    out.append("| Transfer | Engine | main thread user | main thread sys | other threads |")
    out.append("|---|---|---:|---:|---:|")
    for size in sizes:
        for engine in ("omnikv", "nixl"):
            if (engine, size) not in by:
                continue
            u, s, o = thread_split(engine, size)
            out.append(f"| {size_label(size)} | {LABEL[engine]} | {u:.3f} | {s:.3f} | {o:.3f} |")

    out.append("\nPer-iteration latency of the baseline runs (post + post->completion, the whole "
               "transfer for either engine), medians of the repeats:\n")
    out.append("| Transfer | Engine | p50 us | p90 us | p99 us | max us | >1.5x p50 | >2x p50 | samples |")
    out.append("|---|---|---:|---:|---:|---:|---:|---:|---:|")
    for size in sizes:
        for engine in ("omnikv", "nixl"):
            if (engine, size) not in by:
                continue
            rows = by[(engine, size)]
            out.append(
                f"| {size_label(size)} | {LABEL[engine]} | {med(engine, size, 'tx_p50_us'):.0f} | "
                f"{med(engine, size, 'tx_p90_us'):.0f} | {med(engine, size, 'whole_p99_us') or 0:.0f} | "
                f"{med(engine, size, 'tx_max_us'):.0f} | "
                f"{median([int(r['tx_over_1.5x_p50']) for r in rows]):.0f} | "
                f"{median([int(r['tx_over_2x_p50']) for r in rows]):.0f} | "
                f"{int(median([int(r['tx_samples']) for r in rows]))} |")

    out.append("\nSender socket over the run (`ss -i`), medians of the repeats:\n")
    out.append("| Transfer | Engine | send buffer B | rcv buffer B (target) | sndbuf-limited | rwnd-limited | "
               "bytes retransmitted | cgroup throttled periods |")
    out.append("|---|---|---:|---:|---|---|---:|---:|")
    for size in sizes:
        for engine in ("omnikv", "nixl"):
            if (engine, size) not in by:
                continue
            out.append(
                f"| {size_label(size)} | {LABEL[engine]} | {med(engine, size, 'sender_sndbuf_tb') and int(med(engine, size, 'sender_sndbuf_tb')) or ''} | "
                f"{med(engine, size, 'receiver_rcvbuf_rb') and int(med(engine, size, 'receiver_rcvbuf_rb')) or ''} | "
                f"{by[(engine, size)][0]['sender_sndbuf_limited'] or '0 (not reported)'} | "
                f"{by[(engine, size)][0]['sender_rwnd_limited'] or '0 (not reported)'} | "
                f"{med(engine, size, 'sender_bytes_retrans_delta') or 0:.0f} | "
                f"{med(engine, size, 'cgroup_throttled') or 0:.0f} |")

    # ---- experiments
    experiments = runs_of(results, "experiments")
    for r in experiments:
        engine, size, variant = r["run"].split("_")
        r["variant"] = variant
    plain = {}
    for r in experiments:
        if r["variant"].startswith("plain"):
            plain.setdefault(r["block_size"], []).append(r["bw_gbs"])
    for r in experiments:
        reference = median(plain[r["block_size"]])
        r["plain_bw_gbs"] = reference
        r["gain_pct"] = (r["bw_gbs"] / reference - 1) * 100
        stash = re.search(r"MAX_STASH=(\d+)", r["hooks"]["initiator"]["env"])
        r["max_stash"] = int(stash.group(1)) if stash else 0
    fields = ["run", "block_size", "variant", "max_stash", "bw_gbs", "lat_us", "plain_bw_gbs", "gain_pct",
              "tx_p50_us", "tx_p99_us", "tx_max_us", "tx_over_1.5x_p50",
              "initiator_cpu_s_per_gib", "initiator_sys_cpu_s_per_gib", "initiator_cpu_share",
              "target_cpu_s_per_gib", "target_sys_cpu_s_per_gib", "initiator_ctxt_per_iter",
              "sender_segs_per_gib"]
    write_csv(os.path.join(results, "experiments.csv"), experiments, fields)
    if experiments:
        out.append("\n## Experiments: the same binary with the send-gathering shim\n")
        out.append("Throughput (GB/s) and latency (us) per transfer; `sendmsg per MiB` is what the "
                   "initiator's TCP path issues, the frame header included.\n")
        out.append("| Transfer | run | sendmsg per MiB | GB/s | vs plain | latency us | p99 us | max us | "
                   "initiator CPU-s/GiB (sys) | target CPU-s/GiB (sys) | segs out per GiB |")
        out.append("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        order = {"plain": 0, "stash1": 1, "stash2": 2, "stash16": 3, "stash1024": 4, "plain2": 5}
        for r in sorted(experiments, key=lambda r: (r["block_size"], order.get(r["variant"], 9))):
            per_mib = {"plain": "16 + 1/size", "plain2": "16 + 1/size", "stash1": "16 + 1/size",
                       "stash2": "8", "stash16": "1", "stash1024": "max(1/16, 1/size)"}[r["variant"]]
            out.append(f"| {size_label(r['block_size'])} | {r['variant']} | {per_mib} | {r['bw_gbs']:.3f} | "
                       f"{r['gain_pct']:+.1f}% | {r['lat_us']:.1f} | {float(r['tx_p99_us'] or 0):.0f} | "
                       f"{float(r['tx_max_us'] or 0):.0f} | {r['initiator_cpu_s_per_gib']:.3f} "
                       f"({r['initiator_sys_cpu_s_per_gib']:.3f}) | {r['target_cpu_s_per_gib']:.3f} "
                       f"({r['target_sys_cpu_s_per_gib']:.3f}) | "
                       f"{int(float(r['sender_segs_per_gib'])) if r.get('sender_segs_per_gib') else ''} |")
        out.append("\nBy size, medians of the two plain runs against the best shim run:\n")
        out.append("| Transfer | plain GB/s | plain latency us | whole frame per sendmsg | GB/s | vs plain | latency us |")
        out.append("|---|---:|---:|---|---:|---:|---:|")
        for size in sorted({r["block_size"] for r in experiments}):
            best = [r for r in experiments if r["block_size"] == size and r["variant"] == "stash1024"]
            plains = [r for r in experiments if r["block_size"] == size and r["variant"].startswith("plain")]
            if best and plains:
                b, p = best[0], plains
                out.append(f"| {size_label(size)} | {median([r['bw_gbs'] for r in p]):.3f} | "
                           f"{median([float(r['lat_us']) for r in p]):.1f} | one | {b['bw_gbs']:.3f} | "
                           f"{(b['bw_gbs'] / median([r['bw_gbs'] for r in p]) - 1) * 100:+.1f}% | "
                           f"{b['lat_us']:.1f} |")

    # ---- strace counts
    counts = strace_counts(results)
    write_csv(os.path.join(results, "strace_counts.csv"), counts,
              ["engine", "block_size", "role", "gib", "syscall", "calls", "seconds", "errors"])
    if counts:
        out.append("\n## Syscalls per GiB transferred (strace -f -c, both roles; whole run incl. "
                   "warmup and setup)\n")
        out.append("| Transfer | Engine | Role | send calls/GiB | recv calls/GiB | epoll_wait/GiB | futex/GiB | "
                   "sched_yield/GiB | payload carrier | its calls/GiB | mean bytes per call | wall us per call |")
        out.append("|---|---|---|---:|---:|---:|---:|---:|---|---:|---:|---:|")
        sends = ("sendto", "sendmsg", "send", "sendmmsg", "writev", "write")
        recvs = ("recvfrom", "recvmsg", "recv", "recvmmsg", "read", "readv")
        for engine in ("omnikv", "nixl"):
            for size in sizes:
                for role in ("initiator", "target"):
                    rows = [c for c in counts if (c["engine"], c["block_size"], c["role"]) ==
                            (engine, size, role)]
                    if not rows or not rows[0]["gib"]:
                        continue
                    gib = rows[0]["gib"]

                    def per_gib(these):
                        return sum(c["calls"] for c in rows if c["syscall"] in these) / gib
                    # The syscall that carried the payload: the one with the most wall time among
                    # the initiator's sends, or the target's receives.
                    carrier = max((c for c in rows if c["syscall"] in (sends if role == "initiator" else recvs)),
                                  key=lambda c: c["seconds"], default=None)
                    if carrier:
                        mean_bytes = gib * (1 << 30) / carrier["calls"]
                        detail = (f"{carrier['syscall']} | {carrier['calls'] / gib:.0f} | "
                                  f"{mean_bytes / 1024:.0f} KiB | "
                                  f"{carrier['seconds'] / carrier['calls'] * 1e6:.1f}")
                    else:
                        detail = " | | | "
                    out.append(
                        f"| {size_label(size)} | {LABEL[engine]} | {role} | {per_gib(sends):.0f} | "
                        f"{per_gib(recvs):.0f} | {per_gib(('epoll_wait', 'epoll_pwait')):.0f} | "
                        f"{per_gib(('futex',)):.0f} | {per_gib(('sched_yield',)):.0f} | {detail} |")

    # ---- captures
    captures = []
    base = os.path.join(results, "tcpdump")
    if os.path.isdir(base):
        for name in sorted(os.listdir(base)):
            path = os.path.join(base, name, "capture.json")
            if os.path.exists(path):
                with open(path) as f:
                    captures.append({"run": name, **json.load(f)})
    write_csv(os.path.join(results, "captures.csv"), captures, ["run", "packets", "data_packets", "bytes",
                                                                "mean_data_packet_bytes", "pure_acks",
                                                                "span_s", "gbs_over_span", "gap_us_median",
                                                                "gap_us_p99", "ack_delay_us_median",
                                                                "ack_delay_us_p99", "common_lengths"])
    if captures:
        out.append("\n## Loopback captures (tcpdump on lo; tracing inflates the gaps)\n")
        out.append("| Run | data packets | data MiB | most common data packet lengths | pure ACKs from the receiver | "
                   "ACK per data packet | ACK covers a data packet after (median us) | gaps between data packets p50 / p99 us |")
        out.append("|---|---:|---:|---|---:|---:|---:|---:|")
        for c in captures:
            lengths = ", ".join(f"{k} B x{v}" for k, v in c["common_lengths"][:4])
            engine, size = c["run"].split("_")
            out.append(f"| {LABEL[engine]} {size_label(size)} | {c['data_packets']:,} | {c['bytes'] / 2 ** 20:,.0f} | "
                       f"{lengths} | {c['pure_acks']:,} | {c['pure_acks'] / max(c['data_packets'], 1):.3f} | "
                       f"{c.get('ack_delay_us_median', 0):.1f} | {c.get('gap_us_median', 0):.1f} / "
                       f"{c.get('gap_us_p99', 0):.1f} |")

    # ---- microbench
    micro = load(os.path.join(results, "microbench.csv"))
    if micro:
        out.append("\n## Plain sockets (tcp_stream_bench.c): 16 B header, then the payload in send() calls "
                   "of `chunk` bytes; receiver reads into the destination\n")
        out.append("| Message | send chunk | recv request | GB/s | sender CPU-s/GiB | receiver CPU-s/GiB |")
        out.append("|---|---|---:|---:|---:|---:|")
        for r in micro:
            chunk = r["chunk"]
            chunk = "whole message" if chunk == "0" or int(chunk) >= int(r["msg"]) else size_label(chunk)
            recv = "all remaining" if r["recv"] == "0" else size_label(r["recv"])
            out.append(f"| {size_label(r['msg'])} | {chunk} | {recv} | {float(r['gbs']):.3f} | "
                       f"{float(r['sender_cpu_s_per_gib']):.3f} | {float(r['receiver_cpu_s_per_gib']):.3f} |")

    with open(os.path.join(results, "tables.md"), "w") as f:
        f.write("\n".join(out) + "\n")
    print("\n".join(out))


if __name__ == "__main__":
    main()
