/*
 * ipc.c the low-level "send a message / receive a message" code
 *
 * WHAT THIS FILE DOES
 *   Both programs (the warehouse and every store) need to talk over a
 *   network socket. This file holds the small helper functions they share:
 *     - now_sec()               : a clock for measuring time
 *     - send_msg() / recv_msg() : send or receive exactly ONE whole Message
 *     - connect_to_warehouse()  : used by a store to dial the warehouse
 *
 * WHY "SEND ALL" / "RECEIVE ALL" LOOPS?
 *   A socket is like a hose, not a mailbox. If you pour in a 200-byte
 *   message, the other side might get it as 120 bytes, then 80 bytes.
 *   So we keep looping until the FULL message has gone through. Forgetting
 *   this is one of the most common networking bugs.
 *
 * OS CONCEPT: Inter-Process Communication (IPC) using message passing.
 *   The store and warehouse are separate processes with separate memory.
 *   They can't just share variables — they must send messages.
 **/
#include "common.h"

#include <errno.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

/*
 * now_sec: returns the current time in seconds (with decimals).
 * We use CLOCK_MONOTONIC, a clock that only ever moves forward. (The normal
 * wall clock can jump if the computer syncs its time, which would wreck our
 * wait-time measurements.)
 */
double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/*
 * write_all: keep writing until every byte of the buffer has been sent.
 * MSG_NOSIGNAL means "if the other side hung up, just give me an error"
 * instead of the default behavior, which is to KILL our whole program
 * with a SIGPIPE signal.
 */
static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;   // interrupted by a signal; just retry
            return -1;
        }
        p   += n;
        len -= (size_t)n;
    }
    return 0;
}

/*
 * read_all: keep reading until we've received exactly `len` bytes.
 * Returns 1 = success, 0 = the other side closed the connection, -1 = error.
 */
static int read_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n == 0) return 0;               // other side hung up cleanly
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p   += n;
        len -= (size_t)n;
    }
    return 1;
}

// Send one complete Message.
int send_msg(int fd, const Message *m)
{
    return write_all(fd, m, sizeof(*m));
}

// Receive one complete Message.
int recv_msg(int fd, Message *m)
{
    return read_all(fd, m, sizeof(*m));
}

/*
 * connect_to_warehouse: a store calls this to open a connection.
 * We retry a few times, because the store process might start a split second
 * before the warehouse is fully ready to accept calls.
 * Returns the socket (a file descriptor) or -1 on failure.
 */
int connect_to_warehouse(const char *host, int port)
{
    for (int attempt = 0; attempt < 20; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);   // a TCP socket
        if (fd < 0) return -1;

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port   = htons((unsigned short)port);  // htons = "host to network order"
        if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
            close(fd);
            return -1;
        }

        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
            return fd;                       // connected!

        close(fd);
        usleep(100 * 1000);                  // wait 100 ms and try again
    }
    return -1;
}
