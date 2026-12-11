# OS_Final_Brito_Brogna_Brown_Burcham
## Warehouse Order Fulfillment System
**CSC 3320 — Operating Systems Final Project**  
**Team:** Wander Brito Martinez, Todd Brogna, Michael Brown, Wesley Burcham

A multi-process, multi-threaded warehouse fulfillment simulator in C that integrates core operating system concepts—inter-process communication (TCP sockets & `fork`/`exec`), thread pools & synchronization (mutexes, condition variables, counting semaphores), CPU scheduling (`FCFS`, `SJF`, `Priority` with aging, `RR`), page-based virtual memory caching (`FIFO`, `LRU`, `Clock`), deadlock management (prevention, Banker's algorithm avoidance, wait-for-graph detection & recovery), and binary file-system persistence.

---

## System Requirements & Dependencies

* **OS:** Linux 
* **Compiler:** `gcc` with C11 support (`-std=c11`)
* **Libraries:** POSIX Threads (`-pthread`) and Standard Math (`-lm`)
* **Build Tool:** GNU `make`

---

## Project Architecture

```text
.
├── common.h           # Shared structs (Order, Message, Config), constants, and function contracts
├── warehouse.c        # Main server process: CLI parsing, subsystem lifecycle, fork/exec stores
├── store.c            # Client store process: reads workload files and sends orders over TCP
├── init_inventory.c   # Utility to initialize or dump the binary inventory database
├── ipc.c              # TCP socket helpers (send_msg, recv_msg, connect_to_warehouse)
├── fileio.c           # Thread-safe logging, directory setup, and paged binary inventory I/O
├── server.c           # Listener & per-store reader threads receiving incoming orders
├── workers.c          # Picker thread pool, bounded-buffer order queue, bin locks, packing semaphore
├── scheduler.c        # Order scheduling policies (FCFS, SJF, PRIORITY, RR) & metrics
├── cache.c            # Fixed-frame inventory page cache (FIFO, LRU, CLOCK)
├── resources.c        # Forklift & dock resource manager (deadlock prevention/avoidance/detection)
├── Makefile           # Build, run, and Part 2 concurrency test targets
└── workloads/         # Store order workload files (store1.txt, store2.txt, ...)
```

*Runtime directories (`data/`, `logs/`, `reports/`, `results/`) are generated automatically on execution.*

---

## Compilation

Build all three executables (`warehouse`, `store`, and `init_inventory`):

```bash
make
```

To clean compiled binaries and temporary test files (preserving `data/`):

```bash
make clean
```

---

## Execution Instructions

### 1. Initialize the Inventory Database
Before running the warehouse, generate `data/inventory.dat` (default: 200 items, 500 units each):

```bash
./init_inventory 200 500
```

You can inspect the current inventory at any time as CSV:

```bash
./init_inventory --dump
```

### 2. Run the Warehouse Simulation
Run with default settings (3 stores, 4 picker threads, `FCFS` scheduling, `LRU` cache, Banker's deadlock avoidance):

```bash
make run
```

Or run `./warehouse` directly with custom flags:

```bash
./warehouse --stores 4 --workers 8 --sched PRIORITY --cache CLOCK --frames 6 --deadlock avoid
```

### Command-Line Options (`./warehouse`)

| Flag | Description | Default |
| :--- | :--- | :--- |
| `--stores N` | Number of store client processes to `fork()` | `3` |
| `--workers N` | Number of picker worker threads in the pool | `4` |
| `--sched P` | Scheduling algorithm: `FCFS` \| `SJF` \| `PRIORITY` \| `RR` | `FCFS` |
| `--quantum N` | Round Robin time slice (units of work per turn) | `8` |
| `--cache P` | Page replacement policy: `FIFO` \| `LRU` \| `CLOCK` | `LRU` |
| `--frames N` | Number of page frames in the inventory cache | `4` |
| `--deadlock M` | Deadlock mode: `none` \| `prevent` \| `avoid` \| `detect` | `avoid` |
| `--forklifts N` | Total forklifts available in the warehouse | `3` |
| `--docks N` | Total loading docks available | `2` |
| `--workloads DIR` | Directory containing `store1.txt`, `store2.txt`, etc. | `workloads` |
| `--port N` | TCP listening port | `5050` |
| `--unit-us N` | Simulated pick time per unit (microseconds) | `2000` |
| `--grab-us N` | Delay between acquiring gear (microseconds) | `3000` |
| `--no-locks` | Disable per-bin mutexes to demonstrate race conditions | *Enabled* |
| `--trace` | Log every cache page access to `data/access_trace.txt` | *Off* |
| `--quiet` | Suppress live log output to `stdout` | *Off* |

---

## Testing & Live Demo Targets

### Concurrency & Synchronization Tests (Part 2)
* **Verify thread safety (with bin mutexes enabled):**
  ```bash
  make test-workers
  ```
  Generates randomized multi-store workloads targeting overlapping shelves and runs an end-of-run inventory audit verifying zero lost updates (`Inv Audit: PASS`).

* **Demonstrate race conditions (with bin mutexes disabled):**
  ```bash
  make test-workers-race
  ```
  Runs the stress workload with `--no-locks`, demonstrating lost inventory updates when concurrent picker threads modify shared shelves without mutual exclusion (`Inv Audit: FAIL`).

---

## Outputs & Logs

Each execution automatically creates:
* `logs/transactions.log` & `logs/store_<id>.log` — Timestamped, thread-safe event logs.
* `reports/run_<timestamp>_<policy>/summary.txt` — Full subsystem report and inventory audit.
* `reports/run_<timestamp>_<policy>/orders.csv` — Per-order wait, turnaround, and response metrics.
* `results/summary.csv` — Appended summary row across runs for policy comparisons.