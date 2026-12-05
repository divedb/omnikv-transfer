#!/usr/bin/env bash
# The measurement battery behind docs/PERF_ANALYSIS.md.
#
#   battery.sh <results_dir> [phase ...]       phases: tools baseline strace
#                                             tcpdump experiments microbench
#
# Every run is one nixlbench initiator + target pair at one block size,
# started by run_focused.sh with the same binary, arguments and pinning as the
# recorded sweep. The phases add observability, never a code change:
#
#   tools      what the container allows: versions of the tools, the perf
#             event permission, capabilities, socket buffer limits, offloads
#   baseline  long runs with the observers on: per-thread CPU time, context
#             switches and page faults; the data connection's socket state
#             (`ss -i`); TCP, interrupt and cgroup counters; and the
#             per-iteration latency distribution. REPEATS per engine and size,
#             engine order swapped between repeats.
#   strace    (1) syscall counts and wall time per call for each role
#             (`strace -f -c -w`), (2) a timestamped timeline of a few
#             iterations, to see which thread does what, in which sizes, and
#             where it blocks.
#   tcpdump   loopback captures of the data connection, 4 KiB and 64 MiB.
#   experiments  A/B on the unmodified library. An LD_PRELOAD shim outside
#             the repository's code (shims/gather_send.c) hands the kernel the
#             TCP backend's 64 KiB writes in gather batches of 2, 16 and 1024
#             buffers, so the cost of one send() per 64 KiB can be read off
#             against plain runs of the same binary.
#   microbench  plain sockets, no library: the same write patterns with a
#             chunk size sweep (microbench/tcp_stream_bench.c), separating the
#             kernel's TCP path from what runs on top of it.
#
# Each run directory gets a summary.txt / summary.json (analyze_run.py), and
# each phase a runs.csv with one row per run.
#
# Knobs (environment): SIZES "4096 4194304 67108864"  TCPDUMP_SIZES "4096 67108864"
#   ENGINES "omnikv nixl"  REPEATS 2  CAPTURE_FILTER  OBSERVER_CPUS 20
#   EXPERIMENT_SIZES "524288 1048576 4194304 67108864"
#   MICROBENCH_SIZES "4194304 67108864"  MICROBENCH_CHUNKS "65536 65483 65472 ..."
#   plus those of run_focused.sh (INITIATOR_CPUS, TARGET_CPUS, ASIO_PORT, ...)

set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
RESULTS=${1:?usage: battery.sh <results_dir> [baseline strace tcpdump]}
shift
PHASES=${*:-baseline strace tcpdump}
: "${PYTHON:=/root/miniconda3/bin/python3}"
: "${SIZES:=4096 4194304 67108864}"
: "${TCPDUMP_SIZES:=4096 67108864}"
: "${ENGINES:=omnikv nixl}"
: "${REPEATS:=2}"
: "${OBSERVER_CPUS:=20}"
: "${ASIO_PORT:=12345}"
: "${CAPTURE_FILTER:=tcp and not port 22 and not port 15236}"
: "${CAPTURE_SECONDS:=300}"
: "${EXPERIMENT_SIZES:=524288 1048576 4194304 67108864}"
: "${MICROBENCH_SIZES:=4194304 67108864}"
: "${MICROBENCH_CHUNKS:=65536 65483 65472 32768 131072 262144 1048576 16777216 0}"
export OBSERVER_CPUS ASIO_PORT
STRACE_SYSCALLS=${STRACE_SYSCALLS:-socket,setsockopt,bind,listen,accept,accept4,connect,sendto,sendmsg,sendmmsg,recvfrom,recvmsg,recvmmsg,read,readv,write,writev,epoll_wait,epoll_pwait,poll,ppoll,select,pselect6,nanosleep,clock_nanosleep,futex}

