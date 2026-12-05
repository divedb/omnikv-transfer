#!/usr/bin/env python3
"""Summarize one run directory written by run_focused.sh.

Reads what run_focused.sh and observe.sh left behind

  command.txt             the command lines, prefixes and extra environment
  initiator.log           NIXLBench's result row (B/W, Avg Lat, Post, Tx)
  samples.csv             per-iteration samples (NIXLBENCH_RAW_SAMPLES)
  thread_samples.tsv      per-thread /proc counters, sampled over the run
  ss_samples.txt          `ss -tinpms state established`, sampled over the run
  before/after.counters   /proc/net/{snmp,netstat}, /proc/interrupts,
                          /proc/softirqs and the cgroup CPU stats
  vmstat.txt

and writes <run>/summary.txt, <run>/summary.json, and one row in <run>/../runs.csv.

What the numbers mean:
  - CPU accounting runs from the first snapshot in which the data connection
    existed (so allocation and registration are out) to the last snapshot
    before the processes exited. Per-thread CPU time is /proc's (10 ms ticks);
    schedstat gives the time a thread spent on a CPU and waiting for one.
  - "CPU-seconds per GiB" divides that by every byte transferred in the run,
    warmup included: both sides execute the same code for a warmup iteration.
  - The ss fields are the kernel's tcp_info over the socket's whole life; the
    table prints the change between the first and the last snapshot.
"""

import csv
import json
import os
import re
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import collect_results as nixlbench  # noqa: E402  (the sweep's log parser)

TICK_MS = 10            # /proc/<pid>/stat utime/stime are in clock ticks
KI = 1024
LABEL = {"nixl": "NIXL (UCX/TCP)", "omnikv": "omnikv-transfer (TCP)"}


# --------------------------------------------------------------------------- input

def read_command(path):
    """(engine, control_port, prefixes and env per role) from command.txt."""
    engine, control_port, hooks = None, None, {}
    with open(path) as f:
        for line in f:
            m = re.match(r"^# role=(\w+) .*? prefix=\[(.*?)\] env=\[(.*?)\]$", line.rstrip("\n"))
            if m:
                hooks[m.group(1)] = {"prefix": m.group(2), "env": m.group(3)}
            m = re.search(r"--worker_type=(\w+)", line)
            if m:
                engine = m.group(1)
            m = re.search(r"--asio_port=(\d+)", line)
            if m:
                control_port = int(m.group(1))
    return engine, control_port, hooks


def load_threads(path):
    with open(path, newline="") as f:
        return [{k: (float(v) if k == "ts" else v) for k, v in row.items()}
                for row in csv.DictReader(f, delimiter="\t")]


def parse_ss(path):
    """[{ts, role?, pid, lport, pport, recvq, sendq, info, skmem}] in file order."""
    records, ts, roles = [], None, {}
    with open(path) as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("### ts="):
                ts = float(line[len("### ts="):])
                continue
            m = re.match(r"^(\d+)\s+(\d+)\s+(\S+)\s+(\S+)\s*(.*)$", line)
            if m and not line.startswith(("\t", " ")):
                record = {"ts": ts, "recvq": int(m.group(1)), "sendq": int(m.group(2)),
                          "lport": int(m.group(3).rsplit(":", 1)[1]),
                          "pport": int(m.group(4).rsplit(":", 1)[1]), "info": {}, "skmem": {}}
                users = re.search(r'users:\(\("([^"]*)",pid=(\d+),fd=(\d+)\)', m.group(5))
                record["pid"] = int(users.group(2)) if users else None
                records.append(record)
                continue
            if line.startswith("\t ") and records and records[-1]["ts"] == ts and not records[-1]["info"]:
                parse_info(line.split(), records[-1])
    return records


