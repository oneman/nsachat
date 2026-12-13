/* Minimal loopback DERP v2 relay fixture for local relay interoperability tests.
 *
 * usage: derp-fixture cert.pem key.pem
 * Listens on 127.0.0.1 (random port) over TLS, prints "127.0.0.1:<port>", and
 * relays SendPacket frames between connected clients. Test use only.
 *
 * Each connection has one thread that alone touches its SSL object. Other
 * threads hand it frames through an outbound queue and a wakeup pipe, all under
 * one global mutex.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/ssl.h>
#include <sodium.h>

enum {
    FRAME_SERVER_KEY = 0x01,
    FRAME_CLIENT_INFO = 0x02,
    FRAME_SERVER_INFO = 0x03,
    FRAME_SEND_PACKET = 0x04,
    FRAME_RECV_PACKET = 0x05,
    FRAME_PING = 0x12,
    FRAME_PONG = 0x13,
};

#define MAX_CLIENTS 256
#define MAX_FRAME 65536u
#define MAX_HEADER 8192
#define MAX_QUEUE (16u * 1024u * 1024u)

static const unsigned char derp_magic[8] = {0x44, 0x45, 0x52, 0x50, 0xf0, 0x9f, 0x94, 0x91};

typedef struct client {
    int fd;
    int wake[2];
    SSL *ssl;
    int registered;
    unsigned char pub[32];
    unsigned char *out;
    size_t out_len, out_cap;
} client;

static unsigned char srv_pub[32], srv_priv[32];
static SSL_CTX *ctx;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static client *clients[MAX_CLIENTS];

static void put_be32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static uint32_t get_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Caller holds mu. Appends one frame to c's outbound queue and wakes its thread. */
static int enqueue_locked(client *c, unsigned char type, const unsigned char *p1, size_t l1,
                          const unsigned char *p2, size_t l2) {
    size_t need = 5 + l1 + l2;
    if (c->out_len + need > MAX_QUEUE) return -1;
    if (c->out_len + need > c->out_cap) {
        size_t cap = c->out_cap ? c->out_cap : 4096;
        while (cap < c->out_len + need) cap *= 2;
        unsigned char *n = realloc(c->out, cap);
        if (!n) return -1;
        c->out = n;
        c->out_cap = cap;
    }
    unsigned char *w = c->out + c->out_len;
    w[0] = type;
    put_be32(w + 1, (uint32_t)(l1 + l2));
    if (l1) memcpy(w + 5, p1, l1);
    if (l2) memcpy(w + 5 + l1, p2, l2);
    c->out_len += need;
    unsigned char b = 1;
    ssize_t r = write(c->wake[1], &b, 1);
    (void)r;
    return 0;
}

static int enqueue(client *c, unsigned char type, const unsigned char *p1, size_t l1,
                   const unsigned char *p2, size_t l2) {
    pthread_mutex_lock(&mu);
    int r = enqueue_locked(c, type, p1, l1, p2, l2);
    pthread_mutex_unlock(&mu);
    return r;
}

static int wait_fd(int fd, short events) {
    struct pollfd p = {.fd = fd, .events = events};
    return poll(&p, 1, 30000) > 0 ? 0 : -1;
}

/* Writes everything queued for c. Returns -1 on a fatal error. */
static int flush_out(client *c) {
    pthread_mutex_lock(&mu);
    unsigned char *buf = c->out;
    size_t len = c->out_len;
    c->out = NULL;
    c->out_len = c->out_cap = 0;
    pthread_mutex_unlock(&mu);
    size_t off = 0;
    int rc = 0;
    while (off < len) {
        size_t n = len - off > 1u << 30 ? 1u << 30 : len - off;
        int w = SSL_write(c->ssl, buf + off, (int)n);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        int e = SSL_get_error(c->ssl, w);
        if (e == SSL_ERROR_WANT_WRITE && wait_fd(c->fd, POLLOUT) == 0) continue;
        if (e == SSL_ERROR_WANT_READ && wait_fd(c->fd, POLLIN) == 0) continue;
        rc = -1;
        break;
    }
    free(buf);
    return rc;
}

static int find_header_end(const unsigned char *b, size_t n) {
    for (size_t i = 3; i < n; i++)
        if (b[i - 3] == '\r' && b[i - 2] == '\n' && b[i - 1] == '\r' && b[i] == '\n') return (int)(i + 1);
    return -1;
}

