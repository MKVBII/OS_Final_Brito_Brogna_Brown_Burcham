/*
 * fileio.c everything that touches the disk
 *
 * WHAT THIS FILE DOES
 *   1. LOGGING      : log_event() writes one timestamped line per event to
 *                     logs/transactions.log. Every thread in the program
 *                     calls this, so it is protected by a lock.
 *   2. FOLDERS      : init_dirs() creates data/, logs/, reports/, results/.
 *   3. INVENTORY    : the product database is a binary file of fixed-size
 *                     records, read and written one "page" at a time.
 *   4. RUN FOLDER   : make_run_dir() creates one folder per run, e.g.
 *                     reports/run_2026-11-30_183015_FCFS_LRU_avoid/
 *                     holding that run's summary.txt and orders.csv.
 *
 * OS CONCEPT: File systems.
 *   - Directories organize our data (mkdir).
 *   - O_APPEND makes every write land at the END of the log, even if two
 *     processes write at the same time — no line ever overwrites another.
 *   - pread()/pwrite() read/write at an exact byte offset WITHOUT moving a
 *     shared "file cursor". That makes them safe to call from many threads.
 *   - Fixed-size records = "random access": record N is always at a known
 *     spot, just like a page number in a book.
 **/
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

/*
 * 1. LOGGING
 */

static FILE           *log_fp   = NULL;
static int             log_echo = 0;      // also print to the screen?
static double          log_t0   = 0.0;    // time the log started (for offsets)
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

// Open (or create) the log file. Every line will show seconds since this call.
void log_init(const char *path, int echo_to_screen)
{
    log_t0   = now_sec();
    log_echo = echo_to_screen;

    // O_APPEND: the OS always adds to the end. O_CREAT: make it if missing.
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) { perror("log_init: open"); return; }

    log_fp = fdopen(fd, "a");
    // "Line buffered": each full line is handed to the OS in one go, so lines
    // from different processes never get chopped together mid-line.
    setvbuf(log_fp, NULL, _IOLBF, 0);
}

/*
 * log_event: write  [  1.234s] [WHO       ] message  to the log.
 * Example call:  log_event("WORKER 2", "picked order %d", o->order_id);
 *
 * WHY THE LOCK? Many worker threads log at the same time. Without the lock,
 * two threads' text could get mixed together on the same line.
 */
void log_event(const char *who, const char *fmt, ...)
{
    char msg[512];

    // Build the message text FIRST, outside the lock, so we hold the lock
    // for as short a time as possible.
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    double t = now_sec() - log_t0;

    pthread_mutex_lock(&log_lock);            // only one thread at a time
    if (log_fp)
        fprintf(log_fp, "[%8.3fs] [%-10s] %s\n", t, who, msg);
    if (log_echo) {
        printf("[%8.3fs] [%-10s] %s\n", t, who, msg);
        fflush(stdout);
    }
    pthread_mutex_unlock(&log_lock);
}

void log_close(void)
{
    pthread_mutex_lock(&log_lock);
    if (log_fp) { fclose(log_fp); log_fp = NULL; }
    pthread_mutex_unlock(&log_lock);
}

/*
 * 2. FOLDERS
 */

// mkdir, but "it already exists" is not an error.
static int make_dir(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST) return 0;
    perror(path);
    return -1;
}

int init_dirs(void)
{
    int rc = 0;
    rc |= make_dir("data");       // the inventory database
    rc |= make_dir("logs");       // transaction log + one log per store
    rc |= make_dir("reports");    // one sub-folder per run (see below)
    rc |= make_dir("results");    // CSV numbers for charts and comparisons
    return rc;
}

/*
 * make_run_dir: create a brand-new folder for THIS run and put its path in out.
 *
 *   label = the run's settings, e.g. "FCFS_LRU_avoid"
 *   result:  reports/run_2026-11-30_183015_FCFS_LRU_avoid
 *
 * The name starts with the date and time, so listing reports/ shows the runs
 * in the order they happened. Everything one run produces goes inside its
 * folder, so the files for different runs never get mixed together.
 *
 * Two runs with the same settings could finish in the same second (the test
 * scripts run fast). mkdir() FAILS if the folder already exists, and we use
 * that: if the name is taken, we try ..._2, then ..._3, until one is free.
 * Returns 0 on success, -1 if the folder couldn't be made.
 */