def parse_info(tokens, record):
    """ss -i fields: key:value, key with a separate value (send, delivery_rate,
    pacing_rate), or bare flags (ts, sack, app_limited, congestion control)."""
    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token.startswith("skmem:("):
            record["skmem"] = {k: int(v) for k, v in re.findall(r"([a-z]+)(-?\d+)", token)}
        elif ":" in token:
            key, value = token.split(":", 1)
            record["info"][key] = value
        elif index + 1 < len(tokens) and re.match(r"^\d", tokens[index + 1]):
            record["info"][token] = tokens[index + 1]
            index += 1
        else:
            record["info"][token] = True
        index += 1


def parse_counters(path):
    """{file: {counter: value or {cpu: value}}} for the snapshot() files."""
    out, current, header = {}, None, None
    try:
        f = open(path)
    except OSError:
        return out
    with f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("### "):
                current = line[4:]
                out[current] = {}
                continue
            if current is None:
                continue
            if current in ("/proc/net/snmp", "/proc/net/netstat"):
                if not line.strip():
                    continue
                proto, rest = line.split(":", 1)
                if header is None or proto != header[0]:
                    header = (proto, rest.split())
                else:
                    for name, value in zip(header[1], rest.split()):
                        try:
                            out[current][f"{proto}.{name}"] = int(value)
                        except ValueError:
                            pass
                    header = None
            elif current in ("/proc/interrupts", "/proc/softirqs"):
                if not line.strip() or line.startswith("           CPU"):
                    continue
                m = re.match(r"^(.*?):\s*((?:\s*\d+)+)", line)
                if m:
                    out[current][m.group(1).strip()] = [int(v) for v in m.group(2).split()]
            else:
                # cgroup files: "name value" lines (cpu.stat), "quota period"
                # (cpu.max), or one value (cpu.cfs_quota_us, cpuset.cpus).
                fields = line.split()
                if len(fields) >= 2 and all(v.lstrip("-").isdigit() for v in fields[1::2]):
                    for name, value in zip(fields[0::2], fields[1::2]):
                        out[current][name] = int(value)
                elif len(fields) == 1 and fields[0].lstrip("-").isdigit():
                    out[current]["value"] = int(fields[0])
    return out


# --------------------------------------------------------------------------- derived

def cpu_accounting(threads, start_ts):
    """Per-thread deltas from the last sample at or before start_ts to the last one."""
    first, last = {}, {}
    for row in threads:
        key = (row["role"], row["tid"])
        first.setdefault(key, row)
        last[key] = row
    base = {}
    for row in threads:
        if row["ts"] <= start_ts:
            base[(row["role"], row["tid"])] = row
    result = []
    for key, end in last.items():
        begin = base.get(key, first[key])
        def delta(field):
            try:
                return int(float(end[field])) - int(float(begin[field]))
            except (TypeError, ValueError):
                return 0
        result.append({
            "role": key[0], "tid": int(key[1]), "main": int(key[1]) == int(end["pid"]),
            "new_after_start": key not in base,
            "samples": sum(1 for r in threads if (r["role"], r["tid"]) == key),
            "cpu_ms_u": delta("utime") * TICK_MS, "cpu_ms_s": delta("stime") * TICK_MS,
            "oncpu_ms": delta("run_ns") / 1e6, "runqueue_wait_ms": delta("wait_ns") / 1e6,
            "slices": delta("slices"), "ctxt_vol": delta("vol_ctxt"), "ctxt_nvol": delta("nvol_ctxt"),
            "minflt": delta("minflt"), "majflt": delta("majflt"),
        })
    result.sort(key=lambda r: (r["role"], -(r["cpu_ms_u"] + r["cpu_ms_s"])))
    return result


def port_range(text):
    cpus = set()
    for part in text.split(","):
        if "-" in part:
            low, high = part.split("-")
            cpus.update(range(int(low), int(high) + 1))
        elif part:
            cpus.add(int(part))
    return cpus


