#!/usr/bin/env bash
#
# tests/demo_deadlock.sh  Part 4 live demo (also: make demo-deadlock)
#
#   Act 1  --deadlock none    deadlock happens, detector reports it, nothing
#                             recovers -> the warehouse FREEZES (auto-stopped)
#   Act 2  --deadlock detect  same workload: deadlock happens, wait-for graph
#                             cycle is printed, a victim is rolled back, and
#                             every order still finishes
#   Act 3  --deadlock avoid   Banker's algorithm, same workload, 5 runs in a
#                             row: zero deadlocks, a few "unsafe" requests
#                             are delayed instead
#   Act 4  --deadlock prevent resource ordering (bonus): also zero deadlocks
#
#   ./tests/demo_deadlock.sh             pause before each act (press Enter)
#   ./tests/demo_deadlock.sh --no-pause  run straight through
#
cd "$(dirname "$0")/.." || exit 1
PAUSE=1
[ "${1:-}" = "--no-pause" ] && PAUSE=0

B=$(tput bold 2>/dev/null); N=$(tput sgr0 2>/dev/null)
EQUIP="--forklifts 2 --docks 2 --bins 3"
RUN="./warehouse --stores 4 --workers 4 $EQUIP --workloads workloads/deadlock --unit-us 1000 --grab-us 15000 --quiet"

act() {
    echo
    echo "${B}==================================================================${N}"
    echo "${B}$1${N}"
    echo "${B}==================================================================${N}"
    shift
    for line in "$@"; do echo "  $line"; done
    if [ "$PAUSE" = 1 ]; then read -r -p "  [press Enter to run] " _; fi
}

# Print only the interesting lines of a run's summary.
brief() {
    grep -E "^Runtime|^Scheduling results|Deadlocks detected|Recoveries|Banker's denials|Gear waits|Inv Audit" "$1" \
        | sed 's/^/  | /'
}

make -s all || exit 1
: > logs/deadlock.log 2>/dev/null || true

act "SETUP: the deadlock-prone workload" \
    "4 stores x 10 orders. Every order needs 1 forklift + 1 bin + 1 dock." \
    "Equipment: 2 forklifts, 2 docks, 3 bins, and 4 picker threads." \
    "Stores 1 & 3 = normal crews     : forklift -> bin -> dock" \
    "Stores 2 & 4 = dock-first crews : dock -> bin -> forklift" \
    "Opposite grab order + hold-and-wait = circular wait."
head -6 workloads/deadlock/store1.txt | sed 's/^/  store1| /'
head -6 workloads/deadlock/store2.txt | sed 's/^/  store2| /'

# ------------------------------------------------------------------ Act 1
act "ACT 1: --deadlock none  (no protection)" \
    "The detector thread only REPORTS; nobody recovers. Auto-stop after 6 s."
./init_inventory 200 500 > /dev/null
timeout --foreground -s INT -k 10 6 $RUN --deadlock none > /tmp/demo_none.txt
brief /tmp/demo_none.txt
echo "  -> ${B}FROZEN${N}: the workers above are stuck forever; we had to Ctrl-C it."

# ------------------------------------------------------------------ Act 2
act "ACT 2: --deadlock detect  (let it happen, detect, recover)" \
    "Detector runs every 250 ms: detection algorithm -> wait-for graph ->" \
    "cycle -> cheapest victim gives back its gear and its order is requeued."
./init_inventory 200 500 > /dev/null
$RUN --deadlock detect --recovery rollback > /tmp/demo_detect.txt
brief /tmp/demo_detect.txt
echo "  -> every order finished even though deadlocks happened."
echo "     Full dumps (allocation table, edges, cycle, victim): logs/deadlock.log"

# ------------------------------------------------------------------ Act 3
act "ACT 3: --deadlock avoid  (Banker's algorithm), 5 runs in a row" \
    "Each order declares its max claim; a unit is granted only if the" \
    "resulting state is SAFE. Same workload, same equipment."
for i in 1 2 3 4 5; do
    ./init_inventory 200 500 > /dev/null
    $RUN --deadlock avoid > /tmp/demo_avoid.txt 2>&1
    printf "  run %d: %-28s %-26s %s\n" "$i" \
        "$(grep -o 'Scheduling results: [0-9]* orders' /tmp/demo_avoid.txt)" \
        "$(grep -o 'Deadlocks detected : [0-9]*' /tmp/demo_avoid.txt | tr -s ' ')" \
        "$(grep -o "Banker's denials   : [0-9]*" /tmp/demo_avoid.txt | tr -s ' ')"
done
echo "  -> ${B}0 deadlocks every time${N}; unsafe requests were simply delayed."

# ------------------------------------------------------------------ Act 4
act "ACT 4 (bonus): --deadlock prevent  (one global grab order)" \
    "Every crew grabs forklift -> bin -> dock, so a cycle can't form."
./init_inventory 200 500 > /dev/null
$RUN --deadlock prevent > /tmp/demo_prevent.txt 2>&1
brief /tmp/demo_prevent.txt

echo
echo "${B}Demo finished.${N}  Compare all modes on all workloads: ./tests/run_all.sh --quick"
