#!/usr/bin/env bash
# Observers for one nixlbench pair started by run_focused.sh, which pins this
# script to CPUs away from the benchmark. Runs until both processes are gone:
#
#   thread_samples.tsv   every OBSERVE_INTERVAL, one line per thread of each
#                        role: page faults, CPU time, schedstat (time on CPU,
#                        time waiting for a CPU, timeslices), context switches
#   ss_samples.txt       every SS_INTERVAL, `ss -tinpms state established`
#
#   observe.sh <out_dir> <initiator_root_pid> <target_root_pid>
#
# Reads /proc only (no ptrace, no perf events), so it works in an unprivileged
# container. /proc is parsed with shell builtins: no subprocess per thread.

set -u
OUT=$1 I_ROOT=$2 T_ROOT=$3
: "${OBSERVE_INTERVAL:=0.2}"
: "${SS_INTERVAL:=1}"
: "${RUN_TIMEOUT:=600}"

# The nixlbench process below a chain of wrappers (strace, taskset, env, timeout).
nixlbench_below() {
    local pid
    for pid in $(pgrep -P "$1" 2>/dev/null); do
        if [ "$(cat "/proc/$pid/comm" 2>/dev/null)" = nixlbench ]; then
            echo "$pid"
        fi
        nixlbench_below "$pid"
    done
}

resolve() { # $1 root pid -> the nixlbench pid, once it exists
    local pid
    while :; do
        pid=$(nixlbench_below "$1" | head -n 1)
        [ -n "$pid" ] && { echo "$pid"; return 0; }
        kill -0 "$1" 2>/dev/null || return 1
        sleep 0.02
    done
}

# One line per thread of the process. /proc/<pid>/task/<tid>/stat holds
# "pid (comm) state ppid ... minflt cminflt majflt cmajflt utime stime ...";
# the comm may contain spaces, hence the cut at the last ")".
sample_role() { # $1 role, $2 pid, $3 timestamp
    local role=$1 pid=$2 ts=$3 dir line comm rest fields run wait slices key value
    for dir in "/proc/$pid/task"/*; do
        [ -r "$dir/stat" ] || continue
        read -r line < "$dir/stat" || continue
        read -r comm < "$dir/comm" || comm=-
        rest=${line##*) }
        read -ra fields <<< "$rest"
        [ "${#fields[@]}" -ge 13 ] || continue
        run=- wait=- slices=-
        read -r run wait slices _ < "$dir/schedstat" 2>/dev/null
        while read -r key value; do
            case $key in
                voluntary_ctxt_switches:) fields[13]=$value ;;
                nonvoluntary_ctxt_switches:) fields[14]=$value ;;
            esac
        done < "$dir/status"
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
            "$ts" "$role" "$pid" "${dir##*/}" "${comm// /_}" \
            "${fields[7]}" "${fields[9]}" "${fields[11]}" "${fields[12]}" \
            "$run" "$wait" "$slices" "${fields[13]:--}" "${fields[14]:--}"
    done
}

printf 'ts\trole\tpid\ttid\tcomm\tminflt\tmajflt\tutime\tstime\trun_ns\twait_ns\tslices\tvol_ctxt\tnvol_ctxt\n' \
    > "$OUT/thread_samples.tsv"
: > "$OUT/ss_samples.txt"

i_pid= t_pid=
deadline=$((SECONDS + RUN_TIMEOUT + 15))
while [ -z "$i_pid" ] || [ -z "$t_pid" ]; do
    [ -z "$i_pid" ] && i_pid=$(resolve "$I_ROOT")
    [ -z "$t_pid" ] && t_pid=$(resolve "$T_ROOT")
    [ "$SECONDS" -gt "$deadline" ] && { echo "gave up waiting for both processes" >&2; exit 1; }
    if [ -z "$i_pid" ] && ! kill -0 "$I_ROOT" 2>/dev/null; then
        echo "initiator exited before it could be observed" >&2; exit 1
    fi
    if [ -z "$t_pid" ] && ! kill -0 "$T_ROOT" 2>/dev/null; then
        echo "target exited before it could be observed" >&2; exit 1
    fi
    sleep 0.05
done
echo "initiator pid $i_pid, target pid $t_pid"

last_ss=0
while kill -0 "$i_pid" 2>/dev/null || kill -0 "$t_pid" 2>/dev/null; do
    [ "$SECONDS" -gt "$deadline" ] && { echo "observer deadline hit" >&2; break; }
    ts=$(date +%s.%N)
    if [ "$OBSERVE_INTERVAL" != "0" ]; then
        kill -0 "$i_pid" 2>/dev/null && sample_role initiator "$i_pid" "$ts" >> "$OUT/thread_samples.tsv"
        kill -0 "$t_pid" 2>/dev/null && sample_role target "$t_pid" "$ts" >> "$OUT/thread_samples.tsv"
    fi
    if [ "$SS_INTERVAL" != "0" ] && [ "${ts%.*}" -ge "$((last_ss + SS_INTERVAL))" ]; then
        { echo "### ts=$ts"; ss -tinpms state established 2>&1; echo; } >> "$OUT/ss_samples.txt"
        last_ss=${ts%.*}
    fi
    sleep "$OBSERVE_INTERVAL"
done
echo "both processes are gone"