int make_run_dir(char *out, size_t n, const char *label)
{
    char stamp[32];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H%M%S", &tmv);

    make_dir("reports");                       // parent must exist first

    for (int attempt = 1; attempt < 100; attempt++) {
        if (attempt == 1) snprintf(out, n, "reports/run_%s_%s", stamp, label);
        else              snprintf(out, n, "reports/run_%s_%s_%d", stamp, label, attempt);

        if (mkdir(out, 0755) == 0) return 0;   // got a fresh folder
        if (errno != EEXIST) break;            // real error (disk full...)
    }
    perror("make_run_dir");
    return -1;
}

/*
 * 3. INVENTORY FILE
 */
/*
 * LAYOUT ON DISK
 *   [record 0][record 1][record 2] ... [record N-1]
 *   Every record is sizeof(InventoryRecord) bytes.
 *
 * PAGES
 *   We group RECORDS_PER_PAGE records into one page:
 *     page 0 = records 0..15, page 1 = records 16..31, and so on.
 *   Part 3's cache never asks for a single record — it asks for a whole page,
 *   just like an operating system loads whole memory pages from disk.
 */

static int inv_fd    = -1;   // the open inventory file
static int inv_items = 0;    // how many records are in it

// Create a brand-new inventory file: item 0..num_items-1, all with the same
// starting quantity. Used by the init_inventory tool to reset before a run.
int inventory_create(const char *path, int num_items, int initial_qty)
{
    if (num_items > MAX_INVENTORY_ITEMS) num_items = MAX_INVENTORY_ITEMS;

    // O_TRUNC: wipe anything that was there before.
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("inventory_create: open"); return -1; }

    for (int i = 0; i < num_items; i++) {
        InventoryRecord r;
        memset(&r, 0, sizeof(r));
        r.item_id  = i;
        snprintf(r.name, sizeof(r.name), "item-%04d", i);
        r.quantity = initial_qty;
        r.bin_id   = i % NUM_BINS;          // spread items over the shelves
        if (write(fd, &r, sizeof(r)) != (ssize_t)sizeof(r)) {
            perror("inventory_create: write");
            close(fd);
            return -1;
        }
    }
    fsync(fd);       // make sure it's really on disk, not just in OS memory
    close(fd);
    return 0;
}

// Open the inventory for reading and writing; figure out how many records.
int inventory_open(const char *path)
{
    inv_fd = open(path, O_RDWR);
    if (inv_fd < 0) return -1;

    struct stat st;                          // fstat tells us the file's size
    if (fstat(inv_fd, &st) < 0) return -1;
    inv_items = (int)(st.st_size / (off_t)sizeof(InventoryRecord));
    return 0;
}

int inventory_num_items(void) { return inv_items; }

// Number of pages, rounded UP (a partly full last page still counts).
int inventory_num_pages(void)
{
    return (inv_items + RECORDS_PER_PAGE - 1) / RECORDS_PER_PAGE;
}

// Read one whole page into buf (which must hold RECORDS_PER_PAGE records).
// Empty slots at the end of the last page are marked with item_id = -1.
int inventory_read_page(int page_no, InventoryRecord *buf)
{
    int first = page_no * RECORDS_PER_PAGE;            // first record on the page
    int count = inv_items - first;                     // how many really exist
    if (count > RECORDS_PER_PAGE) count = RECORDS_PER_PAGE;
    if (count <= 0) return -1;

    for (int i = 0; i < RECORDS_PER_PAGE; i++) buf[i].item_id = -1;

    off_t   offset = (off_t)first * (off_t)sizeof(InventoryRecord);
    ssize_t want   = (ssize_t)count * (ssize_t)sizeof(InventoryRecord);

    // pread = "read at this exact spot". No shared cursor, so thread-safe.
    if (pread(inv_fd, buf, (size_t)want, offset) != want) return -1;
    return 0;
}

// Write one page back to disk (only the slots that are real records).
int inventory_write_page(int page_no, const InventoryRecord *buf)
{
    int first = page_no * RECORDS_PER_PAGE;
    int count = inv_items - first;
    if (count > RECORDS_PER_PAGE) count = RECORDS_PER_PAGE;
    if (count <= 0) return -1;

    off_t   offset = (off_t)first * (off_t)sizeof(InventoryRecord);
    ssize_t want   = (ssize_t)count * (ssize_t)sizeof(InventoryRecord);
    if (pwrite(inv_fd, buf, (size_t)want, offset) != want) return -1;
    return 0;
}

void inventory_close(void)
{
    if (inv_fd >= 0) { fsync(inv_fd); close(inv_fd); inv_fd = -1; }
}
