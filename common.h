/*
 * common.h common utilities shared between classes
 * defines the following:
 *  - data types we pass around (an Order, a Message, an inventory
 *    record, the runtime settings).
 *  - names of functions that one person's code calls in
 *    another person's code.
 **/
#ifndef COMMON_H
#define COMMON_H

#include <stdio.h>
#include <stddef.h>
#include <pthread.h>

/*
 * SIZE LIMITS
 * These are fixed caps so we can use simple arrays instead of more complicated
 * data structures.
 */
#define MAX_ITEMS_PER_ORDER   8
#define MAX_WORKERS           16    // max number of picker threads
#define MAX_STORES            8     // max number of store processes
#define MAX_INVENTORY_ITEMS   1024  // biggest inventory file that's supported
#define RECORDS_PER_PAGE      16    // how many inventory records make one "page"
#define NUM_BINS              64    // number of warehouse shelves each has its own lock
#define QUEUE_CAPACITY        64    // max number of orders that can wait in line at once
#define DEFAULT_PORT          5050
// The kinds of shared equipment orders compete for (Part 4 manages these).
#define NUM_RESOURCE_TYPES    3
#define RES_FORKLIFT          0
#define RES_DOCK              1
#define RES_BIN               2     // staging bins / totes an order is loaded into

// Return codes of request_resources() (Part 4)
#define RM_OK                 0     // got all the gear, go pick
#define RM_ROLLED_BACK       -1     // deadlock victim: gear returned, requeue order
#define RM_SHUTDOWN          -2     // warehouse is shutting down
#define RM_ABORTED           -3     // deadlock victim: order cancelled (reject it)

// How urgent an order is
typedef enum {
    STANDARD = 0,
    EXPRESS = 1 // get boosted under priority scheduling
} Priority;

// The kinds of messages that travel over the network between store and warehouse.
typedef enum {
    MSG_ORDER = 1, // store -> warehouse : "new order"
    MSG_ACK = 2, // warehouse -> store : "order received, it's in line"
    MSG_DONE = 3, // warehouse -> store : "your order is packed & shipped"
    MSG_REJECT = 4, // warehouse -> store : "order is invalid"
    MSG_BYE = 5  // store -> warehouse : "finished, closing up"
} MsgType;

// Which CPU-scheduling rule picks the next order
// (Named SP_ not SCHED_ because Linux already uses SCHED_RR for its own
// kernel scheduler, and the names would clash.)
typedef enum {
    SP_FCFS,
    SP_SJF,
    SP_PRIORITY,
    SP_RR
} SchedPolicy;

// Which page-replacement rule the inventory cache uses (Part 3).
typedef enum {
    CACHE_FIFO,
    CACHE_LRU,
    CACHE_CLOCK
} CachePolicy;

// How we handle deadlock over forklifts and docks (Part 4).
typedef enum {
    DL_NONE,     // do nothing — system CAN freeze (used to SHOW the problem)
    DL_PREVENT,  // always grab resources in the same order (breaks the cycle)
    DL_AVOID,    // Banker's algorithm: only grant if the system stays "safe"
    DL_DETECT    // let it happen, notice it, then recover by rolling back
} DeadlockMode;

// What deadlock recovery does to the victim it picks (Part 4).
typedef enum {
    RECOVER_ROLLBACK, // give back its gear and put the order back in line
    RECOVER_ABORT     // cancel the order (store receives MSG_REJECT)
} RecoveryMode;

/*
 * THE ORDER
 * This is the main "thing" flowing through the system.
 * The top half is filled in by the STORE. The bottom half is filled in by the
 * WAREHOUSE as the order moves through the line, gets worked on, and finishes.
 */
typedef struct {
    // filled in by the store
    int order_id;                          // unique id, e.g. 2007 = store 2, order 7
    int store_id;                          // which store sent it
    int priority;                          // STANDARD or EXPRESS
    int n_items;                           // how many entries in the two arrays below
    int item_ids[MAX_ITEMS_PER_ORDER];     // which products
    int quantities[MAX_ITEMS_PER_ORDER];   // how many of each
    int forklifts_needed;                  // equipment this order needs at once ...
    int docks_needed;                      // ... (Part 4 hands these out)
    int bins_needed;                       // staging bins (optional "bins=N" in workload)
    int dock_first;                        // 1 = this crew grabs a dock before a
                                           // forklift. Mixing both styles is exactly
                                           // what makes deadlock possible.

    // filled in by the warehouse
    int    conn_id;            // which network connection to reply on (Part 1)
    int    total_units;        // sum of all quantities = total "work" in this order
    int    units_done;         // how much work is finished so far
    int    units_backordered;  // units we couldn't ship because stock ran out
    double arrival_time;       // when it entered the line  (seconds since start)
    double start_time;         // when a worker FIRST touched it (for response time)
    double finish_time;        // when it was fully done
    double service_time;       // total time actually being worked on
    int    slices;             // how many turns it got (more than 1 under Round Robin)
    int    rollbacks;          // how many times deadlock recovery made it start over
} Order;

// One network message = a type tag + an order. Fixed size, so it's easy to send.
// (Both ends run on the same kind of machine, so sending the raw struct is fine.)
typedef struct {
    int   type;     // one of MsgType
    Order order;
} Message;