# Iteration counts (num_iter warmup_iter) sized for a few to 20 s of transfers.
baseline_iterations() {
    case $1 in
        4096)    echo "262144 4096" ;;   # 262144 timed, 4 to 6 s
        4194304) echo "65536 1024" ;;    # 4096 timed (the factor 16 applies above 1 MiB), 5 s
        67108864) echo "16384 256" ;;    # 1024 timed, 20 s
        *)       echo "1024 128" ;;
    esac
}
strace_iterations() { # counts and time per syscall need many iterations
    case $1 in
        4096)    echo "16384 1008" ;;
        4194304) echo "2048 1024" ;;
        *)       echo "256 16" ;;
    esac
}
timeline_iterations() { # the timeline only a few
    case $1 in
        4096)    echo "4096 1024" ;;
        4194304) echo "512 1024" ;;
        *)       echo "64 16" ;;
    esac
}
tcpdump_iterations() {
    case $1 in
        4096)    echo "4096 1024" ;;
        *)       echo "512 16" ;;       # 32 timed
    esac
}
experiment_iterations() {
    case $1 in
        524288)  echo "65536 1024" ;;   # 65536 timed, 7 to 10 s
        1048576) echo "32768 1024" ;;
        4194304) echo "65536 1024" ;;
        *)       echo "16384 256" ;;
    esac
}

run() { # <dir> <engine> <size> <num_iter> <warmup_iter>; hooks come from the environment
    local dir=$1 engine=$2 size=$3 num_iter=$4 warmup=$5
    mkdir -p "$dir"
    echo "== $(date -u +%H:%M:%S) $dir"
    if ! bash "$HERE/run_focused.sh" "$dir" "$engine" "$size" "$num_iter" "$warmup"; then
        echo "   FAILED, see $dir" >&2
        return 1
    fi
    "$PYTHON" "$HERE/analyze_run.py" "$dir" > /dev/null || echo "   analyze_run.py failed" >&2
    grep -E "^(B/W|initiator:|target:)" "$dir/summary.txt" 2>/dev/null | sed 's/^/   /' | cut -c1-230
}

# Engines swap order between repeats, so drift on the host hits both evenly.
engines_for() { # $1 repeat
    if [ $(( $1 % 2 )) -eq 0 ]; then
        local reversed=() e
        for e in $ENGINES; do reversed=("$e" "${reversed[@]}"); done
        echo "${reversed[*]}"
    else
        echo "$ENGINES"
    fi
}

phase_baseline() {
    local results=$1 size engines num_iter warmup engine repeat
    for size in $SIZES; do
        read -r num_iter warmup < <(baseline_iterations "$size")
        for ((repeat = 1; repeat <= REPEATS; repeat++)); do
            engines=$(engines_for "$repeat")
            for engine in $engines; do
                run "$results/baseline/${engine}_${size}_r$repeat" "$engine" "$size" "$num_iter" "$warmup"
            done
        done
    done
}

phase_strace() {
    local results=$1 size engine num_iter warmup dir
    for size in $SIZES; do
        for engine in $ENGINES; do
            read -r num_iter warmup < <(strace_iterations "$size")
            dir="$results/strace/${engine}_${size}_counts"
            # strace outside taskset: the tracer is not pinned to the benchmark's CPUs.
            export INITIATOR_WRAP="strace -f -w -c -o $dir/initiator.strace" \
                   TARGET_WRAP="strace -f -w -c -o $dir/target.strace"
            run "$dir" "$engine" "$size" "$num_iter" "$warmup"
            unset INITIATOR_WRAP TARGET_WRAP

            read -r num_iter warmup < <(timeline_iterations "$size")
            dir="$results/strace/${engine}_${size}_timeline"
            export INITIATOR_WRAP="strace -f -ttt -T -o $dir/initiator.strace -e trace=$STRACE_SYSCALLS" \
                   TARGET_WRAP="strace -f -ttt -T -o $dir/target.strace -e trace=$STRACE_SYSCALLS"
            run "$dir" "$engine" "$size" "$num_iter" "$warmup"
            unset INITIATOR_WRAP TARGET_WRAP
            [ -f "$dir/finished" ] && "$PYTHON" "$HERE/analyze_trace.py" "$dir" > "$dir/trace_summary.txt"
        done
    done
}

