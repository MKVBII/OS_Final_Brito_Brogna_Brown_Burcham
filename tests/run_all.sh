#!/usr/bin/env bash
#
# tests/run_all.sh  Part 4: run every policy combination and collect results
#
#   ./tests/run_all.sh                 full matrix: 3 workloads x 4 schedulers
#                                      x 3 caches x 4 deadlock modes = 144 runs
#   ./tests/run_all.sh --quick         deadlock workload only, FCFS + LRU,
#                                      all 4 deadlock modes, 3 trials each
#   ./tests/run_all.sh --workloads "small deadlock" --sched "FCFS RR" ...
#
# Options (all optional):
#   --quick               short deadlock-only comparison (about 1 minute)
#   --workloads "LIST"    any of: small large deadlock      (default: all 3)
#   --sched "LIST"        any of: FCFS SJF PRIORITY RR      (default: all 4)
#   --cache "LIST"        any of: FIFO LRU CLOCK            (default: all 3)
#   --deadlock "LIST"     any of: none prevent avoid detect (default: all 4)
#   --trials N            repeat each combination N times   (default: 1)
#   --timeout S           seconds before a run is stopped (default: 60)
#   --freeze-timeout S    same, for mode "none", which is EXPECTED to freeze
#                         on contended workloads (default: 8)
#
# Every run starts from a freshly reset inventory (./init_inventory 200 500)
# so all policies see exactly the same starting state. A run that is still
# going after its timeout is sent SIGINT, which the warehouse handles like
# Ctrl-C: it stops the stores, wakes the stuck workers, and still writes its
# report. Such a run is marked
#   FROZEN   a deadlock was detected and nothing recovered it (real freeze)
#   TIMEOUT  still making progress, just slower than the timeout
#
# Output: tests/results/<timestamp>/
#   results.csv     one row per run (status, timings, deadlock counters, audit)
#   summary.txt     table grouped by workload + deadlock mode
#   logs/           full stdout/stderr of every run
#
set -u
cd "$(dirname "$0")/.." || exit 1

WORKLOADS="small large deadlock"
SCHEDS="FCFS SJF PRIORITY RR"
CACHES="FIFO LRU CLOCK"
MODES="none prevent avoid detect"
TRIALS=1
TIMEOUT=60
FREEZE_TIMEOUT=8

while [ $# -gt 0 ]; do
    case "$1" in
        --quick)     WORKLOADS="deadlock"; SCHEDS="FCFS"; CACHES="LRU"; TRIALS=3 ;;
        --workloads) WORKLOADS="$2"; shift ;;
        --sched)     SCHEDS="$2"; shift ;;
        --cache)     CACHES="$2"; shift ;;
        --deadlock)  MODES="$2"; shift ;;
        --trials)    TRIALS="$2"; shift ;;
        --timeout)   TIMEOUT="$2"; shift ;;
        --freeze-timeout) FREEZE_TIMEOUT="$2"; shift ;;
        -h|--help)   sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "unknown option: $1"; exit 1 ;;
    esac
    shift
done

# Same equipment and pool size for every run so results are comparable.
COMMON="--workers 4 --forklifts 2 --docks 2 --bins 3 --unit-us 1000 --quiet"

make -s all || exit 1

STAMP=$(date +%Y-%m-%d_%H%M%S)
OUT="tests/results/$STAMP"
mkdir -p "$OUT/logs" results

# warehouse.c appends one row per run to results/summary.csv. If an older file
# with a different header is there, move it aside so the columns line up.
if [ -f results/summary.csv ] && ! head -1 results/summary.csv | grep -q rollbacks; then
    mv results/summary.csv "results/summary_old_$STAMP.csv"
    echo "(moved old results/summary.csv to results/summary_old_$STAMP.csv)"
fi

CSV="$OUT/results.csv"
echo "workload,sched,cache,deadlock,trial,status,orders_done,orders_expected,runtime_s,deadlocks,recoveries,rollbacks,aborts,unsafe_denials,avg_gear_wait_ms,avg_wait_ms,avg_turnaround_ms,throughput_per_s,hit_rate,inv_audit" > "$CSV"

count_orders() {   # non-comment, non-blank lines across a workload folder
    cat "workloads/$1"/store*.txt | grep -v '^#' | grep -c '[^[:space:]]'
}

total=0
for wl in $WORKLOADS; do for m in $MODES; do for s in $SCHEDS; do for c in $CACHES; do
    total=$((total + TRIALS)); done; done; done; done
echo "Running $total warehouse runs -> $OUT"

