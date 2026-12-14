/*
 * warehouse.c the MAIN program (the "boss" process)
 *
 * WHAT HAPPENS WHEN YOU RUN  ./warehouse
 *   1. Read the command-line settings (which scheduler, which cache rule, ...).
 *   2. Make sure our folders exist, open the log, open the inventory file.
 *   3. Start every subsystem:
 *        - the inventory cache           (Part 3)
 *        - the resource manager          (Part 4)
 *        - the network server            (Part 1)
 *        - the worker thread pool        (Part 2)
 *        - the deadlock detector thread  (Part 4, only in some modes)
 *   4. fork() + exec() one STORE process per store. Each store reads its
 *      workload file and sends orders to us over the network.
 *   5. waitpid() for every store to finish. (A store only finishes after all
 *      of its orders come back DONE — so when they're all gone, we're done.)
 *   6. Shut everything down in a safe order, write this run's report folder,
 *      and exit.
 *
 * OS CONCEPTS: process creation (fork/exec), waiting on children (waitpid,
 *   no zombies), signals (Ctrl-C handled cleanly), plus it ties all the
 *   other concepts together into one system.
 **/
#include "common.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>

/*
 * THE ONE AND ONLY COPY OF THE SETTINGS, with sensible defaults.
 * Every other file sees this through "extern Config g_config" in common.h.
 */
Config g_config = {
    .num_stores       = 3,
    .num_workers      = 4,
    .port             = DEFAULT_PORT,
    .sched            = SP_FCFS,
    .quantum          = 8,
    .cache            = CACHE_LRU,
    .frames           = 4,
    .disk_us          = 300,
    .trace            = 0,
    .deadlock         = DL_AVOID,
    .total_forklifts  = 3,
    .total_docks      = 2,
    .total_bins       = 4,
    .recovery         = RECOVER_ROLLBACK,
    .detect_ms        = 250,
    .grab_us          = 3000,
    .unit_us          = 2000,
    .pack_us          = 4000,
    .packing_stations = 2,
    .use_bin_locks    = 1,
    .quiet            = 0,
    .workload_dir     = "workloads",
};

// names for printing
static const char *sched_name(SchedPolicy p)
{
    switch (p) {
    case SP_FCFS:     return "FCFS";
    case SP_SJF:      return "SJF";
    case SP_PRIORITY: return "PRIORITY";
    case SP_RR:       return "RR";
    }
    return "?";
}
static const char *cache_name(CachePolicy p)
{
    switch (p) {
    case CACHE_FIFO:  return "FIFO";
    case CACHE_LRU:   return "LRU";
    case CACHE_CLOCK: return "CLOCK";
    }
    return "?";
}
static const char *dl_name(DeadlockMode m)
{
    switch (m) {
    case DL_NONE:    return "none";
    case DL_PREVENT: return "prevent";
    case DL_AVOID:   return "avoid";
    case DL_DETECT:  return "detect";
    }
    return "?";
}

// command line
static void usage(void)
{
    printf(
"Usage: ./warehouse [options]\n"
"  --stores N        number of store processes to fork      (default 3)\n"
"  --workers N       number of picker threads                (default 4)\n"
"  --sched P         FCFS | SJF | PRIORITY | RR              (default FCFS)\n"
"  --quantum N       Round Robin: units of work per turn     (default 8)\n"
"  --cache P         FIFO | LRU | CLOCK                      (default LRU)\n"
"  --frames N        pages that fit in the cache             (default 4)\n"
"  --deadlock M      none | prevent | avoid | detect         (default avoid)\n"
"  --forklifts N     forklifts the warehouse owns            (default 3)\n"
"  --docks N         loading docks                           (default 2)\n"
"  --bins N          staging bins                            (default 4)\n"
"  --recovery R      detect mode victim: rollback | abort    (default rollback)\n"
"  --detect-ms N     deadlock detector period in ms          (default 250)\n"
"  --workloads DIR   folder holding store1.txt, store2.txt.. (default workloads)\n"
"  --port N          TCP port                                (default 5050)\n"
"  --unit-us N       microseconds to pick one unit           (default 2000)\n"
"  --grab-us N       microseconds between grabbing each piece of gear (default 3000;\n"
"                    bigger = longer hold-and-wait = deadlock more likely)\n"
"  --no-locks        turn OFF shelf locks to SHOW a race condition\n"
"  --trace           save every cache page access to data/access_trace.txt\n"
"  --quiet           don't echo the log to the screen\n");
}

