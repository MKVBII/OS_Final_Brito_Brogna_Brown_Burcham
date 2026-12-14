/*
 * resources.c  Part 4: Resource Manager & Deadlock Management
 *
 * WHAT IT MANAGES
 *   Three kinds of shared warehouse equipment, each with a fixed number of
 *   identical units (multi-instance resources):
 *       RES_FORKLIFT  forklifts           (--forklifts N)
 *       RES_BIN       staging bins/totes  (--bins N)
 *       RES_DOCK      loading docks       (--docks N)
 *   A picker thread (worker) must hold ALL of the gear its order needs before
 *   it starts picking, and gives it all back when the slice is finished.
 *
 * HOW GEAR IS GRABBED  (this is what makes deadlock possible)
 *   Gear is grabbed ONE UNIT AT A TIME with a short delay in between
 *   (--grab-us), so a worker HOLDS some gear while WAITING for more
 *   (hold-and-wait). Crews also grab in different orders:
 *       normal crew      (dock_first = 0):  forklift -> bin -> dock
 *       dock-first crew  (dock_first = 1):  dock -> bin -> forklift
 *   Two crews going in opposite directions can each hold what the other
 *   needs -> circular wait -> DEADLOCK. All four Coffman conditions hold:
 *   mutual exclusion, hold-and-wait, no preemption, circular wait.
 *
 * FOUR MODES  (--deadlock ...)
 *   none     Do nothing. The detector thread still runs, but only REPORTS
 *            the deadlock; the system freezes (used to show the problem).
 *   prevent  Break CIRCULAR WAIT: every crew grabs in the same global order
 *            (forklift -> bin -> dock), ignoring dock_first.
 *   avoid    Banker's algorithm. Each order declares its maximum claim up
 *            front; a unit is granted only if the state afterwards is SAFE.
 *            Otherwise the worker waits ("unsafe denial").
 *   detect   Deadlock allowed. A detector thread wakes every --detect-ms,
 *            runs the multi-instance detection algorithm, builds the
 *            WAIT-FOR GRAPH among stuck workers, prints the cycle, and
 *            RECOVERS by picking the cheapest victim and either
 *              rollback: victim gives back all its gear and the order goes
 *                        back into the queue to try again later, or
 *              abort:    victim's order is cancelled (store gets REJECT).
 *            (--recovery rollback|abort; rollback escalates to abort after
 *             MAX_ROLLBACKS so one order can't starve forever.)
 *
 * SYNCHRONIZATION
 *   One mutex (rm_lock) protects every table below. Waiting workers sleep on
 *   one condition variable (rm_changed) that is broadcast whenever gear is
 *   released, a victim is chosen, or the system shuts down.
 *
 * FILES
 *   logs/deadlock.log  full dump of every deadlock found: allocation table,
 *                      wait-for graph edges, the cycle, and the victim.
 **/
#include "common.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NR            NUM_RESOURCE_TYPES
#define ROLLBACK_BACKOFF_US 20000 // victim pauses 20 ms x (rollbacks+1)
#define MAX_ROLLBACKS 3          // an order rolled back 3 times is aborted next

static const char *res_name[NR]  = { "forklift", "dock", "bin" };
static const char  res_short[NR] = { 'F', 'D', 'B' };

/* Per-worker row of the Banker's / detection tables. One "process" in
 * textbook terms = one picker thread working on one order. */
typedef struct {
    int    active;          // 1 = currently holding/acquiring for an order
    int    order_id;
    int    priority;
    int    rollbacks;       // copied from the order (starvation guard)
    int    units_done;      // work already done (cost of rolling back)
    int    max[NR];         // Banker's: declared maximum claim
    int    alloc[NR];       // units currently held
    int    waiting_for;     // resource type blocked on, -1 = not blocked
    int    victim;          // 0 none, RM_ROLLED_BACK or RM_ABORTED pending
    double blocked_since;
} WorkerRow;

static pthread_mutex_t rm_lock    = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  rm_changed = PTHREAD_COND_INITIALIZER;

static int        total[NR];
static int        available[NR];
static WorkerRow  w[MAX_WORKERS];
static int        shutting_down;
static double     t0;

