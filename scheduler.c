/*
 * scheduler.c: order selection policies and per-order scheduling metrics.
 * Priority aging adds one effective priority level for each two seconds
 * an order waits, so standard orders cannot starve behind express traffic.
 */
#include "common.h"

#include <pthread.h>
#include <stdlib.h>

#define PRIORITY_AGING_SECONDS 2.0 // seconds of wait = +1 effective priority

typedef struct {
    int order_id;
    int store_id;
    int priority;
    int slices;
    int backordered;
    double arrival;
    double start;
    double finish;
    double service;
    double wait;
    double turnaround;
    double response;
} OrderRow;

static pthread_mutex_t sched_lock = PTHREAD_MUTEX_INITIALIZER;
static SchedStats stats;
static OrderRow *rows;
static size_t row_count;
static size_t row_capacity;
static double first_arrival;
static double last_finish;

static double remaining_work(const Order *o)
{
    double remaining = (double)o->total_units
                     - o->units_done
                     - o->units_backordered;
    return remaining > 0.0 ? remaining : 0.0;
}

static int earlier(const Order *a, const Order *b)
{
    if (a->arrival_time < b->arrival_time) return 1;
    if (a->arrival_time > b->arrival_time) return 0;
    return a->order_id < b->order_id;
}

int pick_next_order(Order **queue, int count)
{
    if (!queue || count <= 0) return -1;

    double now = now_sec();
    int best = 0;

    for (int i = 1; i < count; i++) {
        Order *candidate = queue[i];
        Order *current = queue[best];

        if (!candidate) continue;
        if (!current) {
            best = i;
            continue;
        }

        int choose = 0;

        switch (g_config.sched) {
        case SP_FCFS:
            choose = earlier(candidate, current);
            break;

        case SP_RR:
            /* workers.c requeues unfinished orders at the back. */
            return 0;

        case SP_SJF: {
            double candidate_work = remaining_work(candidate);
            double current_work = remaining_work(current);

            choose = candidate_work < current_work
                  || (candidate_work == current_work
                      && earlier(candidate, current));
            break;
        }

        case SP_PRIORITY: {
            double candidate_age =
                (now - candidate->arrival_time) / PRIORITY_AGING_SECONDS;
            double current_age =
                (now - current->arrival_time) / PRIORITY_AGING_SECONDS;

            if (candidate_age < 0.0) candidate_age = 0.0;
            if (current_age < 0.0) current_age = 0.0;

            double candidate_score = candidate->priority + candidate_age;
            double current_score = current->priority + current_age;

            choose = candidate_score > current_score
                  || (candidate_score == current_score
                      && earlier(candidate, current));
            break;
        }
        }

        if (choose) best = i;
    }

    return best;
}

static void append_row(const OrderRow *row)
{
    if (row_count == row_capacity) {
        size_t new_capacity = row_capacity ? row_capacity * 2 : 32;
        OrderRow *new_rows =
            realloc(rows, new_capacity * sizeof(*new_rows));

        if (!new_rows) return;

        rows = new_rows;
        row_capacity = new_capacity;
    }

    rows[row_count++] = *row;
}

void scheduler_record(const Order *o)
{
    if (!o) return;

    OrderRow row = {
        .order_id = o->order_id,
        .store_id = o->store_id,
        .priority = o->priority,
        .slices = o->slices,
        .backordered = o->units_backordered,
        .arrival = o->arrival_time,
        .start = o->start_time,
        .finish = o->finish_time,
        .service = o->service_time
    };

    row.turnaround = row.finish - row.arrival;
    row.response = row.start - row.arrival;
    row.wait = row.turnaround - row.service;
    if (row.wait < 0.0) row.wait = 0.0;

    pthread_mutex_lock(&sched_lock);

    stats.orders++;
    stats.avg_wait += row.wait;
    stats.avg_turnaround += row.turnaround;
    stats.avg_response += row.response;

    if (row.wait > stats.max_wait) stats.max_wait = row.wait;

    if (row.priority == EXPRESS)
        stats.avg_turnaround_express += row.turnaround;
    else
        stats.avg_turnaround_standard += row.turnaround;

    if (stats.orders == 1 || row.arrival < first_arrival)
        first_arrival = row.arrival;
    if (row.finish > last_finish)
        last_finish = row.finish;

    append_row(&row);
    pthread_mutex_unlock(&sched_lock);
}

void scheduler_get_stats(SchedStats *s)
{
    if (!s) return;

    pthread_mutex_lock(&sched_lock);

    *s = stats;

    int express_count = 0;
    int standard_count = 0;

    for (size_t i = 0; i < row_count; i++) {
        if (rows[i].priority == EXPRESS)
            express_count++;
        else
            standard_count++;
    }

    if (stats.orders > 0) {
        s->avg_wait /= stats.orders;
        s->avg_turnaround /= stats.orders;
        s->avg_response /= stats.orders;

        if (express_count > 0)
            s->avg_turnaround_express /= express_count;
        if (standard_count > 0)
            s->avg_turnaround_standard /= standard_count;

        double elapsed = last_finish - first_arrival;
        s->throughput = elapsed > 0.0 ? stats.orders / elapsed : 0.0;
    }

    pthread_mutex_unlock(&sched_lock);
}

void scheduler_report(FILE *out, const char *orders_csv_path)
{
    if (!out) return;

    SchedStats s;
    scheduler_get_stats(&s);

    fprintf(out, "\nScheduling results: %d orders\n", s.orders);
    fprintf(out, "  Average wait       : %.3f s (%.1f ms)\n",
            s.avg_wait, s.avg_wait * 1000.0);
    fprintf(out, "  Average turnaround : %.3f s (%.1f ms)\n",
            s.avg_turnaround, s.avg_turnaround * 1000.0);
    fprintf(out, "  Average response   : %.3f s (%.1f ms)\n",
            s.avg_response, s.avg_response * 1000.0);
    fprintf(out, "  Maximum wait       : %.3f s (%.1f ms)\n",
            s.max_wait, s.max_wait * 1000.0);
    fprintf(out, "  Turnaround express/standard: %.3f / %.3f s\n",
            s.avg_turnaround_express, s.avg_turnaround_standard);
    fprintf(out, "  Throughput         : %.3f orders/s\n", s.throughput);

    if (!orders_csv_path) return;

    FILE *csv = fopen(orders_csv_path, "w");
    if (!csv) {
        perror("scheduler_report: orders CSV");
        return;
    }

    fprintf(csv,
            "order_id,store_id,priority,arrival_s,start_s,finish_s,"
            "service_s,wait_s,turnaround_s,response_s,slices,"
            "units_backordered\n");

    pthread_mutex_lock(&sched_lock);

    for (size_t i = 0; i < row_count; i++) {
        const OrderRow *r = &rows[i];

        fprintf(csv,
                "%d,%d,%s,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%d\n",
                r->order_id,
                r->store_id,
                r->priority == EXPRESS ? "EXPRESS" : "STANDARD",
                r->arrival,
                r->start,
                r->finish,
                r->service,
                r->wait,
                r->turnaround,
                r->response,
                r->slices,
                r->backordered);
    }

    pthread_mutex_unlock(&sched_lock);
    fclose(csv);
}