static void parse_args(int argc, char **argv)
{
    static struct option opts[] = {
        {"stores",    required_argument, 0, 's'},
        {"workers",   required_argument, 0, 'w'},
        {"sched",     required_argument, 0, 'S'},
        {"quantum",   required_argument, 0, 'q'},
        {"cache",     required_argument, 0, 'c'},
        {"frames",    required_argument, 0, 'f'},
        {"deadlock",  required_argument, 0, 'd'},
        {"forklifts", required_argument, 0, 'F'},
        {"docks",     required_argument, 0, 'D'},
        {"bins",      required_argument, 0, 'B'},
        {"recovery",  required_argument, 0, 'R'},
        {"detect-ms", required_argument, 0, 'T'},
        {"workloads", required_argument, 0, 'W'},
        {"port",      required_argument, 0, 'p'},
        {"unit-us",   required_argument, 0, 'u'},
        {"grab-us",   required_argument, 0, 'g'},
        {"no-locks",  no_argument,       0, 'n'},
        {"trace",     no_argument,       0, 't'},
        {"quiet",     no_argument,       0, 'Q'},
        {"help",      no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };
    int c;
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 's': g_config.num_stores  = atoi(optarg); break;
        case 'w': g_config.num_workers = atoi(optarg); break;
        case 'q': g_config.quantum     = atoi(optarg); break;
        case 'f': g_config.frames      = atoi(optarg); break;
        case 'F': g_config.total_forklifts = atoi(optarg); break;
        case 'D': g_config.total_docks     = atoi(optarg); break;
        case 'B': g_config.total_bins      = atoi(optarg); break;
        case 'T': g_config.detect_ms       = atoi(optarg); break;
        case 'R':
            if      (!strcasecmp(optarg, "rollback")) g_config.recovery = RECOVER_ROLLBACK;
            else if (!strcasecmp(optarg, "abort"))    g_config.recovery = RECOVER_ABORT;
            else { usage(); exit(1); }
            break;
        case 'p': g_config.port        = atoi(optarg); break;
        case 'u': g_config.unit_us     = atoi(optarg); break;
        case 'g': g_config.grab_us     = atoi(optarg); break;
        case 'n': g_config.use_bin_locks = 0; break;
        case 't': g_config.trace       = 1; break;
        case 'Q': g_config.quiet       = 1; break;
        case 'W': snprintf(g_config.workload_dir, sizeof(g_config.workload_dir), "%s", optarg); break;
        case 'S':
            if      (!strcasecmp(optarg, "FCFS"))     g_config.sched = SP_FCFS;
            else if (!strcasecmp(optarg, "SJF"))      g_config.sched = SP_SJF;
            else if (!strcasecmp(optarg, "PRIORITY")) g_config.sched = SP_PRIORITY;
            else if (!strcasecmp(optarg, "RR"))       g_config.sched = SP_RR;
            else { usage(); exit(1); }
            break;
        case 'c':
            if      (!strcasecmp(optarg, "FIFO"))  g_config.cache = CACHE_FIFO;
            else if (!strcasecmp(optarg, "LRU"))   g_config.cache = CACHE_LRU;
            else if (!strcasecmp(optarg, "CLOCK")) g_config.cache = CACHE_CLOCK;
            else { usage(); exit(1); }
            break;
        case 'd':
            if      (!strcasecmp(optarg, "none"))    g_config.deadlock = DL_NONE;
            else if (!strcasecmp(optarg, "prevent")) g_config.deadlock = DL_PREVENT;
            else if (!strcasecmp(optarg, "avoid"))   g_config.deadlock = DL_AVOID;
            else if (!strcasecmp(optarg, "detect"))  g_config.deadlock = DL_DETECT;
            else { usage(); exit(1); }
            break;
        default: usage(); exit(c == 'h' ? 0 : 1);
        }
    }

    // Keep numbers inside safe limits so a typo can't crash anything.
    if (g_config.num_stores  < 1) g_config.num_stores  = 1;
    if (g_config.num_stores  > MAX_STORES)  g_config.num_stores  = MAX_STORES;
    if (g_config.num_workers < 1) g_config.num_workers = 1;
    if (g_config.num_workers > MAX_WORKERS) g_config.num_workers = MAX_WORKERS;
    if (g_config.quantum     < 1) g_config.quantum     = 1;
    if (g_config.frames      < 1) g_config.frames      = 1;
}

/*
 * CTRL-C HANDLING
 * A signal handler must do almost nothing. We just raise a flag; the main
 * loop notices it and shuts down properly.
 */