static RmStats    stats;
static double     total_block_s;   // time workers spent blocked on gear
static long       block_events;

static pthread_t  detector_tid;
static int        detector_running;
static FILE      *dl_log;          // logs/deadlock.log

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static int held_units(const WorkerRow *r)
{
    int s = 0;
    for (int t = 0; t < NR; t++) s += r->alloc[t];
    return s;
}

static const char *mode_name(void)
{
    switch (g_config.deadlock) {
    case DL_NONE:    return "none";
    case DL_PREVENT: return "prevent";
    case DL_AVOID:   return "avoid";
    case DL_DETECT:  return "detect";
    }
    return "?";
}

/* Give every unit a worker holds back to the pool. Caller holds rm_lock. */
static void release_all_locked(int id)
{
    for (int t = 0; t < NR; t++) {
        available[t]  += w[id].alloc[t];
        w[id].alloc[t] = 0;
        w[id].max[t]   = 0;
    }
    w[id].active      = 0;
    w[id].waiting_for = -1;
    w[id].victim      = 0;
    pthread_cond_broadcast(&rm_changed);
}

/* ------------------------------------------------------------------ */
/* Banker's algorithm (avoidance)                                      */
/* ------------------------------------------------------------------ */

/*
 * Safety algorithm (Silberschatz 8.6.3). Pretend every active worker may
 * still ask for its whole remaining need (max - alloc). The state is SAFE if
 * there is some order in which every worker can get its need, finish, and
 * hand its gear back. Caller holds rm_lock.
 */
static int state_is_safe(void)
{
    int work[NR], finish[MAX_WORKERS];
    for (int t = 0; t < NR; t++) work[t] = available[t];
    for (int i = 0; i < MAX_WORKERS; i++) finish[i] = !w[i].active;

    int progress = 1;
    while (progress) {
        progress = 0;
        for (int i = 0; i < MAX_WORKERS; i++) {
            if (finish[i]) continue;
            int fits = 1;
            for (int t = 0; t < NR; t++)
                if (w[i].max[t] - w[i].alloc[t] > work[t]) { fits = 0; break; }
            if (fits) {                      // i can finish -> returns its gear
                for (int t = 0; t < NR; t++) work[t] += w[i].alloc[t];
                finish[i] = 1;
                progress  = 1;
            }
        }
    }
    for (int i = 0; i < MAX_WORKERS; i++)
        if (!finish[i]) return 0;
    return 1;
}

/* Resource-request algorithm for ONE unit: tentatively grant, test safety,
 * undo the tentative grant. Caller holds rm_lock. */
static int bankers_would_be_safe(int id, int t)
{
    available[t]--; w[id].alloc[t]++;
    int safe = state_is_safe();
    available[t]++; w[id].alloc[t]--;
    return safe;
}

/* ------------------------------------------------------------------ */
/* request / release (called by worker threads in workers.c)           */
/* ------------------------------------------------------------------ */

/*
 * Block until ONE unit of resource t can be granted to worker id.
 * Returns RM_OK, or RM_ROLLED_BACK / RM_ABORTED / RM_SHUTDOWN (in which case
 * all of the worker's gear has already been given back).
 */
static int acquire_one(int id, int t)
{
    pthread_mutex_lock(&rm_lock);

    int counted_unsafe = 0, blocked = 0;
    double start = 0.0;

    for (;;) {
        if (shutting_down) {
            release_all_locked(id);
            pthread_mutex_unlock(&rm_lock);
            return RM_SHUTDOWN;
        }
        if (w[id].victim) {                    // chosen by deadlock recovery
            int rc = w[id].victim;
            release_all_locked(id);
            pthread_mutex_unlock(&rm_lock);
            return rc;
        }

        int ok = available[t] > 0;
        if (ok && g_config.deadlock == DL_AVOID && !bankers_would_be_safe(id, t)) {
            ok = 0;
            if (!counted_unsafe) {
                stats.unsafe_denials++;
                counted_unsafe = 1;
                log_event("RESMGR", "Banker's: W%d (order %d) asks for a %s -> "
                          "UNSAFE, must wait", id, w[id].order_id, res_name[t]);
            }
        }
        if (ok) break;

        if (!blocked) {                        // start of a wait
            blocked = 1;
            start   = now_sec();
            w[id].waiting_for   = t;
            w[id].blocked_since = start;
        }
        pthread_cond_wait(&rm_changed, &rm_lock);
    }

    // GRANT
    available[t]--;
    w[id].alloc[t]++;
    w[id].waiting_for = -1;
    if (blocked) {
        total_block_s += now_sec() - start;
        block_events++;
    }
    pthread_mutex_unlock(&rm_lock);
    return RM_OK;
}

