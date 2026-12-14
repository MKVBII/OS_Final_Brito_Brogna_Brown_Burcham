# Compiles the warehouse order fulfillment system
#
# Usage:
#   make                   -> build warehouse, store, and init_inventory
#   make run               -> initialize inventory and run with default settings
#   make test-workers      -> Part 2 test: stress-test thread pool & locks (should PASS)
#   make test-workers-race -> Part 2 demo: run with --no-locks to show race condition (should FAIL)
#   make demo-deadlock     -> Part 4 demo: trigger deadlock, detect+recover, then Banker's
#   make test-deadlock     -> Part 4 test: deadlock workload under none/prevent/avoid/detect
#   make test-all          -> Part 4 test: every sched x cache x deadlock combination
#   make clean             -> delete compiled files and temp test workloads (keeps data/)

CC = gcc

# Show warnings, use C11 + POSIX extensions (clock_gettime, pread, etc.), enable threads
CFLAGS = -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -pthread -g

# Link the math library
LDLIBS = -lm

WAREHOUSE_OBJS = warehouse.o server.o fileio.o ipc.o workers.o scheduler.o cache.o resources.o
STORE_OBJS     = store.o fileio.o ipc.o
INIT_OBJS      = init_inventory.o fileio.o ipc.o

# Default target: build all three executables
all: warehouse store init_inventory

warehouse: $(WAREHOUSE_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

store: $(STORE_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

init_inventory: $(INIT_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# ---- Core & Part 1 Object Files ----
warehouse.o: warehouse.c common.h
	$(CC) $(CFLAGS) -c warehouse.c

server.o: server.c common.h
	$(CC) $(CFLAGS) -c server.c

fileio.o: fileio.c common.h
	$(CC) $(CFLAGS) -c fileio.c

ipc.o: ipc.c common.h
	$(CC) $(CFLAGS) -c ipc.c

store.o: store.c common.h
	$(CC) $(CFLAGS) -c store.c

init_inventory.o: init_inventory.c common.h
	$(CC) $(CFLAGS) -c init_inventory.c

# ---- Part 2 Object File (Threads & Sync) ----
workers.o: workers.c common.h
	$(CC) $(CFLAGS) -c workers.c

# ---- Part 3 Object Files (Scheduling & Memory) ----
scheduler.o: scheduler.c common.h
	$(CC) $(CFLAGS) -c scheduler.c

cache.o: cache.c common.h
	$(CC) $(CFLAGS) -c cache.c

# ---- Part 4 Object File (Deadlock) ----
resources.o: resources.c common.h
	$(CC) $(CFLAGS) -c resources.c

# Build if needed, create default inventory, and run
run: all
	./init_inventory 200 500
	./warehouse

# Helper target: generate 4 fresh, randomized workload files every run
gen_worker_workloads:
	mkdir -p test_workloads
	for s in 1 2 3 4; do \
		awk -v seed=$$(($$(date +%s) + s * 137)) -v store=$$s 'BEGIN { \
			srand(seed); \
			printf "# Randomized stress workload for store %d (seed=%d)\n", store, seed; \
			for (i = 0; i < 15; i++) { \
				delay = int(rand() * 12) + 1; \
				prio  = (rand() < 0.35) ? "E" : "S"; \
				n_items = int(rand() * 4) + 2; \
				line = sprintf("%d %s 1 1 %d", delay, prio, int(rand() * 2)); \
				delete used; \
				for (j = 0; j < n_items; j++) { \
					item = int(rand() * 8); \
					while (item in used) item = int(rand() * 8); \
					used[item] = 1; \
					qty = int(rand() * 5) + 1; \
					line = line sprintf(" %d:%d", item, qty); \
				} \
				print line; \
			} \
		}' > test_workloads/store$$s.txt; \
	done

# Part 2 Test: 8 picker threads vs 4 stores with bin locks ON (should PASS Inv Audit)
test-workers: all gen_worker_workloads
	./init_inventory 64 1000
	./warehouse --stores 4 --workers 8 --workloads test_workloads --unit-us 1000 --quiet

# Part 2 Demo: Same stress test with --no-locks to prove race conditions happen (should FAIL Inv Audit)
test-workers-race: all gen_worker_workloads
	./init_inventory 64 1000
	./warehouse --stores 4 --workers 8 --workloads test_workloads --unit-us 1000 --no-locks --quiet

# ---- Part 4: Deadlock & Testing ----
# Live demo: deadlock happens -> detected -> recovered, then Banker's prevents it
demo-deadlock: all
	./tests/demo_deadlock.sh

# Same deadlock-prone workload in all four deadlock modes (none times out on purpose)
test-deadlock: all
	./tests/run_all.sh --quick

demo-rr-clock: all
	test -f test_workloads/store1.txt || $(MAKE) gen_worker_workloads
	./init_inventory 64 1000
	./warehouse --stores 4 --workers 8 --workloads test_workloads --sched RR --quantum 8 --cache CLOCK --frames 2 --quiet


demo-cache: all
	test -f test_workloads/store1.txt || $(MAKE) gen_worker_workloads
	./init_inventory 64 1000
	./warehouse --stores 4 --workers 8 --workloads test_workloads --sched RR --quantum 8 --cache FIFO --frames 2 --quiet
	./init_inventory 64 1000
	./warehouse --stores 4 --workers 8 --workloads test_workloads --sched RR --quantum 8 --cache LRU --frames 2 --quiet
	./init_inventory 64 1000
	./warehouse --stores 4 --workers 8 --workloads test_workloads --sched RR --quantum 8 --cache CLOCK --frames 2 --quiet


# Every policy combination (sched x cache x deadlock) on small/large/deadlock workloads
test-all: all
	./tests/run_all.sh

# Delete build outputs and temp test workloads (leaving data/ folder alone)
clean:
	rm -f *.o warehouse store init_inventory
	rm -rf test_workloads

.PHONY: all run test-workers test-workers-race clean gen_worker_workloads demo-deadlock test-deadlock demo-rr-clock demo-cache test-all