static volatile sig_atomic_t got_sigint = 0;
static void on_sigint(int sig) { (void)sig; got_sigint = 1; }

// the summary CSV row
static void append_summary_csv(double runtime)
{
    SchedStats s;  scheduler_get_stats(&s);
    CacheStats cs; cache_get_stats(&cs);
    RmStats    rs; rm_get_stats(&rs);

    const char *path = "results/summary.csv";
    int new_file = (access(path, F_OK) != 0);   // write the header only once
    FILE *f = fopen(path, "a");
    if (!f) return;
    if (new_file)
        fprintf(f, "sched,quantum,cache,frames,deadlock,workers,orders,"
                   "avg_wait_ms,avg_turnaround_ms,avg_response_ms,max_wait_ms,"
                   "avg_tat_express_ms,avg_tat_standard_ms,throughput_per_s,"
                   "cache_hits,cache_misses,hit_rate,deadlocks,recoveries,"
                   "unsafe_denials,runtime_s,rollbacks,aborts,avg_gear_wait_ms,"
                   "workloads\n");
    fprintf(f, "%s,%d,%s,%d,%s,%d,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.2f,"
               "%ld,%ld,%.3f,%ld,%ld,%ld,%.2f,%ld,%ld,%.1f,%s\n",
            sched_name(g_config.sched), g_config.quantum,
            cache_name(g_config.cache), g_config.frames,
            dl_name(g_config.deadlock), g_config.num_workers, s.orders,
            s.avg_wait * 1000, s.avg_turnaround * 1000, s.avg_response * 1000,
            s.max_wait * 1000, s.avg_turnaround_express * 1000,
            s.avg_turnaround_standard * 1000, s.throughput,
            cs.hits, cs.misses, cs.hit_rate,
            rs.deadlocks_detected, rs.recoveries, rs.unsafe_denials, runtime,
            rs.rollbacks, rs.aborts, rs.avg_block_ms, g_config.workload_dir);
    fclose(f);
}