phase_tcpdump() {
    local results=$1 size engine num_iter warmup dir capture_pid
    command -v tcpdump > /dev/null || { echo "tcpdump is not installed" >&2; return 1; }
    for size in $TCPDUMP_SIZES; do
        for engine in $ENGINES; do
            read -r num_iter warmup < <(tcpdump_iterations "$size")
            dir="$results/tcpdump/${engine}_${size}"
            mkdir -p "$dir"
            echo "== $(date -u +%H:%M:%S) $dir"
            # Off the benchmark CPUs, headers only, stopped with SIGINT once
            # the pair is done.
            taskset -c "$OBSERVER_CPUS" timeout -s INT "$CAPTURE_SECONDS" tcpdump -i lo -n -B 65536 -s 128 \
                -w "$dir/lo.pcap" "$CAPTURE_FILTER" > "$dir/tcpdump.log" 2>&1 & capture_pid=$!
            sleep 2
            OBSERVE_INTERVAL=0 SS_INTERVAL=0 bash "$HERE/run_focused.sh" "$dir" "$engine" "$size" \
                "$num_iter" "$warmup" || echo "   FAILED, see $dir" >&2
            kill -INT "$capture_pid" 2>/dev/null
            wait "$capture_pid" 2>/dev/null
            "$PYTHON" "$HERE/analyze_run.py" "$dir" > /dev/null || echo "   analyze_run.py failed" >&2
            # -S: absolute sequence numbers, so an ACK can be matched to the data it covers.
            tcpdump -r "$dir/lo.pcap" -tt -n -S > "$dir/packets.txt" 2>/dev/null
            "$PYTHON" "$HERE/analyze_capture.py" "$dir" | tee "$dir/capture_summary.txt"
        done
    done
}

phase_experiments() {
    local results=$1 bin=$RESULTS/bin size num_iter warmup variant dir stash
    mkdir -p "$bin"
    gcc -O2 -Wall -shared -fPIC -o "$bin/gather_send.so" "$HERE/shims/gather_send.c" || return 1
    for size in ${EXPERIMENT_SIZES:-524288 1048576 4194304 67108864}; do
        read -r num_iter warmup < <(experiment_iterations "$size")
        # plain first and last, to show where the shim runs sit in the spread.
        for variant in plain stash1 stash2 stash16 stash1024 plain2; do
            dir="$results/experiments/omnikv_${size}_${variant}"
            unset INITIATOR_ENV
            case $variant in
                stash*) stash=${variant#stash}
                        export INITIATOR_ENV="LD_PRELOAD=$bin/gather_send.so MAX_STASH=$stash GATHER_LOG=$dir/gather.log" ;;
            esac
            run "$dir" omnikv "$size" "$num_iter" "$warmup"
            sed 's/^/   /' "$dir/gather.log" 2>/dev/null
        done
    done
    unset INITIATOR_ENV
}

phase_microbench() {
    local results=$1 bench=$RESULTS/bin/tcp_stream_bench out=$RESULTS/microbench.csv
    local size chunk recv iters line
    mkdir -p "$RESULTS/bin"
    gcc -O2 -Wall -pthread -o "$bench" "$HERE/microbench/tcp_stream_bench.c" || return 1
    echo "msg,chunk,recv,header,gbs,sender_cpu_s_per_gib,receiver_cpu_s_per_gib" > "$out"
    for size in ${MICROBENCH_SIZES:-4194304 67108864}; do
        iters=$((size > 1 << 24 ? 384 : 6144))     # 16 to 24 GiB per point
        for chunk in ${MICROBENCH_CHUNKS:-65536 65483 65472 32768 131072 262144 1048576 16777216 0}; do
            for recv in 0 1048576; do
                # A 16 B header before each message, as the TCP backend sends.
                line=$("$bench" -s "$size" -c "$chunk" -r "$recv" -H -n "$iters" -C 8,4) || {
                    echo "   microbench failed" >&2; continue; }
                echo "$size,$chunk,$recv,1,${line#*: }" | sed 's/ GB\/s, sender /,/; s/ CPU-s\/GiB, receiver /,/; s/ CPU-s\/GiB//' >> "$out"
                echo "   msg=$size chunk=$chunk recv=$recv:${line#*: }"
            done
        done
    done
}

