/*
 * cache.c: fixed-frame inventory page cache.
 * Pages are loaded on demand and replaced with FIFO, LRU, or Clock.
 */
#include "common.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int valid;
    int dirty;
    int referenced;
    int page_no;
    unsigned long loaded_at;
    unsigned long last_used;
    InventoryRecord records[RECORDS_PER_PAGE];
} CacheFrame;

static CacheFrame *frames;
static int frame_count;
static int clock_hand;
static unsigned long access_clock;
static CacheStats stats;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *trace_file;

static void trace_access(int item_id, int page_no, const char *op, int hit)
{
    if (!trace_file) return;

    fprintf(trace_file, "%d,%d,%s,%s\n",
            item_id, page_no, op, hit ? "HIT" : "MISS");
    fflush(trace_file);
}

static int find_frame(int page_no)
{
    for (int i = 0; i < frame_count; i++) {
        if (frames[i].valid && frames[i].page_no == page_no)
            return i;
    }
    return -1;
}

static int choose_victim(void)
{
    for (int i = 0; i < frame_count; i++) {
        if (!frames[i].valid)
            return i;
    }

    if (g_config.cache == CACHE_FIFO) {
        int victim = 0;
        for (int i = 1; i < frame_count; i++) {
            if (frames[i].loaded_at < frames[victim].loaded_at)
                victim = i;
        }
        return victim;
    }

    if (g_config.cache == CACHE_LRU) {
        int victim = 0;
        for (int i = 1; i < frame_count; i++) {
            if (frames[i].last_used < frames[victim].last_used)
                victim = i;
        }
        return victim;
    }

    /* Clock replacement: clear reference bits until an unused page appears. */
    for (;;) {
        CacheFrame *frame = &frames[clock_hand];

        if (!frame->referenced) {
            int victim = clock_hand;
            clock_hand = (clock_hand + 1) % frame_count;
            return victim;
        }

        frame->referenced = 0;
        clock_hand = (clock_hand + 1) % frame_count;
    }
}

/* Called with cache_lock held. Returns the frame index or -1 on I/O failure. */
static int load_page(int page_no)
{
    int index = find_frame(page_no);
    if (index >= 0)
        return index;

    stats.misses++;

    int victim = choose_victim();
    CacheFrame *frame = &frames[victim];

    if (frame->valid && frame->dirty) {
        if (inventory_write_page(frame->page_no, frame->records) != 0)
            return -1;
        stats.writebacks++;
        frame->dirty = 0;
    }

    if (g_config.disk_us > 0)
        usleep((useconds_t)g_config.disk_us);

    InventoryRecord incoming[RECORDS_PER_PAGE];
    if (inventory_read_page(page_no, incoming) != 0)
        return -1;

    if (frame->valid)
        stats.evictions++;

    memcpy(frame->records, incoming, sizeof(incoming));
    frame->valid = 1;
    frame->dirty = 0;
    frame->referenced = 1;
    frame->page_no = page_no;
    frame->loaded_at = ++access_clock;
    frame->last_used = access_clock;

    return victim;
}

/* Called with cache_lock held. Returns a frame index or -1 on invalid item/I/O. */
static int access_item(int item_id, const char *op, int *record_index)
{
    if (!frames || item_id < 0 || item_id >= inventory_num_items())
        return -1;

    int page_no = item_id / RECORDS_PER_PAGE;
    *record_index = item_id % RECORDS_PER_PAGE;

    stats.accesses++;

    int index = find_frame(page_no);
    int hit = index >= 0;

    if (hit)
        stats.hits++;
    else
        index = load_page(page_no);

    trace_access(item_id, page_no, op, hit);

    if (index < 0)
        return -1;

    frames[index].referenced = 1;
    frames[index].last_used = ++access_clock;
    return index;
}

void cache_init(void)
{
    pthread_mutex_lock(&cache_lock);

    free(frames);
    frames = NULL;
    frame_count = g_config.frames > 0 ? g_config.frames : 1;
    frames = calloc((size_t)frame_count, sizeof(*frames));
    if (!frames)
        frame_count = 0;

    clock_hand = 0;
    access_clock = 0;
    memset(&stats, 0, sizeof(stats));

    if (trace_file) {
        fclose(trace_file);
        trace_file = NULL;
    }

    if (g_config.trace) {
        trace_file = fopen("data/access_trace.txt", "w");
        if (trace_file)
            fprintf(trace_file, "item_id,page,operation,result\n");
    }

    pthread_mutex_unlock(&cache_lock);
}

int cache_get_quantity(int item_id)
{
    int record_index;
    pthread_mutex_lock(&cache_lock);

    int index = access_item(item_id, "READ", &record_index);
    if (index < 0) {
        pthread_mutex_unlock(&cache_lock);
        return -1;
    }

    int quantity = frames[index].records[record_index].quantity;
    pthread_mutex_unlock(&cache_lock);
    return quantity;
}

void cache_set_quantity(int item_id, int qty)
{
    int record_index;
    pthread_mutex_lock(&cache_lock);

    int index = access_item(item_id, "WRITE", &record_index);
    if (index >= 0) {
        frames[index].records[record_index].quantity = qty;
        frames[index].dirty = 1;
    }

    pthread_mutex_unlock(&cache_lock);
}

void cache_flush(void)
{
    pthread_mutex_lock(&cache_lock);

    for (int i = 0; i < frame_count; i++) {
        CacheFrame *frame = &frames[i];

        if (frame->valid && frame->dirty &&
            inventory_write_page(frame->page_no, frame->records) == 0) {
            stats.writebacks++;
            frame->dirty = 0;
        }
    }

    if (trace_file) {
        fclose(trace_file);
        trace_file = NULL;
    }

    pthread_mutex_unlock(&cache_lock);
}

void cache_get_stats(CacheStats *s)
{
    if (!s) return;

    pthread_mutex_lock(&cache_lock);
    *s = stats;
    s->hit_rate = stats.accesses
        ? (double)stats.hits / (double)stats.accesses
        : 0.0;
    pthread_mutex_unlock(&cache_lock);
}

void cache_report(FILE *out)
{
    if (!out) return;

    CacheStats s;
    cache_get_stats(&s);

    const char *policy =
        g_config.cache == CACHE_FIFO ? "FIFO" :
        g_config.cache == CACHE_LRU ? "LRU" : "CLOCK";

    fprintf(out, "\nInventory page cache\n");
    fprintf(out, "  Policy             : %s\n", policy);
    fprintf(out, "  Frames             : %d\n", frame_count);
    fprintf(out, "  Accesses / hits    : %ld / %ld\n", s.accesses, s.hits);
    fprintf(out, "  Misses / evictions : %ld / %ld\n", s.misses, s.evictions);
    fprintf(out, "  Dirty writebacks   : %ld\n", s.writebacks);
    fprintf(out, "  Hit rate           : %.3f (%.1f%%)\n",
            s.hit_rate, s.hit_rate * 100.0);
}