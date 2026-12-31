#ifndef TC_RELAY_TCP_H
#define TC_RELAY_TCP_H
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
/* Direct TCP transport: carries the same pinned TLS session as the relay, with no third party.
 * All returned sockets are nonblocking and close-on-exec. */

/* Splits "host:port" or "[ipv6]:port". */
int tc_tcp_split(const char *s, char *host, size_t host_cap, uint16_t *port);
/* Listens on host if it is an address of this machine, otherwise on every interface
 * (*all_out = 1), since a public address usually belongs to the router. A loopback address
 * never widens. Returns -1 and sets errno on failure. */
int tc_tcp_listen(const char *host, uint16_t port, int *all_out);
/* Accepts one pending connection, or returns -1 if there is none. source identifies the
 * remote IPv4 address or IPv6 /64 for rate limiting. */
int tc_tcp_accept(int lfd, uint8_t source[32]);
/* Tries every address of host within timeout_ms; gives up early once *stop is set. */
int tc_tcp_dial(const char *host, uint16_t port, int timeout_ms, const volatile sig_atomic_t *stop);
#endif
