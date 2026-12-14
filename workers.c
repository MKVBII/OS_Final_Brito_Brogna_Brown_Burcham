/*
 * workers.c: Picker Worker Thread Pool & Synchronization
 *
 * Implements:
 *   1. Bounded-buffer order queue (mutex + condition variables)
 *   2. Picker worker thread pool
 *   3. Per-bin mutexes (toggleable via --no-locks to demonstrate race conditions)
 *   4. Counting semaphore for packing stations
 *   5. Inventory audit to verify zero lost updates
 */
#include "common.h"

#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- Bounded Buffer Order Queue ----
 * New orders may fill QUEUE_CAPACITY slots. MAX_WORKERS extra slots are kept
 * in reserve for orders a worker puts BACK (Round Robin slice or deadlock
 * rollback). Workers are both consumers and producers of this queue: if a
 * requeue had to wait for space, a full queue would leave every worker
 * blocked waiting for another worker to pop (a deadlock found by the Part 4
 * RR + large-workload test). Each worker holds at most one popped order, so
 * the reserve can never run out and requeue never blocks. */
static Order          *order_queue[QUEUE_CAPACITY + MAX_WORKERS];
static int             queue_count   = 0;
static int             queue_stopped = 0;
static pthread_mutex_t queue_lock    = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  not_empty     = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  not_full      = PTHREAD_COND_INITIALIZER;

/* ---- Shelf / Bin Mutexes & Packing Station Semaphore ---- */
static pthread_mutex_t bin_locks[NUM_BINS];
static sem_t           packing_sem;

/* ---- Worker Thread Pool & Metrics ---- */
static pthread_t       worker_threads[MAX_WORKERS];
static int             num_workers_active = 0;

static pthread_mutex_t stats_lock       = PTHREAD_MUTEX_INITIALIZER;
static long            orders_completed = 0;
static long            units_picked     = 0;
static long            units_backord    = 0;

/*
 * Helper: insert an order into the queue array.
 * Returns 0 on success, -1 if queue is shutting down.
 */
static int enqueue_internal(Order *o, int front_priority, int is_requeue)
{
    pthread_mutex_lock(&queue_lock);

    // New orders wait for a free slot; requeued orders use the reserve.
    int limit = is_requeue ? QUEUE_CAPACITY + MAX_WORKERS : QUEUE_CAPACITY;
    while (queue_count >= limit && !queue_stopped) {
        pthread_cond_wait(&not_full, &queue_lock);
    }

    if (queue_stopped) {
        pthread_mutex_unlock(&queue_lock);
        return -1;
    }

    if (front_priority && queue_count > 0) {
        // Shift right to place requeued RR slice at the front
        memmove(&order_queue[1], &order_queue[0], (size_t)queue_count * sizeof(Order *));
        order_queue[0] = o;
    } else {
        order_queue[queue_count] = o;
    }
    queue_count++;

    pthread_cond_signal(&not_empty);
    pthread_mutex_unlock(&queue_lock);
    return 0;
}

int queue_push(Order *o)
{
    return enqueue_internal(o, 0, 0);
}

void queue_requeue(Order *o)
{
    if (enqueue_internal(o, 0, 1) != 0) {
        // If shutting down while requeuing, clean up memory
        free(o);
    }
}

Order *queue_pop(int worker_id)
{
    (void)worker_id;
    pthread_mutex_lock(&queue_lock);

    while (queue_count == 0 && !queue_stopped) {
        pthread_cond_wait(&not_empty, &queue_lock);
    }

    if (queue_count == 0 && queue_stopped) {
        pthread_mutex_unlock(&queue_lock);
        return NULL;
    }

    // Ask Part 3's scheduler which order in the queue goes next
    int idx = pick_next_order(order_queue, queue_count);
    if (idx < 0 || idx >= queue_count) idx = 0;

    Order *chosen = order_queue[idx];

    // Compact the array so there are no gaps
    for (int i = idx; i < queue_count - 1; i++) {
        order_queue[i] = order_queue[i + 1];
    }
    order_queue[--queue_count] = NULL;

    if (queue_count < QUEUE_CAPACITY) pthread_cond_signal(&not_full);
    pthread_mutex_unlock(&queue_lock);
    return chosen;
}

/*
 * Helper: determine how many units of each item to pick during this turn.
 * Respects Round Robin time-slicing (g_config.quantum) if SP_RR is active.
 */
