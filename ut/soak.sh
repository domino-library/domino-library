#!/bin/bash
# Copyright 2026 Shi-Zhong Chen
# Licensed under the BSD 3 Clause license
# SPDX-License-Identifier: BSD-3-Clause
#
# REQ:
# - soak & ut: same ut_exe
# - reuse gtest flag: eg --gtest_shuffle, --gtest_repeat=-1, --gtest_random_seed
# - soak with SmartLog (cmake -S .. -B build-smart -Dci=smart)
# - enough debug info when soak failed
# - replay: SEED=<seed0> bash ut/soak.sh --gtest_repeat=<it+1>   (printed on fail)
# - nice -n 19 = lowest CPU priority
# - can parallel run
# - ONE soak per directory (avoid shared soak.log; avoid more logs)
# - $@: extra args override gtest flags (last wins)
# - same cases for ut & soak
# - no soak:
#   . ObjAnywhere, DataStore, MsgSelf: covered by dom* (real)
#   . SafePtr, MT_Notifier: no process-lifetime object of their own
#   . PARA dom w/o rmEvOK: make no sense in soad
#   . ThPoolBack.performance: low ROI
#   . GOLD_entryFn_notify_insteadof_timeout: GTEST_SKIP in case (wall-clock vs nice)
# - smart soak: real malloc; heap= is the leak signal (stays flat)
# - asan/tsan rss climbs with every thread ever created (dead context kept); not a program leak
#   . hard_rss_limit_mb = 40% RAM: asan Die() prints debug info before OOM SIGKILL
#   . ASAN_OPTIONS=hard_rss_limit_mb=<mb> impact asan only
#   . asan/tsan: a new process every 3000 iterations; only exit frees dead-thread records.
#     seed continues. a non-zero exit stops the soak. smart stays one process.
#   . smart heap slope: python3 tools/soak_slope.py soak.log.1 soak.log
#     asan/tsan heap=0; rss growth is sanitizer thread records, not judged here
# - MALLOC_ARENA_MAX=1: glibc arenas only; asan/tsan replace malloc
# - lsan checks at exit; this loop does not. still-reachable growth shows only as smart heap
# - screen tail survives crash: soak.log + soak.log.1 (~10MB each) in the build dir; usage:
#   tail -n 40 ~/dom/build/soak.log
#   tail -n 40 ~/dom/build-smart/soak.log
#   tail -n 40 ~/dom/build-tsan/soak.log

# tee -p: a dead log reader must not kill the soak.
# awk: local timestamp, rotate at ~10MB, sync the file about once a second (hard reboot).
exec > >(tee -p >(LC_ALL=C awk -v f=soak.log 'BEGIN {
    while ((getline < f) > 0) n += length($0) + 1
    close(f)
} {
    s = strftime("%F %T ") $0
    print s >> f; fflush(f)
    n += length(s) + 1
    if (systime() > t) { t = systime(); system("sync " f) }
    if (n > 1e7) { close(f); system("sync " f); system("mv -f " f " " f ".1"); n = 0 }
}')) 2>&1
SEED="${SEED:-$(( ($(date +%s) + $$) % 99999 + 1 ))}"
echo "initial_seed=${SEED}"
export ASAN_OPTIONS="hard_rss_limit_mb=$(awk '/^MemTotal:/ {print int($2 / 1024 * 2 / 5)}' /proc/meminfo):${ASAN_OPTIONS:-}"

run_ut() {  # $1=repeat; the rest overrides gtest flags
    local n=$1
    shift
    # --gtest_color: gtest drops color when stdout is not a tty.
    SOAK=1 TRACE_OFF=1 MALLOC_ARENA_MAX=1 nice -n 19 ./ut_exe \
        --gtest_color=yes --gtest_shuffle --gtest_repeat="$n" --gtest_brief=1 \
        --gtest_random_seed="${SEED}" \
        --gtest_filter='PARA/*:LoadTest*:MtInQueue*:ThPoolBackTest.*:AsyncBackTest.*:LimitThreadBackTest*:-ThPoolBackTest.performance' \
        "$@"
}

slope_py="$(cd "$(dirname "$0")/.." && pwd)/tools/soak_slope.py"
[[ -f "$slope_py" ]] || { echo "missing $slope_py"; exit 1; }
check_slope() {  # 0 ok, 1 leak, 2 skip (short run / asan / tsan)
    python3 "$slope_py" soak.log.1 soak.log
}

# smart/plain, or replay with its own --gtest_repeat: one process
# ut_exe stays in the foreground so Ctrl-C reaches it; the watcher only reads the log
if ! ldd ./ut_exe | grep -qE 'libasan|libtsan' || [[ " $* " == *" --gtest_repeat"* ]]; then
    (
        while sleep 60 && kill -0 $$ 2>/dev/null; do
            out=$(check_slope 2>&1)
            st=$?
            [[ $st -eq 2 ]] && continue  # not enough data yet
            echo "$out"
            [[ $st -eq 1 ]] || continue
            echo "soak_slope failed"
            pkill -TERM -P $$ -x ut_exe
            exit
        done
    ) &
    watch=$!
    trap 'kill "$watch" 2>/dev/null' EXIT
    run_ut -1 "$@"
    st=$?
    kill "$watch" 2>/dev/null || true
    trap - EXIT
    [[ $st -eq 0 ]] || exit "$st"
    # replay can finish before the 60s watcher has 400 post-warmup samples
    if [[ " $* " == *" --gtest_repeat"* ]]; then
        sleep 2  # awk syncs soak.log about once a second
        check_slope
        cst=$?
        [[ $cst -eq 1 ]] && exit 1
    fi
    exit 0
fi

# asan/tsan keep a record of every dead thread; only process exit frees it
N=3000
while run_ut "$N" "$@"; do
    SEED=$(( (SEED + N - 1) % 99999 + 1 ))
    echo "next_seed=${SEED}"
done
exit 1