def data_sockets(records, pids, control_port):
    """Snapshots of the sockets between the two benchmark processes, minus the
    control connection; keyed by (role, local port), in time order."""
    role_of = {pid: role for pid, role in pids.items()}
    series = {}
    for record in records:
        if record["pid"] not in role_of:
            continue
        if control_port in (record["lport"], record["pport"]):
            continue
        record["role"] = role_of[record["pid"]]
        series.setdefault((record["role"], record["lport"]), []).append(record)
    return series


def first_data_ts(series, threads):
    if series:
        return min(s[0]["ts"] for s in series.values())
    return min(r["ts"] for r in threads) if threads else 0.0


def counter_delta(before, after, path):
    out = {}
    for key, value in after.get(path, {}).items():
        old = before.get(path, {}).get(key)
        if isinstance(value, list):
            new = [b - a for a, b in zip(old or [0] * len(value), value)]
            if any(new):
                out[key] = new
        elif isinstance(value, int) and old is not None and value != old:
            out[key] = value - old
    return out


def scale(value):
    """ss rates such as 884128162bps, 23831272720bps, 1.2Gbps -> bits per second."""
    m = re.match(r"^([\d.]+)([KMG]?)bps$", str(value))
    if not m:
        return None
    return float(m.group(1)) * {"": 1, "K": 1e3, "M": 1e6, "G": 1e9}[m.group(2)]


def time_ms(value):
    """ss durations such as 284ms, 12ms(3.2%), 1.2s."""
    m = re.match(r"^([\d.]+)(ms|s)", str(value))
    if not m:
        return None
    return float(m.group(1)) * (1000 if m.group(2) == "s" else 1)


def sample_stats(path, block_size):
    """Per-iteration post->completion samples of one block size, or None."""
    if not os.path.exists(path):
        return None
    values = nixlbench.load_samples(path)
    tx = values.get((block_size, "transfer_duration"))
    post = values.get((block_size, "post_duration"))  # collect_results: one float per iteration
    if not tx:
        return None
    # UCX moves the data inside the post call, omnikv-transfer after it; post +
    # post->completion is the per-iteration latency of either.
    whole = np.array(post) + np.array(tx) if post and len(post) == len(tx) else None
    return {"tx": np.array(tx), "whole": whole}


# --------------------------------------------------------------------------- output

