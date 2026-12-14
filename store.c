/*
 * store.c one STORE (a separate process, started by the warehouse)
 *
 * HOW IT GETS STARTED
 *   The warehouse does fork() + exec("./store", id, workload_file, port).
 *   You can also run one by hand for testing:
 *       ./store 1 workloads/store1.txt 5050
 *
 * WHAT IT DOES
 *   1. Connects to the warehouse over TCP.
 *   2. Reads its workload file line by line. Each line is one order.
 *   3. Waits the line's delay (to simulate orders trickling in over time),
 *      then sends the order.
 *   4. After sending everything, waits until EVERY order has come back as
 *      DONE (or REJECTED). That's important: the warehouse knows the whole
 *      run is over when all store processes have exited.
 *   5. Says BYE, closes the connection, prints a short summary, exits.
 *
 * WORKLOAD FILE FORMAT (one order per line, '#' lines are comments)
 *   <delay_ms> <E|S> <forklifts> <docks> <dock_first> [bins=N] <item>:<qty> [<item>:<qty> ...]
 *   Example:  15 E 1 1 0 3:4 17:2
 *     = wait 15 ms, then send an EXPRESS order needing 1 forklift + 1 dock,
 *       grabbing the forklift first, for 4 of item 3 and 2 of item 17.
 *
 * OS CONCEPT: this is a whole separate PROCESS with its own memory. The only
 *   way it can talk to the warehouse is message passing (IPC).
 **/
#include "common.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_ORDERS_PER_STORE 1000

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <store_id> <workload_file> [port]\n", argv[0]);
        return 1;
    }
    int         store_id = atoi(argv[1]);
    const char *wl_path  = argv[2];
    int         port     = (argc > 3) ? atoi(argv[3]) : DEFAULT_PORT;

    // Each store keeps its OWN log file, e.g. logs/store_2.log.
    char log_path[64], who[16];
    snprintf(log_path, sizeof(log_path), "logs/store_%d.log", store_id);
    snprintf(who, sizeof(who), "STORE %d", store_id);
    log_init(log_path, 0);

    FILE *wl = fopen(wl_path, "r");
    if (!wl) { perror(wl_path); return 1; }

    int fd = connect_to_warehouse("127.0.0.1", port);
    if (fd < 0) { fprintf(stderr, "store %d: could not connect\n", store_id); return 1; }
    log_event(who, "connected to warehouse on port %d", port);

    // We remember when each order was SENT, so the store can measure the
    // total time from its own point of view ("how long did my customer wait").
    double sent_at[MAX_ORDERS_PER_STORE];
    int    sent = 0;

    // read and send every order
    char line[1024];
    while (fgets(line, sizeof(line), wl) && sent < MAX_ORDERS_PER_STORE) {
        if (line[0] == '#' || line[0] == '\n') continue;   // skip comments/blank

        Message m;
        memset(&m, 0, sizeof(m));
        m.type = MSG_ORDER;
        Order *o = &m.order;

        // Split the line into words separated by spaces.
        char *save = NULL;
        char *tok  = strtok_r(line, " \t\n", &save);
        if (!tok) continue;
        int delay_ms = atoi(tok);

        tok = strtok_r(NULL, " \t\n", &save); if (!tok) continue;
        o->priority = (tok[0] == 'E' || tok[0] == 'e') ? EXPRESS : STANDARD;
        tok = strtok_r(NULL, " \t\n", &save); if (!tok) continue;
        o->forklifts_needed = atoi(tok);
        tok = strtok_r(NULL, " \t\n", &save); if (!tok) continue;
        o->docks_needed = atoi(tok);
        tok = strtok_r(NULL, " \t\n", &save); if (!tok) continue;
        o->dock_first = atoi(tok);

        // The rest of the words look like  item:qty
        // (optional "bins=N" word = staging bins this order needs, Part 4)
        while ((tok = strtok_r(NULL, " \t\n", &save)) && o->n_items < MAX_ITEMS_PER_ORDER) {
            int item, qty;
            if (sscanf(tok, "bins=%d", &qty) == 1) {
                o->bins_needed = qty;
            } else if (sscanf(tok, "%d:%d", &item, &qty) == 2) {
                o->item_ids[o->n_items]   = item;
                o->quantities[o->n_items] = qty;
                o->n_items++;
            }
        }
        if (o->n_items == 0) continue;

        o->store_id = store_id;
        o->order_id = store_id * 1000 + sent;   // e.g. store 2's 7th order = 2007

        usleep((useconds_t)delay_ms * 1000);    // simulate time between orders

        sent_at[sent] = now_sec();
        if (send_msg(fd, &m) != 0) { log_event(who, "send failed"); break; }
        log_event(who, "sent order %d", o->order_id);
        sent++;
    }
    fclose(wl);

    // wait for every answer
    int    done = 0, rejected = 0;
    double total_wait = 0.0;
    Message r;
    while (done + rejected < sent) {
        if (recv_msg(fd, &r) <= 0) { log_event(who, "warehouse hung up early"); break; }
        int idx = r.order.order_id - store_id * 1000;

        if (r.type == MSG_DONE) {
            done++;
            double t = (idx >= 0 && idx < sent) ? now_sec() - sent_at[idx] : 0.0;
            total_wait += t;
            log_event(who, "order %d DONE after %.1f ms (%d backordered units)",
                      r.order.order_id, t * 1000, r.order.units_backordered);
        } else if (r.type == MSG_REJECT) {
            rejected++;
            log_event(who, "order %d was REJECTED", r.order.order_id);
        }
        // MSG_ACK just means "in line"; nothing to count.
    }

    // say goodbye
    Message bye;
    memset(&bye, 0, sizeof(bye));
    bye.type = MSG_BYE;
    bye.order.store_id = store_id;
    send_msg(fd, &bye);
    close(fd);

    log_event(who, "finished: sent=%d done=%d rejected=%d avg=%.1f ms",
              sent, done, rejected, done ? total_wait / done * 1000 : 0.0);
    log_close();
    return (done + rejected == sent) ? 0 : 2;
}
