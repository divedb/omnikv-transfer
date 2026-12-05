#!/usr/bin/env python3
"""Summarize a strace timeline written by battery.sh's strace phase.

Input: <run>/{initiator,target}.strace from `strace -f -ttt -T -e trace=...`,
i.e. lines of the form

    <tid> <epoch time> <call>(<args>) = <ret> [<errno>] <wall seconds>

(strace overruns the ARG_MAX of a line, abbreviates buffers, and splits a call
that descheduled into `<unfinished ...>` / `<... call resumed>`; both are
handled.) Prints

  - syscalls per thread: calls and wall time
  - per fd and call: how much was asked for and returned, how often, and how
    long the calls took (length is the requested bytes: the write length, the
    read buffer size, the sum of the iovecs)
  - where the data thread spends its wall time during the transfers: in I/O
    calls, in waits (epoll, futex, sleep), or between calls
  - per transfer, split at the small frame header that starts one: number of
    I/O calls, EAGAINs, waits, duration

  analyze_trace.py <run_dir> [--io-sequence ROLE TID START COUNT]

Caveat: strace stops the tracee twice per syscall, so times are inflated
(a few to tens of microseconds per call); counts and lengths are exact.
"""

import collections
import os
import re
import sys

LINE = re.compile(r"^(\d+) (\d+\.\d+) (\w+)\((.*)\) = (-?\d+)(?: \(([^)]*)\))? <(\d+\.\d+)>$")
RESUMED = re.compile(r"^(\d+) (\d+\.\d+) <\.\.\. (\w+) resumed>(.*) = (-?\d+)(?: \(([^)]*)\))? "
                     r"<(\d+\.\d+)>$")
IO_CALLS = {"sendto", "sendmsg", "send", "sendmmsg", "write", "writev", "recvfrom", "recvmsg", "recv",
            "recvmmsg", "read", "readv"}
WAITS = {"epoll_wait", "epoll_pwait", "poll", "ppoll", "select", "pselect6", "nanosleep", "clock_nanosleep",
         "futex", "sched_yield", "rt_sigsuspend", "accept", "accept4", "connect"}


def parse(path):
    """[{tid, ts, call, args, ret, errno, wall}] in file order; resumed calls keep their name."""
    events = []
    with open(path, errors="replace") as f:
        for line in f:
            m = LINE.match(line)
            if m:
                events.append({"tid": int(m.group(1)), "ts": float(m.group(2)), "call": m.group(3),
                               "args": m.group(4), "ret": int(m.group(5)), "errno": m.group(6) or "",
                               "wall": float(m.group(7)), "resumed": False})
                continue
            m = RESUMED.match(line)
            if m:
                events.append({"tid": int(m.group(1)), "ts": float(m.group(2)), "call": m.group(3),
                               "args": "", "ret": int(m.group(5)), "errno": m.group(6) or "",
                               "wall": float(m.group(7)), "resumed": True})
    return events


def fd_of(args):
    m = re.match(r"^\s*(\d+),", args)
    return int(m.group(1)) if m else None


def length_of(args):
    """Bytes requested by an I/O call, and how many buffers they came in."""
    lens = [int(x) for x in re.findall(r"iov_len=(\d+)", args)]
    if lens:
        return sum(lens), len(lens)
    m = re.match(r'^\s*\d+,\s*(?:"(?:[^"\\]|\\.)*"\.*|0x[0-9a-f]+|NULL|\{[^}]*\}),\s*(\d+),', args)
    return (int(m.group(1)), 1) if m else (None, 0)


def fmt_bytes(n):
    for factor, unit in ((1 << 30, "GiB"), (1 << 20, "MiB"), (1 << 10, "KiB")):
        if n and n % factor == 0:
            return f"{n // factor} {unit}"
    return f"{n:,} B" if n is not None else "?"