int main(int argc, char **argv)
{
    parse_args(argc, argv);

    // Step 2: folders, log, inventory
    if (init_dirs() != 0) return 1;
    log_init("logs/transactions.log", !g_config.quiet);
    log_event("MAIN", "===== NEW RUN  sched=%s cache=%s(frames=%d) deadlock=%s "
                      "stores=%d workers=%d locks=%s =====",
              sched_name(g_config.sched), cache_name(g_config.cache), g_config.frames,
              dl_name(g_config.deadlock), g_config.num_stores, g_config.num_workers,
              g_config.use_bin_locks ? "on" : "OFF");

    if (inventory_open("data/inventory.dat") != 0) {
        fprintf(stderr, "Could not open data/inventory.dat — run ./init_inventory first.\n");
        return 1;
    }

    // Take a snapshot of starting stock so we can check at the end that
    // every unit shipped was subtracted exactly once (no lost updates).
    int  n_items = inventory_num_items();
    int *initial = calloc((size_t)n_items, sizeof(int));
    InventoryRecord page[RECORDS_PER_PAGE];
    for (int p = 0; p < inventory_num_pages(); p++) {
        inventory_read_page(p, page);
        for (int i = 0; i < RECORDS_PER_PAGE; i++)
            if (page[i].item_id >= 0) initial[page[i].item_id] = page[i].quantity;
    }
    log_event("MAIN", "inventory loaded: %d items in %d pages",
              n_items, inventory_num_pages());

    // Step 3: start every subsystem
    cache_init();                                  // Part 3
    rm_init();                                     // Part 4
    if (server_start(g_config.port) != 0) return 1;// Part 1
    workers_start(g_config.num_workers);           // Part 2
    if (g_config.deadlock == DL_DETECT || g_config.deadlock == DL_NONE)
        rm_start_detector();                       // Part 4

    // Install the Ctrl-C handler. NOT using SA_RESTART on purpose: we WANT
    // waitpid() to be interrupted so the main loop can react right away.
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);

    double t_start = now_sec();

    // Step 4: fork + exec one process per store
    pid_t kids[MAX_STORES];
    int   n_kids = 0;
    for (int s = 1; s <= g_config.num_stores; s++) {
        char path[512], id_str[16], port_str[16];
        snprintf(path, sizeof(path), "%s/store%d.txt", g_config.workload_dir, s);
        snprintf(id_str, sizeof(id_str), "%d", s);
        snprintf(port_str, sizeof(port_str), "%d", g_config.port);

        if (access(path, R_OK) != 0) {
            log_event("MAIN", "skipping store %d: no workload file %s", s, path);
            continue;
        }

        pid_t pid = fork();          // make an exact copy of this process ...
        if (pid < 0) { perror("fork"); continue; }
        if (pid == 0) {
            // ... in the CHILD copy, replace ourselves with the store program.
            execl("./store", "store", id_str, path, port_str, (char *)NULL);
            perror("execl ./store");  // only reached if exec failed
            _exit(127);
        }
        // PARENT: remember the child's process id.
        kids[n_kids++] = pid;
        log_event("MAIN", "forked store %d as process %d", s, (int)pid);
    }

    // Step 5: wait for every store process to finish
    int remaining = n_kids;
    int killed    = 0;
    while (remaining > 0) {
        int   status;
        pid_t pid = waitpid(-1, &status, 0);   // sleep until ANY child exits
        if (pid < 0) {
            if (errno == EINTR && got_sigint && !killed) {
                log_event("MAIN", "Ctrl-C received: stopping all stores");
                for (int i = 0; i < n_kids; i++) kill(kids[i], SIGTERM);
                killed = 1;
                continue;           // go back and reap them, so no zombies
            }
            if (errno == EINTR) continue;
            break;                  // ECHILD: no children left
        }
        remaining--;
        if (WIFEXITED(status))
            log_event("MAIN", "store process %d finished (exit code %d)",
                      (int)pid, WEXITSTATUS(status));
        else
            log_event("MAIN", "store process %d was stopped by a signal", (int)pid);
    }
    double runtime = now_sec() - t_start;

    // ---- Step 6: shut down in a SAFE order ----
    //  a) resource manager first, so any worker stuck waiting for a forklift
    //     wakes up (matters after Ctrl-C or a deadlock with mode "none");
    //  b) then the workers (waits for each thread to exit);
    //  c) then the network;
    //  d) then flush the cache so every change reaches the disk.
    rm_stop();
    workers_stop();
    server_stop();
    cache_flush();

    // ---- reports: one folder per run ----
    //  reports/run_2026-11-30_183015_FCFS_LRU_avoid/
    //      summary.txt   the same summary printed on screen
    //      orders.csv    one row per order, for charts
    char label[64], dir[256], report_path[512], orders_path[512];
    snprintf(label, sizeof(label), "%s_%s_%s", sched_name(g_config.sched),
             cache_name(g_config.cache), dl_name(g_config.deadlock));
    if (make_run_dir(dir, sizeof(dir), label) != 0)
        snprintf(dir, sizeof(dir), "reports");      // fallback: still save it
    snprintf(report_path, sizeof(report_path), "%s/summary.txt", dir);
    snprintf(orders_path, sizeof(orders_path), "%s/orders.csv",  dir);

    FILE *rep = fopen(report_path, "w");
    FILE *outs[2] = { stdout, rep };
    for (int k = 0; k < 2; k++) {
        FILE *out = outs[k];
        if (!out) continue;
        fprintf(out, "\n================ RUN SUMMARY ================\n");
        fprintf(out, "Scheduling : %s%s\n", sched_name(g_config.sched),
                g_config.sched == SP_RR ? " (quantum shown below)" : "");
        if (g_config.sched == SP_RR) fprintf(out, "Quantum    : %d units\n", g_config.quantum);
        fprintf(out, "Cache      : %s with %d frames\n", cache_name(g_config.cache), g_config.frames);
        fprintf(out, "Deadlock   : %s  (forklifts=%d, docks=%d, bins=%d)\n", dl_name(g_config.deadlock),
                g_config.total_forklifts, g_config.total_docks, g_config.total_bins);
        fprintf(out, "Processes  : %d store(s), Threads: %d worker(s)\n", n_kids, g_config.num_workers);
        fprintf(out, "Runtime    : %.2f s%s\n", runtime, got_sigint ? "  (stopped by Ctrl-C)" : "");
        scheduler_report(out, k == 1 ? orders_path : NULL);
        cache_report(out);
        rm_report(out);
        workers_report(out);
        workers_verify_inventory(out, initial, n_items);
        fprintf(out, "=============================================\n");
    }
    if (rep) fclose(rep);
    append_summary_csv(runtime);
    printf("Run folder: %s/  (summary.txt + orders.csv)\n"
           "Summary row added to results/summary.csv\n", dir);

    log_event("MAIN", "run complete in %.2f s", runtime);
    inventory_close();
    log_close();
    free(initial);
    return 0;
}