static void execute_pick_slice(int worker_id, Order *o, int unit_budget,
                               int *picked_this_turn, int *backord_this_turn)
{
    char who[20];
    snprintf(who, sizeof(who), "WORKER %d", worker_id);

    // Figure out how many units were already processed in prior RR slices
    int already_processed = o->units_done + o->units_backordered;
    int seen_so_far = 0;
    int budget_left = unit_budget;

    for (int i = 0; i < o->n_items && budget_left > 0; i++) {
        int item_id  = o->item_ids[i];
        int item_qty = o->quantities[i];

        // Skip items already completed in earlier Round Robin turns
        if (seen_so_far + item_qty <= already_processed) {
            seen_so_far += item_qty;
            continue;
        }

        // Calculate remaining units needed for this specific line item
        int offset_in_item = (already_processed > seen_so_far)
                             ? (already_processed - seen_so_far) : 0;
        int need = item_qty - offset_in_item;
        if (need > budget_left) need = budget_left;

        int bin = item_id % NUM_BINS;

        // ---- CRITICAL SECTION: BIN ACCESS ----
        if (g_config.use_bin_locks) {
            pthread_mutex_lock(&bin_locks[bin]);
        }

        int stock = cache_get_quantity(item_id);
        int take  = (stock >= need) ? need : (stock > 0 ? stock : 0);
        int short_qty = need - take;

        // Simulate physical picking time while holding the bin lock
        // (Makes race conditions visible when --no-locks is passed!)
        if (take > 0 && g_config.unit_us > 0) {
            usleep((useconds_t)(take * g_config.unit_us));
        }

        if (take > 0) {
            cache_set_quantity(item_id, stock - take);
        }

        if (g_config.use_bin_locks) {
            pthread_mutex_unlock(&bin_locks[bin]);
        }
        // ---- END CRITICAL SECTION ----

        o->units_done        += take;
        o->units_backordered += short_qty;
        *picked_this_turn    += take;
        *backord_this_turn   += short_qty;

        budget_left -= need;
        seen_so_far += item_qty;

        if (short_qty > 0) {
            log_event(who, "order %d: item %d bin %d short by %d units",
                      o->order_id, item_id, bin, short_qty);
        }
    }
}

/*
 * Main loop for each picker thread.
 */
static void *worker_main(void *arg)
{
    int  worker_id = (int)(long)arg;
    char who[20];
    snprintf(who, sizeof(who), "WORKER %d", worker_id);

    log_event(who, "started and ready");

    while (1) {
        Order *o = queue_pop(worker_id);
        if (!o) break; // Shutdown signal received

        // Acquire forklifts, bins & docks from Part 4 Resource Manager
        int rm_rc = request_resources(worker_id, o);
        if (rm_rc == RM_SHUTDOWN) {
            // System is shutting down
            free(o);
            break;
        }
        if (rm_rc == RM_ABORTED) {
            // Deadlock recovery cancelled this order; tell the store
            log_event(who, "order %d ABORTED by deadlock recovery", o->order_id);
            send_reply(o, MSG_REJECT);
            free(o);
            continue;
        }
        if (rm_rc == RM_ROLLED_BACK) {
            // Deadlock recovery rolled this order back; put it back in line
            o->rollbacks++;
            log_event(who, "order %d rolled back by deadlock recovery (total=%d)",
                      o->order_id, o->rollbacks);
            queue_requeue(o);
            continue;
        }

        double slice_start = now_sec();
        if (o->slices == 0) {
            o->start_time = slice_start;
        }
        o->slices++;

        // Determine work budget for this turn (all remaining units unless RR)
        int remaining_units = o->total_units - (o->units_done + o->units_backordered);
        int budget = (g_config.sched == SP_RR && remaining_units > g_config.quantum)
                     ? g_config.quantum : remaining_units;

        int picked = 0, backord = 0;
        execute_pick_slice(worker_id, o, budget, &picked, &backord);

        o->service_time += (now_sec() - slice_start);

        // Release forklifts & docks so other orders can use them
        release_resources(worker_id);

        pthread_mutex_lock(&stats_lock);
        units_picked  += picked;
        units_backord += backord;
        pthread_mutex_unlock(&stats_lock);

        // Check if the order still has units left (Round Robin preemption)
        if (o->units_done + o->units_backordered < o->total_units) {
            log_event(who, "order %d slice %d done (%d/%d units), requeuing",
                      o->order_id, o->slices,
                      o->units_done + o->units_backordered, o->total_units);
            queue_requeue(o);
            continue;
        }

        // Order is completely picked -> claim a packing station (counting semaphore)
        sem_wait(&packing_sem);
        if (g_config.pack_us > 0) {
            usleep((useconds_t)g_config.pack_us);
        }
        sem_post(&packing_sem);

        o->finish_time = now_sec();

        pthread_mutex_lock(&stats_lock);
        orders_completed++;
        pthread_mutex_unlock(&stats_lock);

        log_event(who, "completed order %d (picked=%d, backordered=%d, slices=%d)",
                  o->order_id, o->units_done, o->units_backordered, o->slices);

        // Record scheduling metrics (Part 3) and notify store (Part 1)
        scheduler_record(o);
        send_reply(o, MSG_DONE);
        free(o);
    }

    log_event(who, "exiting");
    return NULL;
}