def main():
    run = sys.argv[1]
    argv = sys.argv[2:]
    if argv and argv[0] == "--io-sequence":
        _, role, tid, start, count = argv
        events = parse(os.path.join(run, f"{role}.strace"))
        t0 = None
        shown = 0
        for e in events:
            if e["tid"] != int(tid) or e["call"] not in IO_CALLS or e["resumed"]:
                continue
            if shown >= int(start):
                if t0 is None:
                    t0 = e["ts"]
                length, _ = length_of(e["args"])
                args = re.sub(r'"(?:[^"\\]|\\.)*"', '"…"', e["args"])
                print(f"{(e['ts'] - t0) * 1e6:10.1f} us  {e['call']}({args[:60]}) = {e['ret']} "
                      f"{e['errno']} <{e['wall'] * 1e6:.1f} us>  asked {fmt_bytes(length)}")
                if shown - int(start) + 1 >= int(count):
                    break
            shown += 1
        return

    for role in ("initiator", "target"):
        path = os.path.join(run, f"{role}.strace")
        if not os.path.exists(path):
            continue
        events = parse(path)
        print(f"==================== {role}: {os.path.basename(run)}  ({len(events)} traced calls)")

        # ---- per thread
        per_thread = collections.defaultdict(lambda: collections.defaultdict(lambda: [0, 0.0]))
        for e in events:
            cell = per_thread[e["tid"]][e["call"]]
            cell[0] += 1
            cell[1] += e["wall"]
        print("thread  calls  wall(s)  top calls")
        for tid, calls in sorted(per_thread.items(), key=lambda kv: -sum(c[0] for c in kv[1].values())):
            total = sum(c[0] for c in calls.values())
            if total < 40:
                continue
            top = ", ".join(f"{name} x{c[0]} ({c[1]:.3f}s)" for name, c in
                            sorted(calls.items(), key=lambda kv: -kv[1][1])[:6])
            print(f"{tid:<7} {total:>5}  {sum(c[1] for c in calls.values()):7.3f}  {top}")

        # ---- I/O calls: per fd and call, by requested length
        io = collections.defaultdict(lambda: {"calls": 0, "ret": 0, "eagain": 0, "wall": 0.0, "max": 0.0})
        for e in events:
            if e["call"] not in IO_CALLS or e["resumed"]:
                continue
            length, _ = length_of(e["args"])
            cell = io[(fd_of(e["args"]), e["call"], length)]
            cell["calls"] += 1
            if e["ret"] > 0:
                cell["ret"] += e["ret"]
            if e["ret"] < 0:
                cell["eagain"] += 1
            cell["wall"] += e["wall"]
            cell["max"] = max(cell["max"], e["wall"])
        print("I/O calls (asked = requested bytes, got = bytes returned; strace inflates the times):")
        for (fd, call, length), c in sorted(io.items(), key=lambda kv: (kv[0][0], -kv[1]["calls"])):
            if c["calls"] * (length or 1) < 4096 and c["calls"] < 8:
                continue
            print(f"  fd {fd} {call:<9} asked {fmt_bytes(length):>10}  x{c['calls']:<7} got {fmt_bytes(c['ret']):>9}"
                  f"  {'EAGAIN x%d ' % c['eagain'] if c['eagain'] else ''}"
                  f"avg {c['wall'] / c['calls'] * 1e6:8.1f} us  max {c['max'] * 1e6:9.1f} us  "
                  f"total {c['wall']:.3f} s")

        # ---- where the data thread spends its time between its first and last I/O call
        by_tid = collections.Counter(e["tid"] for e in events if e["call"] in IO_CALLS and not e["resumed"])
        if by_tid:
            tid = by_tid.most_common(1)[0][0]
            thread = [e for e in events if e["tid"] == tid]
            io_index = [i for i, e in enumerate(thread) if e["call"] in IO_CALLS and not e["resumed"]]
            first, last = io_index[0], io_index[-1]
            span = thread[last]["ts"] + thread[last]["wall"] - thread[first]["ts"]
            t_io = sum(e["wall"] for e in thread[first:last + 1] if e["call"] in IO_CALLS)
            t_wait = sum(e["wall"] for e in thread[first:last + 1] if e["call"] in WAITS)
            print(f"data thread {tid}: {span:.3f} s from its first to its last I/O call: "
                  f"{t_io / span * 100:.1f}% in I/O calls, {t_wait / span * 100:.1f}% in waits "
                  f"(epoll, futex, sleep, yield), {(span - t_io - t_wait) / span * 100:.1f}% between calls "
                  f"(user space, or runnable and not running)")

            # ---- transfers: everything from one frame header to the next. The
            # header is a write of at most 64 B on the busiest I/O fd.
            big_fd = collections.Counter(fd_of(e["args"]) for e in thread if e["call"] in IO_CALLS
                                         and not e["resumed"]).most_common(1)[0][0]

            def is_header(e):
                return (not e["resumed"] and fd_of(e["args"]) == big_fd
                        and e["call"] in ("sendto", "sendmsg", "send", "write", "writev")
                        and 0 < (length_of(e["args"])[0] or 0) <= 64)

            starts = [i for i in range(first, last + 1) if is_header(thread[i])]
            transfers = []
            for a, b in zip(starts, starts[1:] + [last + 1]):
                chunk = thread[a:b]
                sends = [e for e in chunk if e["call"] in IO_CALLS and not e["resumed"]]
                if len(sends) < 2:
                    continue
                transfers.append({
                    "calls": len(sends), "eagain": sum(1 for e in sends if e["ret"] < 0),
                    "waits": sum(1 for e in chunk if e["call"] in ("epoll_wait", "epoll_pwait", "futex",
                                                                    "nanosleep", "clock_nanosleep")),
                    "wall_io": sum(e["wall"] for e in sends),
                    "bytes": sum(e["ret"] for e in sends if e["ret"] > 0),
                    "duration": chunk[-1]["ts"] + chunk[-1]["wall"] - chunk[0]["ts"],
                    "sizes": collections.Counter(length_of(e["args"])[0] for e in sends),
                })
            if transfers:
                    print(f"transfers on fd {big_fd} split at a <= 64 B header: {len(transfers)}")
                    for t in transfers[:6]:
                        sizes = ", ".join(f"{fmt_bytes(s)} x{n}" for s, n in t["sizes"].most_common(4))
                        print(f"  {fmt_bytes(t['bytes']):>10} in {t['calls']:>5} I/O calls ({sizes}); "
                              f"EAGAIN x{t['eagain']}, waits x{t['waits']}; {t['duration'] * 1e3:8.3f} ms, "
                              f"{t['wall_io'] * 1e3:7.3f} ms of it in the I/O calls")
                    tail = transfers[1:-1] or transfers
                    if len(tail) > 1:
                        print(f"  median of the middle {len(tail)}: "
                              f"{sorted(t['duration'] for t in tail)[len(tail) // 2] * 1e3:.3f} ms per transfer, "
                              f"{sorted(t['calls'] for t in tail)[len(tail) // 2]} I/O calls")


if __name__ == "__main__":
    main()