int request_resources(int worker_id, const Order *o)
{
    if (worker_id < 0 || worker_id >= MAX_WORKERS || !o) return RM_OK;

    int need[NR] = {0};
    need[RES_FORKLIFT] = o->forklifts_needed;
    need[RES_DOCK]     = o->docks_needed;
    need[RES_BIN]      = o->bins_needed;
    for (int t = 0; t < NR; t++) {             // never ask for more than exists
        if (need[t] < 0) need[t] = 0;
        if (need[t] > total[t]) need[t] = total[t];
    }
    if (need[0] + need[1] + need[2] == 0) return RM_OK;

    // Register this worker's claim (Banker's needs it before any grant).
    pthread_mutex_lock(&rm_lock);
    if (shutting_down) { pthread_mutex_unlock(&rm_lock); return RM_SHUTDOWN; }
    w[worker_id].active      = 1;
    w[worker_id].order_id    = o->order_id;
    w[worker_id].priority    = o->priority;
    w[worker_id].rollbacks   = o->rollbacks;
    w[worker_id].units_done  = o->units_done;
    w[worker_id].waiting_for = -1;
    w[worker_id].victim      = 0;
    for (int t = 0; t < NR; t++) { w[worker_id].max[t] = need[t]; w[worker_id].alloc[t] = 0; }
    pthread_mutex_unlock(&rm_lock);

    // Pick the grab order.
    int seq[NR];
    if (g_config.deadlock != DL_PREVENT && o->dock_first) {
        seq[0] = RES_DOCK; seq[1] = RES_BIN; seq[2] = RES_FORKLIFT;
    } else {
        // Normal crews AND every crew under "prevent": one global ranking.
        seq[0] = RES_FORKLIFT; seq[1] = RES_BIN; seq[2] = RES_DOCK;
    }

    char who[20];
    snprintf(who, sizeof(who), "WORKER %d", worker_id);

    int remaining = need[0] + need[1] + need[2];
    for (int k = 0; k < NR; k++) {
        int t = seq[k];
        for (int u = 0; u < need[t]; u++) {
            int rc = acquire_one(worker_id, t);
            if (rc == RM_ROLLED_BACK) {
                // Back off before the order is requeued. Without this pause
                // the victim's thread re-grabs the gear it just gave back
                // before the stuck workers wake up, and the SAME deadlock
                // forms again (livelock). Longer pause after each rollback.
                usleep((useconds_t)(ROLLBACK_BACKOFF_US * (o->rollbacks + 1)));
            }
            if (rc != RM_OK) return rc;
            remaining--;
            log_event(who, "order %d got %s %d/%d", o->order_id,
                      res_name[t], u + 1, need[t]);
            // Walking to the next piece of gear while holding this one:
            // the hold-and-wait window that lets deadlock happen.
            if (remaining > 0 && g_config.grab_us > 0)
                usleep((useconds_t)g_config.grab_us);
        }
    }
    return RM_OK;
}

void release_resources(int worker_id)
{
    if (worker_id < 0 || worker_id >= MAX_WORKERS) return;
    pthread_mutex_lock(&rm_lock);
    if (w[worker_id].active) release_all_locked(worker_id);
    pthread_mutex_unlock(&rm_lock);
}

/* ------------------------------------------------------------------ */
/* Detection: algorithm + wait-for graph + recovery                    */
/* ------------------------------------------------------------------ */

