#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#include "relay_tcp.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ms(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) == 0 ? (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 : 0;
}

int tc_tcp_split(const char *s, char *host, size_t host_cap, uint16_t *port) {
    const char *colon = s ? strrchr(s, ':') : NULL;
    if (!colon || !host || !port) return -1;
    const char *start = s, *end = colon;
    if (*s == '[') {
        if (colon[-1] != ']') return -1;
        start++;
        end--;
    } else if (strchr(s, ':') != colon) {
        return -1; /* an IPv6 address needs brackets */
    }
    size_t n = end > start ? (size_t)(end - start) : 0u, digits = strlen(colon + 1);
    if (n == 0 || n >= host_cap || digits == 0 || digits > 5u ||
        strspn(colon + 1, "0123456789") != digits) return -1;
    unsigned long p = strtoul(colon + 1, NULL, 10);
    if (p < 1ul || p > 65535ul) return -1;
    memcpy(host, start, n);
    host[n] = '\0';
    *port = (uint16_t)p;
    return 0;
}

static int setup(int fd) {
    int fl = fcntl(fd, F_GETFL), dfl = fcntl(fd, F_GETFD);
    return fl < 0 || dfl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ||
           fcntl(fd, F_SETFD, dfl | FD_CLOEXEC) < 0 ? -1 : 0;
}

/* Notice a vanished peer in about 45 seconds, like the relay transport's keepalive. */
static void tune(int fd) {
    int one = 1, idle = 20, every = 5, count = 5;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#if defined(TCP_KEEPIDLE)
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#else
    (void)idle;
#endif
#if defined(TCP_KEEPINTVL) && defined(TCP_KEEPCNT)
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &every, sizeof(every));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#else
    (void)every; (void)count;
#endif
    /* Keepalive stays silent while data is unacknowledged, so bound that too. */
#if defined(TCP_USER_TIMEOUT)
    { unsigned int ms = 45000u; (void)setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, sizeof(ms)); }
#elif defined(TCP_RXT_CONNDROPTIME)
    { int sec = 45; (void)setsockopt(fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &sec, sizeof(sec)); }
#endif
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static int listen_on(int family, const void *addr, uint16_t port) {
    struct sockaddr_storage ss;
    socklen_t len;
    memset(&ss, 0, sizeof(ss));
    if (family == AF_INET6) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
        a->sin6_family = AF_INET6;
        a->sin6_port = htons(port);
        memcpy(&a->sin6_addr, addr, 16u);
        len = sizeof(*a);
    } else {
        struct sockaddr_in *a = (struct sockaddr_in *)&ss;
        a->sin_family = AF_INET;
        a->sin_port = htons(port);
        memcpy(&a->sin_addr, addr, 4u);
        len = sizeof(*a);
    }
    int fd = socket(family, SOCK_STREAM, 0), one = 1, off = 0;
    if (fd < 0) return -1;
    if (family == AF_INET6) (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    if (setup(fd) == 0 && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0 &&
        bind(fd, (const struct sockaddr *)&ss, len) == 0 && listen(fd, 64) == 0) return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int tc_tcp_listen(const char *host, uint16_t port, int *all_out) {
    uint8_t addr[16] = {0};
    int fd = -1, literal = 1;
    *all_out = 0;
    if (inet_pton(AF_INET, host, addr) == 1) fd = listen_on(AF_INET, addr, port);
    else if (inet_pton(AF_INET6, host, addr) == 1) fd = listen_on(AF_INET6, addr, port);
    else literal = 0;
    if (fd >= 0 || (literal && errno != EADDRNOTAVAIL)) return fd;
    if (literal && (addr[0] == 127 || strcmp(host, "::1") == 0)) return fd; /* never widen loopback */
    *all_out = 1;
    memset(addr, 0, sizeof(addr));
    fd = listen_on(AF_INET6, addr, port); /* dual stack */
    if (fd < 0 && errno != EADDRINUSE && errno != EACCES) fd = listen_on(AF_INET, addr, port);
    return fd;
}

int tc_tcp_accept(int lfd, uint8_t source[32]) {
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    int fd = accept(lfd, (struct sockaddr *)&ss, &len);
    if (fd < 0) return -1;
    memset(source, 0, 32u);
    if (ss.ss_family == AF_INET6) {
        const struct in6_addr *a = &((const struct sockaddr_in6 *)&ss)->sin6_addr;
        int v4 = IN6_IS_ADDR_V4MAPPED(a);
        source[0] = v4 ? 4u : 6u;
        if (v4) memcpy(source + 1, a->s6_addr + 12, 4u);
        else memcpy(source + 1, a->s6_addr, 8u);
    } else {
        source[0] = 4u;
        memcpy(source + 1, &((const struct sockaddr_in *)&ss)->sin_addr, 4u);
    }
    if (setup(fd) != 0) { close(fd); return -1; }
    tune(fd);
    return fd;
}

static int connect_until(const struct addrinfo *ai, int64_t deadline, const volatile sig_atomic_t *stop) {
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) return -1;
    if (setup(fd) == 0) {
        tune(fd);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) return fd;
        if (errno == EINPROGRESS || errno == EINTR) {
            while (!*stop) {
                int64_t rem = deadline - now_ms();
                if (rem <= 0) break;
                struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };
                int pr = poll(&p, 1, rem > 200 ? 200 : (int)rem);
                if (pr == 0 || (pr < 0 && errno == EINTR)) continue;
                int err = 0;
                socklen_t len = sizeof(err);
                if (pr > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) return fd;
                break;
            }
        }
    }
    close(fd);
    return -1;
}

int tc_tcp_dial(const char *host, uint16_t port, int timeout_ms, const volatile sig_atomic_t *stop) {
    struct addrinfo hints, *res = NULL;
    char service[6];
    int64_t deadline = now_ms() + timeout_ms;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    (void)snprintf(service, sizeof(service), "%u", (unsigned)port);
    if (getaddrinfo(host, service, &hints, &res) != 0) return -1;
    int left = 0, fd = -1;
    for (const struct addrinfo *ai = res; ai; ai = ai->ai_next) left++;
    /* Split the remaining time so one unreachable address cannot starve the others. */
    for (const struct addrinfo *ai = res; ai && fd < 0 && !*stop; ai = ai->ai_next, left--) {
        int64_t now = now_ms();
        if (now >= deadline) break;
        fd = connect_until(ai, now + (deadline - now) / left, stop);
    }
    freeaddrinfo(res);
    return fd;
}