/* Checks for "GET /derp" (any method is accepted, as in the Go fixture) and an
 * "Upgrade: derp" header, case-insensitively. */
static int valid_upgrade(char *req) {
    char *line_end = strstr(req, "\r\n");
    if (!line_end) return 0;
    *line_end = '\0';
    char *sp = strchr(req, ' ');
    if (!sp) return 0;
    char *path = sp + 1;
    char *sp2 = strchr(path, ' ');
    if (sp2) *sp2 = '\0';
    if (strcmp(path, "/derp") != 0) return 0;
    for (char *l = line_end + 2; *l; ) {
        char *e = strstr(l, "\r\n");
        if (!e) break;
        *e = '\0';
        if (strncasecmp(l, "Upgrade:", 8) == 0) {
            char *v = l + 8;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = strlen(v);
            while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) v[--vl] = '\0';
            if (strcasecmp(v, "derp") == 0) return 1;
        }
        l = e + 2;
    }
    return 0;
}

static void unregister(client *c) {
    pthread_mutex_lock(&mu);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i] == c) clients[i] = NULL;
    pthread_mutex_unlock(&mu);
}

static int do_register(client *c) {
    pthread_mutex_lock(&mu);
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] && memcmp(clients[i]->pub, c->pub, 32) == 0) clients[i] = NULL;
        if (!clients[i] && slot < 0) slot = i;
    }
    if (slot >= 0) clients[slot] = c;
    pthread_mutex_unlock(&mu);
    return slot >= 0 ? 0 : -1;
}

/* Handles one complete frame. Returns -1 to close the connection. */
static int handle_frame(client *c, unsigned char type, const unsigned char *body, uint32_t len) {
    if (!c->registered) {
        if (type != FRAME_CLIENT_INFO) return -1;
        if (len < 32 + crypto_box_NONCEBYTES + crypto_box_MACBYTES || len > 16384) return -1;
        unsigned char peer[32];
        memcpy(peer, body, 32);
        const unsigned char *nonce = body + 32;
        size_t clen = len - 32 - crypto_box_NONCEBYTES;
        unsigned char *plain = malloc(clen - crypto_box_MACBYTES + 1);
        if (!plain) return -1;
        int ok = crypto_box_open_easy(plain, body + 32 + crypto_box_NONCEBYTES, clen, nonce, peer, srv_priv) == 0;
        free(plain);
        if (!ok) return -1;
        memcpy(c->pub, peer, 32);
        static const char info[] = "{\"version\":2}";
        unsigned char out[crypto_box_NONCEBYTES + sizeof(info) - 1 + crypto_box_MACBYTES];
        randombytes_buf(out, crypto_box_NONCEBYTES);
        if (crypto_box_easy(out + crypto_box_NONCEBYTES, (const unsigned char *)info, sizeof(info) - 1,
                            out, peer, srv_priv) != 0)
            return -1;
        if (enqueue(c, FRAME_SERVER_INFO, out, sizeof(out), NULL, 0) != 0) return -1;
        if (do_register(c) != 0) return -1;
        c->registered = 1;
        return 0;
    }
    if (type == FRAME_SEND_PACKET) {
        if (len < 32) return 0;
        pthread_mutex_lock(&mu);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i] && memcmp(clients[i]->pub, body, 32) == 0) {
                (void)enqueue_locked(clients[i], FRAME_RECV_PACKET, c->pub, 32, body + 32, len - 32);
                break;
            }
        }
        pthread_mutex_unlock(&mu);
    } else if (type == FRAME_PING && len == 8) {
        if (enqueue(c, FRAME_PONG, body, 8, NULL, 0) != 0) return -1;
    }
    return 0;
}

