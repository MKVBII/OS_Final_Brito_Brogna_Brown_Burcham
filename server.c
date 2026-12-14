/*
 * server.c the warehouse's side of the network
 *
 * WHAT THIS FILE DOES
 *   - server_start(): opens a "listening" socket on a port, then starts a
 *     LISTENER thread that sits and waits for stores to call in.
 *   - For every store that connects, it starts a small READER thread that
 *     receives that store's orders, checks they make sense, stamps the
 *     arrival time, and drops them into the order line (Part 2's queue).
 *   - send_reply(): workers call this to tell a store "your order is done".
 *
 * THE "CONNECTION TABLE"
 *   We keep a small table of open connections (conns[]). An Order remembers
 *   which slot it came from (order->conn_id), so a worker knows which store
 *   to answer. Each slot has its OWN lock, so two workers finishing orders
 *   for the same store can't write on top of each other on that socket.
 *
 * OS CONCEPTS: IPC (sockets / message passing) + threads.
 **/
#include "common.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define MAX_CONNS 32

typedef struct {
    int             fd;          // the socket for this store
    int             store_id;    // learned from the first order
    int             open;        // 1 while the connection is alive
    pthread_mutex_t send_lock;   // one writer at a time on this socket
} Conn;

static Conn            conns[MAX_CONNS];
static int             n_conns    = 0;
static pthread_mutex_t conns_lock = PTHREAD_MUTEX_INITIALIZER;

static int        listen_fd = -1;
static volatile int stopping = 0;
static pthread_t  listener_thread;

/*
 * validate_order: refuse anything that would crash or confuse the system.
 * Example: an item id that's not in the inventory, or an order that needs
 * 3 forklifts when the warehouse only owns 2 (it could NEVER be filled, and
 * would wait forever).
 */
static int validate_order(const Order *o)
{
    if (o->n_items < 1 || o->n_items > MAX_ITEMS_PER_ORDER) return 0;
    for (int i = 0; i < o->n_items; i++) {
        if (o->item_ids[i] < 0 || o->item_ids[i] >= inventory_num_items()) return 0;
        if (o->quantities[i] <= 0 || o->quantities[i] > 1000) return 0;
    }
    if (o->forklifts_needed < 0 || o->forklifts_needed > g_config.total_forklifts) return 0;
    if (o->docks_needed     < 0 || o->docks_needed     > g_config.total_docks)     return 0;
    if (o->bins_needed      < 0 || o->bins_needed      > g_config.total_bins)      return 0;
    if (o->priority != STANDARD && o->priority != EXPRESS) return 0;
    return 1;
}

// Send a simple reply (ACK / DONE / REJECT) back to the store.
static void reply_on_conn(int conn_id, MsgType type, const Order *o)
{
    if (conn_id < 0 || conn_id >= MAX_CONNS) return;
    Conn *c = &conns[conn_id];

    Message m;
    memset(&m, 0, sizeof(m));
    m.type  = type;
    m.order = *o;

    pthread_mutex_lock(&c->send_lock);        // one sender at a time
    if (c->open) send_msg(c->fd, &m);
    pthread_mutex_unlock(&c->send_lock);
}

// Public version that workers call when an order finishes.
void send_reply(const Order *o, MsgType type)
{
    reply_on_conn(o->conn_id, type, o);
}

/*
 * reader_main: ONE of these threads runs per connected store.
 * It loops: receive a message -> handle it -> repeat, until the store says
 * BYE or hangs up.
 */
static void *reader_main(void *arg)
{
    int   conn_id = (int)(long)arg;
    Conn *c       = &conns[conn_id];
    Message m;

    while (!stopping) {
        int rc = recv_msg(c->fd, &m);
        if (rc <= 0) break;                    // store hung up (or error)

        if (m.type == MSG_BYE) {
            log_event("SERVER", "store %d said goodbye", c->store_id);
            break;
        }
        if (m.type != MSG_ORDER) continue;     // ignore anything unexpected

        c->store_id = m.order.store_id;

        if (!validate_order(&m.order)) {
            log_event("SERVER", "REJECTED order %d from store %d (invalid)",
                      m.order.order_id, m.order.store_id);
            reply_on_conn(conn_id, MSG_REJECT, &m.order);
            continue;
        }

        // Make our own copy of the order on the heap. It now belongs to the
        // warehouse until a worker finishes it and frees it.
        Order *o = malloc(sizeof(Order));
        if (!o) break;
        *o = m.order;

        // Fill in the "warehouse half" of the order.
        o->conn_id           = conn_id;
        o->arrival_time      = now_sec();
        o->start_time        = 0.0;
        o->finish_time       = 0.0;
        o->service_time      = 0.0;
        o->units_done        = 0;
        o->units_backordered = 0;
        o->slices            = 0;
        o->rollbacks         = 0;
        o->total_units       = 0;
        for (int i = 0; i < o->n_items; i++) o->total_units += o->quantities[i];

        log_event("SERVER", "received order %d from store %d (%s, %d units, needs %dF+%dD+%dB)",
                  o->order_id, o->store_id,
                  o->priority == EXPRESS ? "EXPRESS" : "standard",
                  o->total_units, o->forklifts_needed, o->docks_needed, o->bins_needed);

        reply_on_conn(conn_id, MSG_ACK, o);    // "got it"

        // Hand off to Part 2's order line. If the line is full, this call
        // waits — that's the "bounded buffer" in action.
        if (queue_push(o) != 0) break;         // we're shutting down
    }

    // Close the connection safely: take the send lock so no worker is in the
    // middle of writing to this socket while we close it.
    pthread_mutex_lock(&c->send_lock);
    c->open = 0;
    close(c->fd);
    pthread_mutex_unlock(&c->send_lock);
    return NULL;
}

/*
 * listener_main: waits for new stores to connect, then gives each one a
 * table slot and its own reader thread.
 */
static void *listener_main(void *arg)
{
    (void)arg;
    while (!stopping) {
        int fd = accept(listen_fd, NULL, NULL);   // blocks until someone calls
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;                                // socket was closed = stop
        }

        pthread_mutex_lock(&conns_lock);
        if (n_conns >= MAX_CONNS) {               // table full: turn them away
            pthread_mutex_unlock(&conns_lock);
            close(fd);
            continue;
        }
        int id = n_conns++;
        conns[id].fd       = fd;
        conns[id].store_id = -1;
        conns[id].open     = 1;
        pthread_mutex_init(&conns[id].send_lock, NULL);
        pthread_mutex_unlock(&conns_lock);

        pthread_t t;
        pthread_create(&t, NULL, reader_main, (void *)(long)id);
        pthread_detach(t);    // "detached" = cleans itself up when it ends
    }
    return NULL;
}

/*
 * server_start: socket() -> bind() to a port -> listen() -> start listener.
 * Returns 0 on success.
 */
int server_start(int port)
{
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return -1; }

    // Lets us restart right away without "Address already in use" errors.
    int yes = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);    // accept calls on any network card
    addr.sin_port        = htons((unsigned short)port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return -1;
    }
    if (listen(listen_fd, 16) < 0) { perror("listen"); return -1; }

    pthread_create(&listener_thread, NULL, listener_main, NULL);
    log_event("SERVER", "listening on port %d", port);
    return 0;
}

// Stop accepting new stores. shutdown() wakes up the blocked accept() call.
void server_stop(void)
{
    stopping = 1;
    if (listen_fd >= 0) {
        shutdown(listen_fd, SHUT_RDWR);
        close(listen_fd);
        listen_fd = -1;
    }
    pthread_join(listener_thread, NULL);
}
