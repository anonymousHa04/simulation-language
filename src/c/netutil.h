/* Small socket/process helpers shared by the V3 servers. */
#ifndef BENCH_NETUTIL_H
#define BENCH_NETUTIL_H

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

/* Default --threads: all logical cores. */
static inline int default_thread_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

/* Raise RLIMIT_NOFILE as far as allowed (needed for >1000 concurrent clients). */
static inline void raise_fd_limit(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
    rlim_t want = rl.rlim_max == RLIM_INFINITY ? 1048576 : rl.rlim_max;
    /* macOS rejects values above kern.maxfilesperproc; step down until accepted */
    for (rlim_t v = want; v > rl.rlim_cur; v /= 2) {
        struct rlimit nr = {v, rl.rlim_max};
        if (setrlimit(RLIMIT_NOFILE, &nr) == 0) return;
    }
}

static inline int set_nonblocking(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* Creates a listening TCP socket on 127.0.0.1:port. Returns the fd or -1. */
static inline int listen_tcp(int port, bool blocking) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 4096) != 0) {
        perror("bind/listen");
        close(fd);
        return -1;
    }
    if (!blocking) set_nonblocking(fd);
    return fd;
}

#endif /* BENCH_NETUTIL_H */