def main():
    run = sys.argv[1]
    if not os.path.exists(os.path.join(run, "finished")):
        sys.exit(f"{run}: not a finished run_focused.sh directory")
    engine, control_port, hooks = read_command(os.path.join(run, "command.txt"))
    rows, config = nixlbench.parse_initiator_log(os.path.join(run, "initiator.log"))
    if not rows:
        sys.exit(f"{run}: no NIXLBench result row in initiator.log")
    block_size = min(rows)
    result = rows[block_size]
    iterations = nixlbench.iterations_for(block_size, config)
    ftr = int(config.get("large_blk_iter_ftr", 1)) if block_size > nixlbench.LARGE_BLOCK_SIZE else 1
    warmup = int(config["warmup_iter"]) // ftr
    bytes_total = block_size * (iterations + warmup)
    gib = bytes_total / (1 << 30)

    threads = load_threads(os.path.join(run, "thread_samples.tsv")) \
        if os.path.exists(os.path.join(run, "thread_samples.tsv")) else []
    pids = {int(r["pid"]): r["role"] for r in threads}
    series = {}
    records = []
    if os.path.exists(os.path.join(run, "ss_samples.txt")) and \
            os.path.getsize(os.path.join(run, "ss_samples.txt")):
        records = parse_ss(os.path.join(run, "ss_samples.txt"))
        series = data_sockets(records, pids, control_port)
    start_ts = first_data_ts(series, threads)
    end_ts = max((r["ts"] for r in threads), default=0.0)
    wall = end_ts - start_ts
    account = cpu_accounting(threads, start_ts) if threads else []

    before = parse_counters(os.path.join(run, "before.counters"))
    after = parse_counters(os.path.join(run, "after.counters"))

    out = {"run": os.path.basename(os.path.abspath(run)), "engine": engine,
           "label": LABEL.get(engine, engine), "block_size": block_size,
           "iterations": iterations, "warmup_iterations": warmup, "gib": round(gib, 3),
           "hooks": hooks,
           "bw_gbs": float(result["bw_gbs"]), "lat_us": float(result["avg_lat_us"]),
           "post_us": float(result["avg_post_us"]), "tx_us": float(result["avg_tx_us"]),
           "tx_p99_us": float(result["p99_tx_us"])}
    lines = []
    w = lines.append
    w(f"{LABEL.get(engine, engine)}, {block_size} B ({block_size // KI} KiB) transfers, "
      f"{iterations} timed + {warmup} warmup iterations")
    w(f"B/W {result['bw_gbs']} GB/s | Avg Lat {result['avg_lat_us']} us | "
      f"post {result['avg_post_us']} us | post->completion {result['avg_tx_us']} us "
      f"(p99 {result['p99_tx_us']} us)")
    for role, hook in sorted(hooks.items()):
        extra = " ".join(x for x in (hook["prefix"], " ".join(
            e for e in hook["env"].split() if not e.startswith("NIXLBENCH_RAW"))) if x)
        if extra:
            w(f"hooks[{role}]: {extra}")

    # ---- CPU accounting
    w("")
    w(f"CPU accounting from {wall:.1f} s of transfers ({gib:.2f} GiB, warmup included), "
      f"/proc per-thread counters")
    w(f"{'role':<10} {'tid':>7} {'main':<4} {'cpu_ms':>8} {'user':>7} {'sys':>7} {'on-CPU':>8} "
      f"{'rq-wait':>8} {'slices':>7} {'ctx vol':>8} {'ctx invol':>9} {'minflt':>7} {'majflt':>6}")
    per_role = {}
    for r in account:
        cpu = r["cpu_ms_u"] + r["cpu_ms_s"]
        w(f"{r['role']:<10} {r['tid']:>7} {'yes' if r['main'] else '':<4} {cpu:>8} {r['cpu_ms_u']:>7} "
          f"{r['cpu_ms_s']:>7} {r['oncpu_ms']:>8.0f} {r['runqueue_wait_ms']:>8.1f} {r['slices']:>7} "
          f"{r['ctxt_vol']:>8} {r['ctxt_nvol']:>9} {r['minflt']:>7} {r['majflt']:>6}")
        agg = per_role.setdefault(r["role"], {"cpu": 0, "u": 0, "s": 0, "oncpu": 0.0, "rq": 0.0,
                                               "vol": 0, "nvol": 0, "minflt": 0, "majflt": 0,
                                               "slices": 0})
        for k, field in (("slices", "slices"), ("vol", "ctxt_vol"),
                         ("nvol", "ctxt_nvol"), ("minflt", "minflt"), ("majflt", "majflt")):
            agg[k] += r[field]
        agg["cpu"] += r["cpu_ms_u"] + r["cpu_ms_s"]
        agg["u"] += r["cpu_ms_u"]
        agg["s"] += r["cpu_ms_s"]
        agg["oncpu"] += r["oncpu_ms"]
        agg["rq"] += r["runqueue_wait_ms"]
    for role in ("initiator", "target"):
        if role not in per_role:
            continue
        agg = per_role[role]
        share = agg["cpu"] / 1000.0 / wall if wall > 0 else 0
        w(f"{role}: {agg['cpu'] / 1000:.2f} CPU-s ({agg['u'] / 1000:.2f} user + {agg['s'] / 1000:.2f} sys), "
          f"{agg['cpu'] / 1000 / gib:.3f} CPU-s per GiB, {share * 100:.0f}% of one CPU over the run; "
          f"{agg['vol']} voluntary + {agg['nvol']} involuntary context switches "
          f"({(agg['vol'] + agg['nvol']) / (iterations + warmup):.1f} per iteration)")
        out[f"{role}_cpu_s_per_gib"] = round(agg["cpu"] / 1000 / gib, 4)
        out[f"{role}_user_cpu_s_per_gib"] = round(agg["u"] / 1000 / gib, 4)
        out[f"{role}_sys_cpu_s_per_gib"] = round(agg["s"] / 1000 / gib, 4)
        out[f"{role}_cpu_share"] = round(share, 4)
        out[f"{role}_ctxt_per_iter"] = round((agg["vol"] + agg["nvol"]) / (iterations + warmup), 2)
        out[f"{role}_runqueue_wait_ms"] = round(agg["rq"], 1)

    # ---- socket state
    w("")
    if series:
        w("Sockets between the two processes other than the control connection "
          f"(port {control_port}); change from first to last snapshot, final values in brackets")
        for (role, lport), snaps in sorted(series.items()):
            a, b = snaps[0], snaps[-1]
            span = b["ts"] - a["ts"]

            def change(key):
                try:
                    return int(b["info"][key]) - int(a["info"][key])
                except (KeyError, TypeError, ValueError):
                    return None

            sent, recvd = change("bytes_sent"), change("bytes_received")
            w(f"  {role:<10} local port {lport:<6} {len(snaps):>3} snapshots over {span:.1f} s: "
              f"sent {sent} B, received {recvd} B, {change('segs_out')} segs out, "
              f"{change('segs_in')} segs in")
            for key in ("cwnd", "ssthresh", "rcv_space", "rcv_ssthresh", "mss", "rcvmss", "pmtu",
                        "advmss", "notsent", "unacked", "retrans", "delivered", "dsack_dups",
                        "busy", "rwnd_limited", "sndbuf_limited", "app_limited", "rtt", "minrtt",
                        "rcv_rtt", "send", "delivery_rate", "pacing_rate", "bytes_retrans",
                        "rcv_mss", "lastsnd", "lastrcv", "lastack"):
                if key in b["info"]:
                    w(f"      {key:<14} {b['info'][key]}")
            sk = b["skmem"]
            if sk:
                w(f"      skmem          r={sk.get('r')} rb={sk.get('rb')} t={sk.get('t')} "
                  f"tb={sk.get('tb')} f={sk.get('f')} w={sk.get('w')} o={sk.get('o')} "
                  f"bl={sk.get('bl')} d={sk.get('d')}")
                w(f"      (r: receive queue bytes, rb: receive buffer size, t: write queue bytes, "
                  f"tb: send buffer size, w: bytes queued to the device and not yet freed, "
                  f"bl: backlog, d: drops)")
            if role == "initiator" and sent and span > 0:
                out["sender_cwnd_final"] = b["info"].get("cwnd")
                out["sender_sndbuf_tb"] = sk.get("tb")
                out["sender_sndbuf_limited"] = b["info"].get("sndbuf_limited")
                out["sender_rwnd_limited"] = b["info"].get("rwnd_limited")
                out["sender_busy"] = b["info"].get("busy")
                out["sender_delivery_rate_bps"] = scale(b["info"].get("delivery_rate"))
                out["sender_bytes_retrans_delta"] = change("bytes_retrans")
                out["sender_segs_per_gib"] = round(change("segs_out") / gib, 1) if change("segs_out") is not None else None
                out["sender_series"] = [
                    {"t": round(s["ts"] - start_ts, 2), **{k: s["info"].get(k) for k in
                     ("cwnd", "busy", "sndbuf_limited", "rwnd_limited", "delivery_rate", "notsent",
                      "rcv_space")}, "recvq": s["recvq"], "sendq": s["sendq"]} for s in snaps]
            if role == "target" and recvd:
                out["receiver_rcvbuf_rb"] = sk.get("rb")
                out["receiver_rcv_space_final"] = b["info"].get("rcv_space")
                out["receiver_app_limited_final"] = b["info"].get("app_limited")
                out["receiver_busy"] = b["info"].get("busy")
                out["receiver_series"] = [
                    {"t": round(s["ts"] - start_ts, 2), **{k: s["info"].get(k) for k in
                     ("rcv_space", "rcv_ssthresh", "busy", "app_limited", "delivery_rate")},
                     "recvq": s["recvq"], "r": s["skmem"].get("r")} for s in snaps]
        for role in ("initiator", "target"):
            key = "sender" if role == "initiator" else "receiver"
            for field in ("busy", "sndbuf_limited", "rwnd_limited"):
                value = out.get(f"{key}_{field}")
                if value is not None:
                    out[f"{key}_{field}_ms"] = time_ms(value)
    else:
        w("no socket snapshots (observers disabled, or the run was too short)")

    # ---- kernel counters
    w("")
    w("Counter changes over the whole run (control connection and the container's own traffic included)")
    tcp = counter_delta(before, after, "/proc/net/snmp")
    interesting = [("RetransSegs", "segments retransmitted"), ("OutSegs", "segments sent"),
                   ("InSegs", "segments received"), ("OutRsts", "resets sent"),
                   ("AttemptFails", "connect failures"), ("EstabResets", "resets on established sockets")]
    for key, text in interesting:
        if f"Tcp.{key}" in tcp:
            w(f"  Tcp.{key:<14} +{tcp[f'Tcp.{key}']:<10} {text}")
    netstat = counter_delta(before, after, "/proc/net/netstat")
    for key, value in sorted(netstat.items()):
        if value:
            w(f"  {key:<32} +{value}")
    out["netstat_delta"] = netstat
    for path in ("/sys/fs/cgroup/cpu/cpu.stat", "/sys/fs/cgroup/cpu.stat"):
        cgroup = counter_delta(before, after, path)
        if cgroup:
            w(f"  cgroup {os.path.basename(path)}: " + ", ".join(f"{k} +{v}" for k, v in cgroup.items()))
            out["cgroup_throttled"] = cgroup.get("nr_throttled", 0)
    init_cpus = port_range(os.environ.get("INITIATOR_CPUS", "8-10"))
    target_cpus = port_range(os.environ.get("TARGET_CPUS", "4-6"))
    bench = sorted(init_cpus | target_cpus)
    for path, label in (("/proc/interrupts", "interrupts"), ("/proc/softirqs", "softirqs")):
        delta = counter_delta(before, after, path)
        picks = [k for k in ("LOC", "RES", "CAL", "TLB", "NET_RX", "NET_TX", "TIMER", "SCHED", "HRTIMER")
                 if k in delta]
        if not picks:
            continue
        w(f"  {label} on the benchmark CPUs {min(bench)}-{max(bench)}: " + ", ".join(
            f"{k} {sum(delta[k][c] for c in bench if c < len(delta[k]))}"
            + (f" ({sum(delta[k][c] for c in bench if c < len(delta[k])) / (iterations + warmup):.2f}/iter)"
               if len(delta[k]) > 1 and iterations + warmup else "")
            for k in picks))
        out[label] = {k: sum(delta[k][c] for c in bench if c < len(delta[k])) for k in picks}

    # ---- per-iteration latency
    stats = sample_stats(os.path.join(run, "samples.csv"), block_size)
    w("")
    if stats is not None and stats["tx"].size:
        # The per-iteration latency: post + post->completion when both were
        # sampled (the whole transfer for either engine), else what exists.
        tx = stats["whole"] if stats["whole"] is not None else stats["tx"]
        q = {p: float(np.percentile(tx, p)) for p in (0, 1, 50, 90, 99, 100)}
        w(f"Per-iteration latency (post + post->completion), {tx.size} iterations: min {q[0]:.0f} us, "
          f"p1 {q[1]:.0f}, p50 {q[50]:.0f}, p90 {q[90]:.0f}, p99 {q[99]:.0f}, max {q[100]:.0f}; "
          f"mean {tx.mean():.0f} us, stdev {tx.std():.0f} us")
        if q[50] > 0:
            w("  deciles (x p50): " + "  ".join(
                f"p{p} {np.percentile(tx, p) / q[50]:.2f}" for p in range(10, 100, 10)))
        worst = np.argsort(tx)[-5:][::-1]
        w("  worst iterations (index: us, x p50): " + ", ".join(
            f"#{int(i)}: {tx[i]:.0f} ({tx[i] / q[50]:.1f}x)" for i in worst))
        slow = np.where(tx > 1.5 * q[50])[0]
        w(f"  iterations above 1.5x p50: {slow.size} of {tx.size}"
          + (f", indices {slow[:20].tolist()}{' ...' if slow.size > 20 else ''}" if slow.size else ""))
        # A run profile in 32 time-ordered buckets: does the tail come from a
        # phase of the run or from isolated iterations?
        buckets = np.array_split(tx, min(32, tx.size))
        w("  p50 / max per time-ordered bucket (us): " + " ".join(
            f"{np.median(b):.0f}/{b.max():.0f}" for b in buckets if b.size))
        out.update({"tx_p50_us": round(q[50], 1), "tx_p90_us": round(q[90], 1), "tx_max_us": round(q[100], 1),
                    "tx_over_1.5x_p50": int(slow.size), "tx_samples": int(tx.size),
                    "tx_over_2x_p50": int((tx > 2 * q[50]).sum()), "whole_p99_us": round(q[99], 1),
                    "whole_is_post_plus_tx": stats["whole"] is not None})
    else:
        w("no per-iteration samples")

    # ---- vmstat
    vm = os.path.join(run, "vmstat.txt")
    if os.path.exists(vm):
        with open(vm) as f:
            # r b swpd free buff cache si so bi bo in cs us sy id wa st <date> <time>;
            # the first row is the since-boot average.
            rows = [line.split() for line in f if re.match(r"^\d", line)]
            samples = [[float(x) for x in row[12:17]] for row in rows[1:] if len(row) >= 18]
        if samples:
            avg = np.mean(samples, axis=0)
            w("")
            w(f"vmstat over the run ({len(samples)} s): user {avg[0]:.0f}% sys {avg[1]:.0f}% "
              f"idle {avg[2]:.0f}% wait {avg[3]:.0f}% steal {avg[4]:.0f}%")

    out["threads"] = account
    out["wall_s"] = round(wall, 3)
    out["tcp"] = {k: v for k, v in tcp.items()}
    out["netstat"] = netstat

    text = "\n".join(lines) + "\n"
    with open(os.path.join(run, "summary.txt"), "w") as f:
        f.write(text)
    with open(os.path.join(run, "summary.json"), "w") as f:
        json.dump(out, f, indent=1, default=str)
    columns = ["run", "engine", "block_size", "iterations", "bw_gbs", "lat_us", "post_us", "tx_us",
               "tx_p99_us", "tx_p50_us", "tx_p90_us", "whole_p99_us", "tx_max_us", "tx_over_1.5x_p50", "tx_over_2x_p50",
               "initiator_cpu_s_per_gib", "initiator_user_cpu_s_per_gib", "initiator_sys_cpu_s_per_gib",
               "initiator_ctxt_per_iter", "target_cpu_s_per_gib", "target_user_cpu_s_per_gib",
               "target_sys_cpu_s_per_gib", "target_ctxt_per_iter", "sender_sndbuf_tb", "receiver_rcvbuf_rb",
               "sender_sndbuf_limited", "sender_rwnd_limited", "sender_busy", "sender_bytes_retrans_delta",
               "sender_segs_per_gib", "cgroup_throttled"]
    table = os.path.join(os.path.dirname(os.path.abspath(run)), "runs.csv")
    new = not os.path.exists(table)
    with open(table, "a", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=columns, extrasaction="ignore")
        if new:
            writer.writeheader()
        writer.writerow(out)
    print(text)


if __name__ == "__main__":
    main()