/*
 * Multi-instance detection algorithm (Silberschatz 8.7.2). Unlike Banker's it
 * only looks at what each worker is asking for RIGHT NOW (one unit if
 * blocked, nothing if running). Any worker that is not stuck is assumed to
 * finish and return its gear. Whoever is left unfinished is deadlocked.
 * Fills dead[] and returns how many. Caller holds rm_lock.
 */
static int find_deadlocked(int dead[MAX_WORKERS])
{
    int work[NR], finish[MAX_WORKERS];
    for (int t = 0; t < NR; t++) work[t] = available[t];
    for (int i = 0; i < MAX_WORKERS; i++)
        finish[i] = !w[i].active || held_units(&w[i]) == 0;

    int progress = 1;
    while (progress) {
        progress = 0;
        for (int i = 0; i < MAX_WORKERS; i++) {
            if (finish[i]) continue;
            int t = w[i].waiting_for;
            // Not blocked, already picked as victim, or request now grantable
            if (t < 0 || w[i].victim || work[t] >= 1) {
                for (int r = 0; r < NR; r++) work[r] += w[i].alloc[r];
                finish[i] = 1;
                progress  = 1;
            }
        }
    }
    int n = 0;
    for (int i = 0; i < MAX_WORKERS; i++) {
        dead[i] = !finish[i];
        n += dead[i];
    }
    return n;
}

/* Wait-for graph edge i -> j : i is blocked on a type that j is holding. */
static int waits_for(int i, int j)
{
    int t = w[i].waiting_for;
    return i != j && t >= 0 && w[j].alloc[t] > 0;
}

/* Depth-first search for a cycle in the wait-for graph restricted to the
 * deadlocked workers. Writes the cycle into path[] and returns its length. */
static int dfs_cycle(int u, const int dead[], int state[], int stack[], int depth,
                     int path[])
{
    state[u] = 1;                    // on the current DFS path
    stack[depth] = u;
    for (int v = 0; v < MAX_WORKERS; v++) {
        if (!dead[v] || !waits_for(u, v)) continue;
        if (state[v] == 1) {         // back edge -> found the cycle
            int k = 0, start = 0;
            while (stack[start] != v) start++;
            for (int s = start; s <= depth; s++) path[k++] = stack[s];
            path[k++] = v;
            return k;
        }
        if (state[v] == 0) {
            int len = dfs_cycle(v, dead, state, stack, depth + 1, path);
            if (len) return len;
        }
    }
    state[u] = 2;                    // fully explored
    return 0;
}

/*
 * Victim selection (cheapest to undo). Lower cost = better victim.
 *   - fewer units of gear held      -> less to give back
 *   - less picking already done     -> less work thrown away
 *   - express orders cost more      -> protect urgent customers
 *   - each previous rollback costs a lot -> the same order is not picked
 *     every time (starvation guard)
 */
static int victim_cost(const WorkerRow *r)
{
    return held_units(r) * 10 + r->units_done
         + (r->priority == EXPRESS ? 15 : 0) + r->rollbacks * 40;
}

/* Print the allocation table / wait-for graph to a stream. */
static void dump_state(FILE *f, const int dead[], const int cycle[], int clen)
{
    fprintf(f, "  Available : F=%d D=%d B=%d   (total F=%d D=%d B=%d)\n",
            available[RES_FORKLIFT], available[RES_DOCK], available[RES_BIN],
            total[RES_FORKLIFT], total[RES_DOCK], total[RES_BIN]);
    fprintf(f, "  Worker  Order  Holds(F,D,B)  Waiting for  Stuck\n");
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (!w[i].active) continue;
        fprintf(f, "  W%-5d  %-5d  %d,%d,%d         %-11s  %s\n", i, w[i].order_id,
                w[i].alloc[RES_FORKLIFT], w[i].alloc[RES_DOCK], w[i].alloc[RES_BIN],
                w[i].waiting_for >= 0 ? res_name[w[i].waiting_for] : "-",
                dead[i] ? "YES" : "no");
    }
    fprintf(f, "  Wait-for edges:");
    for (int i = 0; i < MAX_WORKERS; i++)
        for (int j = 0; j < MAX_WORKERS; j++)
            if (dead[i] && dead[j] && waits_for(i, j))
                fprintf(f, "  W%d->W%d(%c)", i, j, res_short[w[i].waiting_for]);
    fprintf(f, "\n  Cycle     : ");
    for (int k = 0; k < clen; k++) fprintf(f, "%sW%d", k ? " -> " : "", cycle[k]);
    fprintf(f, "\n");
}