static void *serve(void *arg) {
    client *c = arg;
    unsigned char *in = malloc(MAX_FRAME + 5 + MAX_HEADER);
    size_t in_len = 0;
    struct timeval tv = {.tv_sec = 3};
    if (!in) goto done;
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    c->ssl = SSL_new(ctx);
    if (!c->ssl || SSL_set_fd(c->ssl, c->fd) != 1 || SSL_accept(c->ssl) != 1) goto done;

    /* Read the HTTP upgrade request (blocking, 3 s timeout per read). */
    int hend = -1;
    while (hend < 0) {
        if (in_len >= MAX_HEADER) goto done;
        int r = SSL_read(c->ssl, in + in_len, (int)(MAX_HEADER - in_len));
        if (r <= 0) goto done;
        in_len += (size_t)r;
        hend = find_header_end(in, in_len);
    }
    {
        char req[MAX_HEADER + 1];
        memcpy(req, in, (size_t)hend);
        req[hend] = '\0';
        if (!valid_upgrade(req)) {
            static const char resp[] = "HTTP/1.1 426 Upgrade Required\r\nContent-Length: 17\r\nConnection: close\r\n\r\nupgrade required\n";
            SSL_write(c->ssl, resp, (int)(sizeof(resp) - 1));
            goto done;
        }
    }
    memmove(in, in + hend, in_len - (size_t)hend);
    in_len -= (size_t)hend;
    {
        static const char resp[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: DERP\r\nConnection: Upgrade\r\n\r\n";
        if (SSL_write(c->ssl, resp, (int)(sizeof(resp) - 1)) <= 0) goto done;
    }
    if (enqueue(c, FRAME_SERVER_KEY, derp_magic, sizeof(derp_magic), srv_pub, sizeof(srv_pub)) != 0) goto done;

    tv.tv_sec = 0;
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    fcntl(c->fd, F_SETFL, fcntl(c->fd, F_GETFL) | O_NONBLOCK);

    for (;;) {
        /* Parse every complete frame already buffered. */
        while (in_len >= 5) {
            uint32_t fl = get_be32(in + 1);
            if (fl > MAX_FRAME) goto done;
            if (in_len < 5 + (size_t)fl) break;
            if (handle_frame(c, in[0], in + 5, fl) != 0) goto done;
            memmove(in, in + 5 + fl, in_len - 5 - fl);
            in_len -= 5 + fl;
        }
        if (flush_out(c) != 0) goto done;

        if (SSL_pending(c->ssl) == 0) {
            struct pollfd p[2] = {{.fd = c->fd, .events = POLLIN}, {.fd = c->wake[0], .events = POLLIN}};
            if (poll(p, 2, -1) < 0) {
                if (errno == EINTR) continue;
                goto done;
            }
            if (p[1].revents & POLLIN) {
                unsigned char drain[256];
                while (read(c->wake[0], drain, sizeof(drain)) > 0) {}
            }
            if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        }
        int r = SSL_read(c->ssl, in + in_len, (int)(MAX_FRAME + 5 + MAX_HEADER - in_len));
        if (r > 0) {
            in_len += (size_t)r;
            continue;
        }
        int e = SSL_get_error(c->ssl, r);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) continue;
        goto done;
    }

done:
    unregister(c);
    if (c->ssl) SSL_free(c->ssl);
    close(c->fd);
    close(c->wake[0]);
    close(c->wake[1]);
    free(c->out);
    free(in);
    free(c);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: derp-fixture cert.pem key.pem\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    if (sodium_init() < 0) return 1;
    crypto_box_keypair(srv_pub, srv_priv);

    ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx || SSL_CTX_use_certificate_chain_file(ctx, argv[1]) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, argv[2], SSL_FILETYPE_PEM) != 1) {
        fprintf(stderr, "derp-fixture: cannot load TLS certificate or key\n");
        return 1;
    }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 128) != 0 ||
        getsockname(ls, (struct sockaddr *)&a, &al) != 0) {
        perror("derp-fixture: listen");
        return 1;
    }
    printf("127.0.0.1:%u\n", (unsigned)ntohs(a.sin_port));
    fflush(stdout);

    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            perror("derp-fixture: accept");
            return 1;
        }
        client *c = calloc(1, sizeof(*c));
        if (!c || pipe(c->wake) != 0) {
            free(c);
            close(fd);
            continue;
        }
        c->fd = fd;
        fcntl(c->wake[0], F_SETFL, fcntl(c->wake[0], F_GETFL) | O_NONBLOCK);
        fcntl(c->wake[1], F_SETFL, fcntl(c->wake[1], F_GETFL) | O_NONBLOCK);
        pthread_t t;
        if (pthread_create(&t, NULL, serve, c) != 0) {
            close(fd);
            close(c->wake[0]);
            close(c->wake[1]);
            free(c);
            continue;
        }
        pthread_detach(t);
    }
}