// One product record in the inventory file. Every record is the SAME size,
// so record number N always lives at byte  N * sizeof(InventoryRecord).
typedef struct {
    int  item_id;
    char name[24];
    int  quantity;
    int  bin_id;     // which shelf it sits on
} InventoryRecord;

/*
 * RUN-TIME SETTINGS
 * Filled in from the command line by warehouse.c and readable by everyone.
 */
typedef struct {
    int          num_stores;        // how many store processes to fork
    int          num_workers;       // how many picker threads
    int          port;              // TCP port
    SchedPolicy  sched;             // scheduling rule
    int          quantum;           // Round Robin: units of work per turn
    CachePolicy  cache;             // page replacement rule
    int          frames;            // how many pages fit in the cache
    int          disk_us;           // fake "disk delay" on a cache miss (micro-s)
    int          trace;             // 1 = record every page access to a file
    DeadlockMode deadlock;          // deadlock strategy
    int          total_forklifts;   // how many forklifts the warehouse owns
    int          total_docks;       // how many loading docks
    int          total_bins;        // how many staging bins
    RecoveryMode recovery;          // detect mode: rollback or abort the victim
    int          detect_ms;         // how often the deadlock detector runs
    int          grab_us;           // delay between grabbing each piece of gear
    int          unit_us;           // time to pick ONE unit off a shelf
    int          pack_us;           // time to pack a finished order
    int          packing_stations;  // how many packing stations (a semaphore)
    int          use_bin_locks;     // 0 = turn shelf locks OFF to show a race
    int          quiet;             // 1 = don't echo the log to the screen
    char         workload_dir[256]; // where storeN.txt workload files live
} Config;

extern Config g_config;   // the one real copy lives in warehouse.c

/*
 * STATS STRUCTS — each part fills one in so warehouse.c can write the
 * single summary row in results/summary.csv after every run.
 */
typedef struct {
    int    orders;
    double avg_wait, avg_turnaround, avg_response, max_wait;
    double avg_turnaround_express, avg_turnaround_standard;
    double throughput;        // orders finished per second
} SchedStats;

typedef struct {
    long accesses, hits, misses, evictions, writebacks;
    double hit_rate;
} CacheStats;

typedef struct {
    long deadlocks_detected;  // how many times the detector found a cycle
    long recoveries;          // how many victims rolled back
    long unsafe_denials;      // Banker's: requests delayed because "unsafe"
    long rollbacks;           // victims that gave gear back and were requeued
    long aborts;              // victims whose order was cancelled
    long block_events;        // times a worker had to wait for gear
    double avg_block_ms;      // average length of those waits
} RmStats;

/*
 * FUNCTION CONTRACT
 */

// Part 1 : ipc.c  (shared by warehouse AND store)
double now_sec(void);                          // seconds on a steady clock
int    send_msg(int fd, const Message *m);     // 0 = ok, -1 = error
int    recv_msg(int fd, Message *m);           // 1 = got one, 0 = closed, -1 = err
int    connect_to_warehouse(const char *host, int port);

// Part 1 : fileio.c
void log_init(const char *path, int echo_to_screen);
void log_event(const char *who, const char *fmt, ...)
     __attribute__((format(printf, 2, 3)));
void log_close(void);
int  init_dirs(void);                                    // makes data/ logs/ ...
int  inventory_create(const char *path, int num_items, int initial_qty);
int  inventory_open(const char *path);
int  inventory_num_items(void);
int  inventory_num_pages(void);
int  inventory_read_page(int page_no, InventoryRecord *buf);
int  inventory_write_page(int page_no, const InventoryRecord *buf);
void inventory_close(void);
int  make_run_dir(char *out, size_t n, const char *label); // reports/run_<when>_<label>/

// Part 1 : server.c  (warehouse side of the network)
int  server_start(int port);
void server_stop(void);
void send_reply(const Order *o, MsgType type);

// Part 2 : workers.c
void   workers_start(int n);
void   workers_stop(void);
int    queue_push(Order *o);          // new order arrives (may wait if line full)
void   queue_requeue(Order *o);       // Round Robin: put unfinished order back
Order *queue_pop(int worker_id);      // worker takes next order (NULL = shut down)
void   workers_report(FILE *out);
int    workers_verify_inventory(FILE *out, const int *initial_qty, int n_items);

// Part 3 : scheduler.c
int  pick_next_order(Order **queue, int count);   // returns INDEX of chosen order
void scheduler_record(const Order *o);            // call once when order is done
void scheduler_get_stats(SchedStats *s);
void scheduler_report(FILE *out, const char *orders_csv_path);

// Part 3 : cache.c
void cache_init(void);
int  cache_get_quantity(int item_id);
void cache_set_quantity(int item_id, int qty);
void cache_flush(void);
void cache_get_stats(CacheStats *s);
void cache_report(FILE *out);

// Part 4 : resources.c
void rm_init(void);
int  request_resources(int worker_id, const Order *o); // RM_OK / RM_ROLLED_BACK /
                                                       // RM_SHUTDOWN / RM_ABORTED
void release_resources(int worker_id);
void rm_start_detector(void);
void rm_stop(void);
void rm_get_stats(RmStats *s);
void rm_report(FILE *out);

#endif // COMMON_H
