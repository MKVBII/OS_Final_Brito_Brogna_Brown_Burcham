/*
 * stubs.c fake versions of parts 2-4, ONLY for testing part 1 on its own
 *
 * warehouse.c and server.c call functions that belong to the other three
 * parts (the order line, the scheduler, the cache, the resource manager).
 * Until those are merged, this file gives them something to call, so part 1
 * can be compiled, run, and tested by itself.
 *
 * What the fakes do:
 *   - the order line is a plain first-come-first-served queue
 *   - ONE fake worker thread takes each order, subtracts its items straight
 *     from the inventory file (no cache), and sends the DONE reply
 *   - scheduling, caching, and deadlock handling do nothing at all
 *
 * That's enough to test every part 1 job end to end: fork/exec of stores,
 * the network round trip, rejected orders, the log, inventory reads and
 * writes, the per-run report folder, and Ctrl-C shutdown.
 *
 * NEVER build this together with workers.c, scheduler.c, cache.c, or
 * resources.c. They define the same function names. Delete this file
 * (or just stop using it) once the real parts are merged.
 **/
#include "common.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * FAKE ORDER LINE (stands in for part 2's queue)
 */
static Order          *line[QUEUE_CAPACITY + MAX_WORKERS];
static int             line_count = 0;
static int             stopping   = 0;
static pthread_mutex_t qlock      = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  not_empty  = PTHREAD_COND_INITIALIZER;
static pthread_t       fake_worker;
static long            completed  = 0;

int queue_push(Order *o)
{
    pthread_mutex_lock(&qlock);
    if (stopping || line_count >= QUEUE_CAPACITY) {   // no waiting in the fake
        pthread_mutex_unlock(&qlock);
        free(o);
        return -1;
    }
    line[line_count++] = o;
    pthread_cond_signal(&not_empty);
    pthread_mutex_unlock(&qlock);
    return 0;
}

void queue_requeue(Order *o) { queue_push(o); }

Order *queue_pop(int worker_id)
{
    (void)worker_id;
    pthread_mutex_lock(&qlock);
    while (line_count == 0 && !stopping)
        pthread_cond_wait(&not_empty, &qlock);
    if (stopping) { pthread_mutex_unlock(&qlock); return NULL; }
    Order *o = line[0];                                   // always the oldest
    memmove(&line[0], &line[1], (size_t)(line_count - 1) * sizeof(Order *));
    line_count--;
    pthread_mutex_unlock(&qlock);
    return o;
}

/*
 * FAKE WORKER (stands in for part 2's worker pool)
 * Subtracts each item straight from the inventory file using part 1's
 * inventory_read_page / inventory_write_page, so those get tested too.
 */
static void *fake_worker_main(void *arg)
{
    (void)arg;
    Order *o;
    while ((o = queue_pop(0)) != NULL) {
        o->start_time = now_sec();
        for (int i = 0; i < o->n_items; i++) {
            InventoryRecord page[RECORDS_PER_PAGE];
            int id = o->item_ids[i];
            inventory_read_page(id / RECORDS_PER_PAGE, page);
            InventoryRecord *r = &page[id % RECORDS_PER_PAGE];
            int ship = r->quantity < o->quantities[i] ? r->quantity : o->quantities[i];
            r->quantity -= ship;
            o->units_backordered += o->quantities[i] - ship;
            inventory_write_page(id / RECORDS_PER_PAGE, page);
        }
        o->units_done   = o->total_units;
        o->finish_time  = now_sec();
        o->service_time = o->finish_time - o->start_time;
        completed++;
        send_reply(o, MSG_DONE);                          // part 1's reply path
        log_event("FAKEWORKER", "order %d DONE", o->order_id);
        free(o);
    }
    return NULL;
}

void workers_start(int n)
{
    (void)n;                                              // always just 1 in the fake
    pthread_create(&fake_worker, NULL, fake_worker_main, NULL);
    log_event("STUBS", "using FAKE parts 2-4 (1 fake worker, no cache/scheduler/deadlock)");
}

void workers_stop(void)
{
    pthread_mutex_lock(&qlock);
    stopping = 1;
    for (int i = 0; i < line_count; i++) free(line[i]);
    line_count = 0;
    pthread_cond_broadcast(&not_empty);
    pthread_mutex_unlock(&qlock);
    pthread_join(fake_worker, NULL);
}

void workers_report(FILE *out)
{
    fprintf(out, "--- (fake) workers ---\nOrders completed      : %ld\n", completed);
}

int workers_verify_inventory(FILE *out, const int *initial, int n)
{
    (void)initial; (void)n;
    fprintf(out, "--- Inventory Check ---\n(skipped: needs the real part 2)\n");
    return 0;
}

/*
 * FAKE SCHEDULER (part 3): always the front of the line, counts orders only
 */
static int recorded = 0;
int  pick_next_order(Order **q, int count) { (void)q; (void)count; return 0; }
void scheduler_record(const Order *o)      { (void)o; recorded++; }
void scheduler_get_stats(SchedStats *s)    { memset(s, 0, sizeof(*s)); s->orders = recorded; }
void scheduler_report(FILE *out, const char *csv)
{
    (void)csv;
    fprintf(out, "--- (fake) scheduling: no stats ---\n");
}

/*
 * FAKE CACHE (part 3): does nothing, the fake worker uses the file directly
 */
void cache_init(void)                 {}
int  cache_get_quantity(int item_id)  { (void)item_id; return 0; }
void cache_set_quantity(int i, int q) { (void)i; (void)q; }
void cache_flush(void)                {}
void cache_get_stats(CacheStats *s)   { memset(s, 0, sizeof(*s)); }
void cache_report(FILE *out)          { fprintf(out, "--- (fake) cache: not used ---\n"); }

/*
 * FAKE RESOURCE MANAGER (part 4): every request is granted instantly
 */
void rm_init(void)                                  {}
int  request_resources(int w, const Order *o)       { (void)w; (void)o; return 0; }
void release_resources(int w)                       { (void)w; }
void rm_start_detector(void)                        {}
void rm_stop(void)                                  {}
void rm_get_stats(RmStats *s)                       { memset(s, 0, sizeof(*s)); }
void rm_report(FILE *out)                           { fprintf(out, "--- (fake) deadlock: not used ---\n"); }