phase_tools() {
    local results=$1
    {
        echo "# $(date -u +%Y-%m-%dT%H:%M:%SZ) on $(uname -n): what this container allows an observer to do"
        echo "## versions"
        for tool in strace ss tcpdump ethtool vmstat pidstat; do
            printf '%-8s %s\n' "$tool" "$("$tool" --version 2>&1 | head -n 1)"
        done
        echo "## perf"
        local perf
        for perf in perf /usr/lib/linux-tools-*/perf; do
            [ -x "$perf" ] || continue
            printf '%s: %s\n' "$perf" "$("$perf" --version 2>&1 | head -n 1)"
            "$perf" stat -e task-clock:u true 2>&1 | grep -v "^$" | head -n 3 | sed 's/^/   /'
        done
        echo "perf_event_paranoid=$(cat /proc/sys/kernel/perf_event_paranoid 2>&1) kptr_restrict=$(cat /proc/sys/kernel/kptr_restrict)"
        grep -E "^(CapEff|CapBnd|Cpus_allowed_list)" /proc/self/status
        echo "ptrace_scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>&1)"
        echo "## socket buffer limits (SO_SNDBUF/SO_RCVBUF are clamped to net.core.wmem_max/rmem_max)"
        cat > "$RESULTS/bin/sockprobe.c" <<'CEOF'
#include <stdio.h>
#include <sys/socket.h>
int main(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0), value = 1 << 30, got = 0, length = sizeof got;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &value, sizeof value);
    getsockopt(s, SOL_SOCKET, SO_SNDBUF, &got, &length);
    printf("SO_SNDBUF request 1 GiB -> %d bytes\n", got);
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &value, sizeof value);
    getsockopt(s, SOL_SOCKET, SO_RCVBUF, &got, &length);
    printf("SO_RCVBUF request 1 GiB -> %d bytes\n", got);
    return 0;
}
CEOF
        gcc -O2 -o "$RESULTS/bin/sockprobe" "$RESULTS/bin/sockprobe.c" && "$RESULTS/bin/sockprobe"
        echo "## tcp sysctls"
        for name in tcp_wmem tcp_rmem tcp_congestion_control tcp_autocorking tcp_limit_output_bytes \
                    tcp_timestamps tcp_sack tcp_window_scaling tcp_slow_start_after_idle tcp_mtu_probing; do
            printf '%s=%s\n' "$name" "$(cat /proc/sys/net/ipv4/$name 2>/dev/null || echo '(not visible)')"
        done
        echo "## loopback device"
        ip -s -d link show lo | head -n 8
        ethtool -k lo 2>/dev/null | grep -E "tcp-segmentation-offload|generic-segmentation-offload|generic-receive-offload"
        echo "## cgroup CPU quota"
        cat /sys/fs/cgroup/cpu/cpu.cfs_quota_us /sys/fs/cgroup/cpu/cpu.cfs_period_us 2>/dev/null | tr '\n' ' '
        cat /sys/fs/cgroup/cpu.max 2>/dev/null
        echo
        if [ -f "$HERE/../system_info.sh" ]; then
            echo "## system_info.sh"
            bash "$HERE/../system_info.sh" 2>/dev/null | head -n 60
        fi
    } > "$results/tools.txt" 2>&1
}

mkdir -p "$RESULTS/bin"
overall=0
for phase in $PHASES; do
    case $phase in
        tools) phase_tools "$RESULTS" ;;
        baseline) phase_baseline "$RESULTS" ;;
        strace) phase_strace "$RESULTS" ;;
        tcpdump) phase_tcpdump "$RESULTS" ;;
        experiments) phase_experiments "$RESULTS" ;;
        microbench) phase_microbench "$RESULTS" ;;
        *) echo "unknown phase: $phase" >&2; overall=1 ;;
    esac
done
exit $overall
