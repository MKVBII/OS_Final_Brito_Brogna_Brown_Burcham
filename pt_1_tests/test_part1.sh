#!/bin/bash
# test_part1.sh test part 1 on its own, using fake versions of parts 2-4
#
# Run from the project folder (where warehouse.c is):
#     bash pt_1_tests/test_part1.sh      (or whatever the test folder is called)
#
# What gets tested (all part 1 jobs):
#   1. everything compiles with the fakes in stubs.c
#   2. the warehouse forks one process per store and waits for all of them
#   3. orders travel store -> warehouse -> store over TCP (ACK + DONE)
#   4. bad orders get REJECTED (bad item, too many forklifts, too many bins)
#      and the store still finishes
#   5. the inventory file is read and written correctly
#   6. a report folder is made for the run
#   7. no store processes are left behind afterwards
#   8. Ctrl-C shuts everything down cleanly
#
# The fake warehouse is built as ./warehouse_test so it never gets mixed up
# with the real ./warehouse.

# Works no matter what this folder is called (tests/, pt_1_tests/, ...):
# HERE = this test folder, and we run from the project folder above it.
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE/.."
PORT=5099
PASS=0
FAIL=0

check() {              # check "description" <command that should succeed>
    local desc="$1"; shift
    if "$@" > /dev/null 2>&1; then
        echo "  PASS  $desc"; PASS=$((PASS + 1))
    else
        echo "  FAIL  $desc"; FAIL=$((FAIL + 1))
    fi
}

qty_of() {             # qty_of <item_id>  -> current quantity in the inventory file
    ./init_inventory --dump | awk -F, -v id="$1" '$1 == id { print $3 }'
}

echo "== building part 1 with fake parts 2-4 =="
CFLAGS="-Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -O2 -g -pthread -I."
check "warehouse_test compiles" gcc $CFLAGS -o warehouse_test \
      warehouse.c server.c ipc.c fileio.c "$HERE/stubs.c"
check "store compiles"          gcc $CFLAGS -o store store.c ipc.c fileio.c
check "init_inventory compiles" gcc $CFLAGS -o init_inventory \
      init_inventory.c fileio.c ipc.c
[ -x warehouse_test ] && [ -x store ] && [ -x init_inventory ] || { echo "build failed, stopping"; exit 1; }

echo "== normal run: 2 stores, 11 orders, 3 of them bad =="
rm -rf logs reports results
./init_inventory 50 100 > /dev/null
./warehouse_test --quiet --port $PORT --stores 2 --workloads "$HERE/workloads" > /tmp/p1_run.txt 2>&1
check "warehouse exits normally"              test $? -eq 0
check "forked 2 store processes"              test "$(grep -c 'forked store' logs/transactions.log)" -eq 2
check "both store processes exited cleanly"   test "$(grep -c 'finished (exit code 0)' logs/transactions.log)" -eq 2
check "store 1: sent 6, done 5, rejected 1"   grep -q 'sent=6 done=5 rejected=1' logs/store_1.log
check "store 2: sent 5, done 3, rejected 2"   grep -q 'sent=5 done=3 rejected=2' logs/store_2.log
check "warehouse logged 3 rejections"         test "$(grep -c 'REJECTED' logs/transactions.log)" -eq 3
check "warehouse finished 8 orders"           test "$(grep -c 'FAKEWORKER.*DONE' logs/transactions.log)" -eq 8
check "bins=2 order was read (needs ..+2B)"   grep -q 'needs 1F+1D+2B' logs/transactions.log

echo "== inventory file =="
# good orders take: item1 5+2+1=8, item2 3+1=4, item3 10+2=12, item4 4
check "item 1: 100 -> 92"                     test "$(qty_of 1)" -eq 92
check "item 2: 100 -> 96"                     test "$(qty_of 2)" -eq 96
check "item 3: 100 -> 88"                     test "$(qty_of 3)" -eq 88
check "item 4: 100 -> 96"                     test "$(qty_of 4)" -eq 96
check "item 6: 100 -> 97 (the bins=2 order)"  test "$(qty_of 6)" -eq 97
check "item 5 untouched (bad bins order)"    test "$(qty_of 5)" -eq 100
check "untouched item 10 still 100"           test "$(qty_of 10)" -eq 100
check "inventory still has 50 items"          test "$(./init_inventory --dump | tail -n +2 | wc -l)" -eq 50

echo "== report folder =="
RUN_DIR=$(ls -d reports/run_* 2>/dev/null | head -1)
check "a run folder was created"              test -n "$RUN_DIR"
check "it holds summary.txt"                  test -s "$RUN_DIR/summary.txt"
check "summary row added to results/"         test -s results/summary.csv

echo "== cleanup =="
sleep 0.3
check "no store processes left behind"        bash -c '! pgrep -x store'

echo "== Ctrl-C shutdown =="
./warehouse_test --quiet --port $PORT --stores 1 --workloads "$HERE/workloads_slow" > /tmp/p1_ctrlc.txt 2>&1 &
WPID=$!
sleep 1.5
kill -INT $WPID
for i in $(seq 1 50); do kill -0 $WPID 2>/dev/null || break; sleep 0.1; done
check "warehouse stops within 5 s of Ctrl-C"  bash -c "! kill -0 $WPID"
check "report says it was stopped by Ctrl-C"  grep -q 'stopped by Ctrl-C' /tmp/p1_ctrlc.txt
sleep 0.3
check "store process was stopped too"         bash -c '! pgrep -x store'

echo
echo "RESULT: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