void workers_start(int n)
{
    if (n > MAX_WORKERS) n = MAX_WORKERS;
    num_workers_active = n;

    queue_count      = 0;
    queue_stopped    = 0;
    orders_completed = 0;
    units_picked     = 0;
    units_backord    = 0;

    for (int i = 0; i < NUM_BINS; i++) {
        pthread_mutex_init(&bin_locks[i], NULL);
    }

    int stations = (g_config.packing_stations > 0) ? g_config.packing_stations : 1;
    sem_init(&packing_sem, 0, (unsigned int)stations);

    for (int i = 0; i < n; i++) {
        pthread_create(&worker_threads[i], NULL, worker_main, (void *)(long)i);
    }
    log_event("WORKERS", "started %d picker threads (%d bin mutexes, %d packing stations)",
              n, NUM_BINS, stations);
}

void workers_stop(void)
{
    pthread_mutex_lock(&queue_lock);
    queue_stopped = 1;
    pthread_cond_broadcast(&not_empty);
    pthread_cond_broadcast(&not_full);
    pthread_mutex_unlock(&queue_lock);

    for (int i = 0; i < num_workers_active; i++) {
        pthread_join(worker_threads[i], NULL);
    }

    for (int i = 0; i < NUM_BINS; i++) {
        pthread_mutex_destroy(&bin_locks[i]);
    }
    sem_destroy(&packing_sem);
    log_event("WORKERS", "all picker threads stopped");
}

void workers_report(FILE *out)
{
    pthread_mutex_lock(&stats_lock);
    long done = orders_completed;
    long p    = units_picked;
    long b    = units_backord;
    pthread_mutex_unlock(&stats_lock);

    fprintf(out, "Workers    : %d threads | bin_locks=%s | packing_stations=%d\n",
            num_workers_active,
            g_config.use_bin_locks ? "ON" : "OFF",
            g_config.packing_stations);
    fprintf(out, "Throughput : %ld orders completed, %ld units picked, %ld units backordered\n",
            done, p, b);
}

/*
 * Inventory Audit: called by warehouse.c after cache_flush() at the end of a run.
 * Compares starting stock against current disk stock. If bin locks were disabled
 * (--no-locks), concurrent read-modify-write races will cause lost updates,
 * making (initial - final) != total units_picked!
 */
int workers_verify_inventory(FILE *out, const int *initial_qty, int n_items)
{
    long expected_removed = units_picked;
    long actual_removed   = 0;
    int  negative_items   = 0;

    InventoryRecord page[RECORDS_PER_PAGE];
    for (int p = 0; p < inventory_num_pages(); p++) {
        if (inventory_read_page(p, page) != 0) continue;
        for (int i = 0; i < RECORDS_PER_PAGE; i++) {
            int id = page[i].item_id;
            if (id < 0 || id >= n_items) continue;
            if (page[i].quantity < 0) negative_items++;
            actual_removed += (initial_qty[id] - page[i].quantity);
        }
    }

    int ok = (expected_removed == actual_removed && negative_items == 0);
    fprintf(out, "Inv Audit  : expected_deducted=%ld actual_deducted=%ld negative_items=%d -> %s\n",
            expected_removed, actual_removed, negative_items,
            ok ? "PASS (no race conditions)" : "FAIL (RACE CONDITION DETECTED!)");
    return ok ? 0 : -1;
}