n=0
for wl in $WORKLOADS; do
    stores=$(ls workloads/"$wl"/store*.txt | wc -l)
    expected=$(count_orders "$wl")
    for m in $MODES; do for s in $SCHEDS; do for c in $CACHES; do
        for t in $(seq 1 "$TRIALS"); do
            n=$((n + 1))
            ./init_inventory 200 500 > /dev/null
            log="$OUT/logs/${wl}_${s}_${c}_${m}_t${t}.txt"
            before=$(wc -l < results/summary.csv 2>/dev/null || echo 0)

            limit=$TIMEOUT; [ "$m" = none ] && limit=$FREEZE_TIMEOUT
            # --foreground: only the warehouse gets SIGINT; it stops its stores.
            timeout --foreground -s INT -k 10 "$limit" \
                ./warehouse $COMMON --stores "$stores" --workloads "workloads/$wl" \
                            --sched "$s" --cache "$c" --deadlock "$m" > "$log" 2>&1

            status=COMPLETED
            if grep -q "stopped by Ctrl-C" "$log"; then
                # Frozen = deadlock seen and never recovered; otherwise just slow.
                dl=$(grep -o "Deadlocks detected : [0-9]*" "$log" | awk '{print $NF}')
                rc=$(grep -o "Recoveries         : [0-9]*" "$log" | awk '{print $NF}')
                if [ "${dl:-0}" -gt 0 ] && [ "${rc:-0}" -lt "${dl:-0}" ]; then
                    status=FROZEN
                else
                    status=TIMEOUT
                fi
            fi
            audit=$(grep -o "Inv Audit.*-> [A-Z]*" "$log" | awk '{print $NF}' | head -1)
            done_orders=$(grep -m1 "^Scheduling results:" "$log" | awk '{print $3}')
            after=$(wc -l < results/summary.csv 2>/dev/null || echo 0)
            if [ "$after" -gt "$before" ]; then
                row=$(tail -1 results/summary.csv)
            else
                row=""; status=CRASHED
            fi
            # summary.csv columns: 8 avg_wait 9 avg_tat 14 throughput 17 hit_rate
            # 18 deadlocks 19 recoveries 20 unsafe 21 runtime 22 rollbacks
            # 23 aborts 24 avg_gear_wait
            echo "$row" | awk -F, -v wl="$wl" -v s="$s" -v c="$c" -v m="$m" -v t="$t" \
                -v st="$status" -v d="${done_orders:-0}" -v e="$expected" -v a="${audit:-NA}" '
                { printf "%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n",
                  wl,s,c,m,t,st,d,e,$21,$18,$19,$22,$23,$20,$24,$8,$9,$14,$17,a }' >> "$CSV"

            printf "[%3d/%3d] %-8s %-8s %-5s %-7s t%d  %-9s orders %3s/%-3s  deadlocks=%s audit=%s\n" \
                "$n" "$total" "$wl" "$s" "$c" "$m" "$t" "$status" "${done_orders:-0}" "$expected" \
                "$(echo "$row" | cut -d, -f18)" "${audit:-NA}"
        done
    done; done; done
done

# ---- grouped summary: one line per workload x deadlock mode ----
{
    echo "Part 4 results  ($STAMP)  equipment: 2 forklifts, 2 docks, 3 bins, 4 workers"
    echo "Each group = every scheduler x cache x trial combination for that workload + mode"
    echo
    printf "%-9s %-8s %5s %9s %7s %8s %11s %9s %10s %7s %11s %11s %8s\n" \
        workload mode runs completed frozen timeout avg_runtime deadlocks recoveries aborts bankers_den avg_gear_ms audit_ok
    awk -F, 'NR > 1 {
        k = $1 "," $4
        if (!(k in runs)) order[++no] = k
        runs[k]++; if ($6 == "COMPLETED") { comp[k]++; rt[k] += $9 } else if ($6 == "FROZEN") fr[k]++; else to[k]++
        dl[k] += $10; rc[k] += $11; ab[k] += $13; ud[k] += $14; gw[k] += $15
        if ($20 == "PASS") ok[k]++
    } END {
        for (i = 1; i <= no; i++) { k = order[i]; split(k, p, ",")
            printf "%-9s %-8s %5d %9d %7d %8d %10.2fs %9d %10d %7d %11d %11.1f %5d/%d\n",
                p[1], p[2], runs[k], comp[k], fr[k], to[k], comp[k] ? rt[k] / comp[k] : 0,
                dl[k], rc[k], ab[k], ud[k], gw[k] / runs[k], ok[k], runs[k] }
    }' "$CSV"
    echo
    echo "completed = every order finished (DONE or REJECTED) before the timeout"
    echo "frozen    = deadlocked and never recovered; stopped with SIGINT after ${FREEZE_TIMEOUT}s (none) / ${TIMEOUT}s"
    echo "timeout   = still making progress when stopped after ${TIMEOUT}s (not a deadlock)"
    echo "avg_runtime is over completed runs only"
    echo "audit_ok  = inventory audit PASS (no lost updates) out of runs"
} | tee "$OUT/summary.txt"

echo
echo "Per-run rows : $CSV"
echo "Run logs     : $OUT/logs/"