static void *detector_main(void *arg)
{
    (void)arg;
    unsigned long last_sig = 0;       // NONE mode: report each deadlock once
    int period_ms = g_config.detect_ms > 0 ? g_config.detect_ms : 250;

    for (;;) {
        // Sleep one period (wakes early if rm_stop broadcasts).
        pthread_mutex_lock(&rm_lock);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += period_ms / 1000;
        ts.tv_nsec += (long)(period_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (!shutting_down) {
            int rc = pthread_cond_timedwait(&rm_changed, &rm_lock, &ts);
            if (rc == ETIMEDOUT) break;
        }
        if (shutting_down) { pthread_mutex_unlock(&rm_lock); break; }

        int dead[MAX_WORKERS];
        int n_dead = find_deadlocked(dead);
        if (n_dead == 0) { last_sig = 0; pthread_mutex_unlock(&rm_lock); continue; }

        unsigned long sig = 0;
        for (int i = 0; i < MAX_WORKERS; i++) if (dead[i]) sig |= 1UL << i;
        if (g_config.deadlock == DL_NONE && sig == last_sig) {
            pthread_mutex_unlock(&rm_lock);   // already reported this freeze
            continue;
        }
        last_sig = sig;
        stats.deadlocks_detected++;

        // Build the wait-for graph and find the cycle to show.
        int state[MAX_WORKERS] = {0}, stack[MAX_WORKERS + 1], cycle[MAX_WORKERS + 1];
        int clen = 0;
        for (int i = 0; i < MAX_WORKERS && !clen; i++)
            if (dead[i] && state[i] == 0)
                clen = dfs_cycle(i, dead, state, stack, 0, cycle);

        double t_rel = now_sec() - t0;
        fprintf(stderr, "\n*** DEADLOCK #%ld DETECTED at t=%.2fs: %d workers stuck in a "
                "circular wait ***\n", stats.deadlocks_detected, t_rel, n_dead);
        dump_state(stderr, dead, cycle, clen);
        if (dl_log) {
            fprintf(dl_log, "=== DEADLOCK #%ld at t=%.3fs (mode=%s) ===\n",
                    stats.deadlocks_detected, t_rel, mode_name());
            dump_state(dl_log, dead, cycle, clen);
        }
        log_event("RESMGR", "DEADLOCK #%ld detected: %d workers in a circular wait",
                  stats.deadlocks_detected, n_dead);

        if (g_config.deadlock == DL_NONE) {
            fprintf(stderr, "  Mode 'none': no recovery. The warehouse is FROZEN "
                    "(press Ctrl-C to stop).\n\n");
            if (dl_log) { fprintf(dl_log, "  No recovery (mode none)\n\n"); fflush(dl_log); }
            pthread_mutex_unlock(&rm_lock);
            continue;
        }

        // ---- RECOVERY: choose the cheapest victim on the cycle ----
        int victim = -1, best = 0;
        for (int i = 0; i < MAX_WORKERS; i++) {
            if (!dead[i]) continue;
            int c = victim_cost(&w[i]);
            if (victim < 0 || c < best) { victim = i; best = c; }
        }
        int action = (g_config.recovery == RECOVER_ABORT ||
                      w[victim].rollbacks >= MAX_ROLLBACKS)
                     ? RM_ABORTED : RM_ROLLED_BACK;
        w[victim].victim = action;
        stats.recoveries++;
        if (action == RM_ABORTED) stats.aborts++; else stats.rollbacks++;

        const char *act = action == RM_ABORTED ? "ABORT (order cancelled)"
                                               : "ROLLBACK (gear returned, order requeued)";
        fprintf(stderr, "  Recovery  : victim W%d (order %d, cost %d) -> %s\n\n",
                victim, w[victim].order_id, best, act);
        if (dl_log) {
            fprintf(dl_log, "  Victim    : W%d (order %d, cost %d) -> %s\n\n",
                    victim, w[victim].order_id, best, act);
            fflush(dl_log);
        }
        log_event("RESMGR", "recovery: victim W%d order %d -> %s",
                  victim, w[victim].order_id, act);

        pthread_cond_broadcast(&rm_changed);  // wake the victim
        pthread_mutex_unlock(&rm_lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* lifecycle + reporting                                               */
/* ------------------------------------------------------------------ */

void rm_init(void)
{
    pthread_mutex_lock(&rm_lock);
    total[RES_FORKLIFT] = g_config.total_forklifts > 0 ? g_config.total_forklifts : 0;
    total[RES_DOCK]     = g_config.total_docks     > 0 ? g_config.total_docks     : 0;
    total[RES_BIN]      = g_config.total_bins      > 0 ? g_config.total_bins      : 0;
    for (int t = 0; t < NR; t++) available[t] = total[t];
    memset(w, 0, sizeof(w));
    for (int i = 0; i < MAX_WORKERS; i++) w[i].waiting_for = -1;
    memset(&stats, 0, sizeof(stats));
    total_block_s = 0.0;
    block_events  = 0;
    shutting_down = 0;
    t0 = now_sec();
    pthread_mutex_unlock(&rm_lock);

    dl_log = fopen("logs/deadlock.log", "a");
    if (dl_log) {
        fprintf(dl_log, "##### run start: mode=%s forklifts=%d docks=%d bins=%d "
                "recovery=%s #####\n", mode_name(), total[RES_FORKLIFT],
                total[RES_DOCK], total[RES_BIN],
                g_config.recovery == RECOVER_ABORT ? "abort" : "rollback");
        fflush(dl_log);
    }
    log_event("RESMGR", "resource manager ready: mode=%s forklifts=%d docks=%d bins=%d",
              mode_name(), total[RES_FORKLIFT], total[RES_DOCK], total[RES_BIN]);
}

void rm_start_detector(void)
{
    if (detector_running) return;
    if (pthread_create(&detector_tid, NULL, detector_main, NULL) == 0) {
        detector_running = 1;
        log_event("RESMGR", "deadlock detector thread started (every %d ms, %s)",
                  g_config.detect_ms,
                  g_config.deadlock == DL_NONE ? "report only" : "detect + recover");
    }
}

void rm_stop(void)
{
    pthread_mutex_lock(&rm_lock);
    shutting_down = 1;
    pthread_cond_broadcast(&rm_changed);   // wake every waiting worker
    pthread_mutex_unlock(&rm_lock);

    if (detector_running) {
        pthread_join(detector_tid, NULL);
        detector_running = 0;
    }
    if (dl_log) { fclose(dl_log); dl_log = NULL; }
}

void rm_get_stats(RmStats *s)
{
    if (!s) return;
    pthread_mutex_lock(&rm_lock);
    *s = stats;
    s->avg_block_ms = block_events ? total_block_s / block_events * 1000.0 : 0.0;
    s->block_events = block_events;
    pthread_mutex_unlock(&rm_lock);
}

void rm_report(FILE *out)
{
    if (!out) return;
    RmStats s;
    rm_get_stats(&s);
    fprintf(out, "\nDeadlock management: mode=%s  (forklifts=%d, docks=%d, bins=%d)\n",
            mode_name(), total[RES_FORKLIFT], total[RES_DOCK], total[RES_BIN]);
    fprintf(out, "  Deadlocks detected : %ld\n", s.deadlocks_detected);
    fprintf(out, "  Recoveries         : %ld  (rollbacks=%ld, aborts=%ld)\n",
            s.recoveries, s.rollbacks, s.aborts);
    fprintf(out, "  Banker's denials   : %ld  (requests delayed because unsafe)\n",
            s.unsafe_denials);
    fprintf(out, "  Gear waits         : %ld  (avg %.1f ms blocked)\n",
            s.block_events, s.avg_block_ms);
}
