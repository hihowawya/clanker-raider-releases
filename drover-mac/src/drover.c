/*
 * libdrover: a macOS port of the ideas in discord-drover
 * (https://github.com/hdrover/discord-drover).
 *
 * Discord is started with DYLD_INSERT_LIBRARIES pointing at this library and
 * with Chromium's --proxy-server switch. The library then:
 *
 *  1. Voice fix: when a new UDP socket's first datagram is 74 bytes long
 *     (Discord's voice "IP discovery" packet), it first sends the optional
 *     drover-packet.bin, then the bytes 0x00 and 0x01, waits 50 ms, and then
 *     lets the real packet go. This is what Drover does on Windows.
 *
 *  2. HTTP proxy auth: Chromium cannot answer a proxy's login challenge in
 *     Discord, so a Proxy-Authorization header is added to the first request
 *     a socket sends to the HTTP proxy.
 *
 *  3. SOCKS5 auth (new on macOS): Chromium's SOCKS5 client has no
 *     username/password support. When the proxy URL has credentials, the
 *     greeting is rewritten to use username/password authentication.
 *
 *  4. HTTP-to-SOCKS5: a client that was told to use an HTTP proxy (through
 *     http_proxy) but is actually talking to the SOCKS5 proxy has its
 *     "CONNECT host:port" turned into a SOCKS5 request, and the SOCKS5 reply
 *     turned back into "HTTP/1.1 200 Connection Established".
 *
 * Configuration comes from the environment (the launcher sets it):
 *   DROVER_PROXY   proxy URL, e.g. socks5://user:pass@127.0.0.1:1080.
 *                  Empty = direct mode (voice fix only). Unset = do nothing.
 *   DROVER_PACKET  optional path of drover-packet.bin, re-read for every new
 *                  voice connection.
 *   DROVER_LOG     optional path of a log file (for troubleshooting).
 *   DROVER_VERBOSE 1 = also log the first packet of every UDP socket.
 *
 * On Linux the same file builds as an LD_PRELOAD library; the test suite uses
 * that to exercise the logic without a Mac.
 */

#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <dlfcn.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define DROVER_VERSION "0.1.0"
#define IO_TIMEOUT_MS 10000
#define MAX_TRACKED_FD 65536
#define DISCOVERY_PACKET_LEN 74
#define MAX_PACKET_FILE 65507

/* ------------------------------------------------------------------------ */
/* Access to the real functions                                              */
/* ------------------------------------------------------------------------ */

#if defined(__APPLE__)

/* Inside the interposing image, calls go to the original functions. */
#define real_socket socket
#define real_close close
#define real_write write
#define real_send send
#define real_sendto sendto
#define real_sendmsg sendmsg
#define real_read read
#define real_recv recv
#define real_recvfrom recvfrom

struct msghdr_x {
    void *msg_name;
    socklen_t msg_namelen;
    struct iovec *msg_iov;
    int msg_iovlen;
    void *msg_control;
    socklen_t msg_controllen;
    int msg_flags;
    size_t msg_datalen;
};
extern ssize_t sendmsg_x(int s, const struct msghdr_x *msgp, unsigned int cnt, int flags);
extern int close_nocancel_sym(int fd) __asm("_close$NOCANCEL");

#define DYLD_INTERPOSE(_replacement, _replacee)                                  \
    __attribute__((used)) static struct {                                        \
        const void *replacement;                                                 \
        const void *replacee;                                                    \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement,                              \
        (const void *)(unsigned long)&_replacee};

#else /* LD_PRELOAD */

static int (*real_socket)(int, int, int);
static int (*real_close)(int);
static ssize_t (*real_write)(int, const void *, size_t);
static ssize_t (*real_send)(int, const void *, size_t, int);
static ssize_t (*real_sendto)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
static ssize_t (*real_sendmsg)(int, const struct msghdr *, int);
static ssize_t (*real_read)(int, void *, size_t);
static ssize_t (*real_recv)(int, void *, size_t, int);
static ssize_t (*real_recvfrom)(int, void *, size_t, int, struct sockaddr *, socklen_t *);
static atomic_int real_resolved;

static void resolve_real(void)
{
    if (atomic_load(&real_resolved))
        return;
    real_socket = dlsym(RTLD_NEXT, "socket");
    real_close = dlsym(RTLD_NEXT, "close");
    real_write = dlsym(RTLD_NEXT, "write");
    real_send = dlsym(RTLD_NEXT, "send");
    real_sendto = dlsym(RTLD_NEXT, "sendto");
    real_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
    real_read = dlsym(RTLD_NEXT, "read");
    real_recv = dlsym(RTLD_NEXT, "recv");
    real_recvfrom = dlsym(RTLD_NEXT, "recvfrom");
    atomic_store(&real_resolved, 1);
}
#endif

/* ------------------------------------------------------------------------ */
/* Configuration                                                             */
/* ------------------------------------------------------------------------ */

enum { PROXY_NONE = 0, PROXY_HTTP = 1, PROXY_SOCKS5 = 2 };

static struct {
    int enabled;
    int kind;
    char host[256];
    int port;
    char user[256];
    char pass[256];
    int has_auth;
    char auth_header[1024]; /* "Proxy-Authorization: Basic ..." */
    char packet_path[1024];
} cfg;

static int log_fd = -1;
static int verbose;
static __thread int in_hook;

static void dlog(const char *fmt, ...)
{
    if (log_fd < 0)
        return;
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "[drover %d] ", (int)getpid());
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2)
        n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    in_hook++;
    (void)!real_write(log_fd, buf, (size_t)n);
    in_hook--;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void pct_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (s[0] == '%' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
            *o++ = (char)(hexval(s[1]) * 16 + hexval(s[2]));
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

static void base64(const unsigned char *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        *out++ = t[in[i] >> 2];
        *out++ = t[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
        *out++ = t[((in[i + 1] & 15) << 2) | (in[i + 2] >> 6)];
        *out++ = t[in[i + 2] & 63];
    }
    if (i < n) {
        *out++ = t[in[i] >> 2];
        if (i + 1 < n) {
            *out++ = t[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
            *out++ = t[(in[i + 1] & 15) << 2];
        } else {
            *out++ = t[(in[i] & 3) << 4];
            *out++ = '=';
        }
        *out++ = '=';
    }
    *out = 0;
}

/* Parses [scheme://][user:pass@]host:port[/]. Returns 0 on success. */
static int parse_proxy(const char *url)
{
    char buf[1024];
    while (*url == ' ' || *url == '\t')
        url++;
    snprintf(buf, sizeof(buf), "%s", url);
    size_t len = strlen(buf);
    while (len && (buf[len - 1] == ' ' || buf[len - 1] == '\t' || buf[len - 1] == '\r' ||
                   buf[len - 1] == '\n' || buf[len - 1] == '/'))
        buf[--len] = 0;

    cfg.kind = PROXY_NONE;
    if (!len)
        return 0;

    char *p = buf;
    char *sep = strstr(p, "://");
    const char *scheme = "http";
    if (sep) {
        *sep = 0;
        scheme = p;
        p = sep + 3;
    }
    if (!strcasecmp(scheme, "http") || !strcasecmp(scheme, "https"))
        cfg.kind = PROXY_HTTP;
    else if (!strcasecmp(scheme, "socks5") || !strcasecmp(scheme, "socks5h") || !strcasecmp(scheme, "socks"))
        cfg.kind = PROXY_SOCKS5;
    else
        return -1;

    char *at = strrchr(p, '@');
    if (at) {
        *at = 0;
        char *colon = strchr(p, ':');
        if (colon) {
            *colon = 0;
            snprintf(cfg.pass, sizeof(cfg.pass), "%s", colon + 1);
        }
        snprintf(cfg.user, sizeof(cfg.user), "%s", p);
        pct_decode(cfg.user);
        pct_decode(cfg.pass);
        p = at + 1;
    }

    char *portstr;
    if (*p == '[') {
        char *end = strchr(p, ']');
        if (!end || end[1] != ':')
            return -1;
        *end = 0;
        snprintf(cfg.host, sizeof(cfg.host), "%s", p + 1);
        portstr = end + 2;
    } else {
        char *colon = strrchr(p, ':');
        if (!colon)
            return -1;
        *colon = 0;
        snprintf(cfg.host, sizeof(cfg.host), "%s", p);
        portstr = colon + 1;
    }
    char *endp;
    long port = strtol(portstr, &endp, 10);
    if (*endp || port < 1 || port > 65535 || !cfg.host[0])
        return -1;
    cfg.port = (int)port;

    cfg.has_auth = cfg.user[0] && cfg.pass[0];
    if (cfg.has_auth) {
        char cred[600], b64[820];
        int n = snprintf(cred, sizeof(cred), "%s:%s", cfg.user, cfg.pass);
        base64((const unsigned char *)cred, (size_t)n, b64);
        snprintf(cfg.auth_header, sizeof(cfg.auth_header), "Proxy-Authorization: Basic %s", b64);
    }
    return 0;
}

__attribute__((constructor)) static void drover_init(void)
{
#if !defined(__APPLE__)
    resolve_real();
#endif
    const char *proxy = getenv("DROVER_PROXY");
    if (!proxy)
        return; /* not started by the Drover launcher */

    const char *logpath = getenv("DROVER_LOG");
    if (logpath && *logpath)
        log_fd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

    if (parse_proxy(proxy) != 0) {
        dlog("could not understand DROVER_PROXY; using direct mode");
        memset(&cfg, 0, sizeof(cfg));
    }
    const char *packet = getenv("DROVER_PACKET");
    if (packet)
        snprintf(cfg.packet_path, sizeof(cfg.packet_path), "%s", packet);

    const char *v = getenv("DROVER_VERBOSE");
    verbose = v && *v && *v != '0';

    cfg.enabled = 1;
#if defined(__APPLE__)
    const char *prog = getprogname();
#else
    const char *prog = program_invocation_short_name;
#endif
    dlog("libdrover %s loaded into \"%s\"; proxy=%s %s:%d auth=%s", DROVER_VERSION, prog,
         cfg.kind == PROXY_HTTP ? "http" : cfg.kind == PROXY_SOCKS5 ? "socks5" : "none", cfg.host, cfg.port,
         cfg.has_auth ? "yes" : "no");
}

/* ------------------------------------------------------------------------ */
/* Per-socket state                                                          */
/* ------------------------------------------------------------------------ */

enum { ST_TCP = 1, ST_UDP = 2, ST_FRESH = 4, ST_PENDING = 8 };
static _Atomic uint8_t fd_state[MAX_TRACKED_FD];

static inline uint8_t fdst(int fd)
{
    if (fd < 0 || fd >= MAX_TRACKED_FD)
        return 0;
    return atomic_load_explicit(&fd_state[fd], memory_order_relaxed);
}

/* True exactly once per socket: on its first send, if it is of the given kind. */
static int take_fresh(int fd, uint8_t kind)
{
    if (!(fdst(fd) & kind))
        return 0;
    return (atomic_fetch_and(&fd_state[fd], (uint8_t)~ST_FRESH) & ST_FRESH) != 0;
}

static int sock_type_is(int fd, int type)
{
    int t = 0;
    socklen_t l = sizeof(t);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &l) == 0 && t == type;
}

static int peer_is_proxy_port(int fd)
{
    struct sockaddr_storage ss;
    socklen_t l = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &l) != 0)
        return 0;
    if (ss.ss_family == AF_INET)
        return ntohs(((struct sockaddr_in *)&ss)->sin_port) == cfg.port;
    if (ss.ss_family == AF_INET6)
        return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port) == cfg.port;
    return 0;
}

/* Replies we owe the application, served from read()/recv(). */
enum { PEND_FAKE, PEND_SOCKS_AUTH_REPLY, PEND_SOCKS_REPLY_TO_HTTP };

struct pending {
    int fd;
    int kind;
    unsigned char data[64];
    size_t len, off;
    struct pending *next;
};

static pthread_mutex_t pend_mu = PTHREAD_MUTEX_INITIALIZER;
static struct pending *pend_head;

static void put_pending(struct pending *p)
{
    pthread_mutex_lock(&pend_mu);
    p->next = pend_head;
    pend_head = p;
    atomic_fetch_or(&fd_state[p->fd], (uint8_t)ST_PENDING);
    pthread_mutex_unlock(&pend_mu);
}

static struct pending *take_pending(int fd)
{
    struct pending *found = NULL;
    pthread_mutex_lock(&pend_mu);
    for (struct pending **pp = &pend_head; *pp; pp = &(*pp)->next) {
        if ((*pp)->fd == fd) {
            found = *pp;
            *pp = found->next;
            break;
        }
    }
    atomic_fetch_and(&fd_state[fd], (uint8_t)~ST_PENDING);
    pthread_mutex_unlock(&pend_mu);
    return found;
}

static void add_pending(int fd, int kind, const void *data, size_t len)
{
    struct pending *p = calloc(1, sizeof(*p));
    if (!p)
        return;
    p->fd = fd;
    p->kind = kind;
    if (data && len <= sizeof(p->data)) {
        memcpy(p->data, data, len);
        p->len = len;
    }
    put_pending(p);
}

static void forget_fd(int fd)
{
    uint8_t st = fdst(fd);
    if (!st)
        return;
    if (st & ST_PENDING)
        free(take_pending(fd));
    atomic_store(&fd_state[fd], 0);
}

/* ------------------------------------------------------------------------ */
/* Blocking helpers for the short handshakes we run ourselves               */
/* ------------------------------------------------------------------------ */

static int wait_fd(int fd, short events, int timeout_ms)
{
    struct pollfd p = {fd, events, 0};
    for (;;) {
        int r = poll(&p, 1, timeout_ms);
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0)
            errno = ETIMEDOUT;
        return r > 0 ? 0 : -1;
    }
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len) {
        ssize_t r = real_send(fd, p, len, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            if ((errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(fd, POLLOUT, IO_TIMEOUT_MS) == 0)
                continue;
            return -1;
        }
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

static int recv_exact(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len) {
        if (wait_fd(fd, POLLIN, IO_TIMEOUT_MS) != 0)
            return -1;
        ssize_t r = real_recv(fd, p, len, 0);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return -1;
        }
        if (r == 0) {
            errno = ECONNRESET;
            return -1;
        }
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

static int is_nonblocking(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    return fl >= 0 && (fl & O_NONBLOCK);
}

static int readable_now(int fd)
{
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, 0) > 0;
}

/* ------------------------------------------------------------------------ */
/* Voice fix                                                                 */
/* ------------------------------------------------------------------------ */

static void udp_first_send(int fd, const struct sockaddr *to, socklen_t tolen, size_t len)
{
    if (!take_fresh(fd, ST_UDP))
        return;
    if (verbose)
        dlog("udp: first packet on fd %d is %zu bytes (voice fix acts on %d)", fd, len, DISCOVERY_PACKET_LEN);
    if (len != DISCOVERY_PACKET_LEN || !sock_type_is(fd, SOCK_DGRAM))
        return;

    if (cfg.packet_path[0]) {
        int pf = open(cfg.packet_path, O_RDONLY | O_CLOEXEC);
        if (pf >= 0) {
            unsigned char *data = malloc(MAX_PACKET_FILE);
            if (data) {
                ssize_t n = real_read(pf, data, MAX_PACKET_FILE);
                if (n > 0)
                    real_sendto(fd, data, (size_t)n, 0, to, tolen);
                free(data);
            }
            real_close(pf);
        }
    }
    unsigned char b = 0;
    real_sendto(fd, &b, 1, 0, to, tolen);
    b = 1;
    real_sendto(fd, &b, 1, 0, to, tolen);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    dlog("voice: sent prelude before first packet on fd %d", fd);
}

static size_t iov_total(const struct iovec *iov, int n)
{
    size_t t = 0;
    for (int i = 0; i < n; i++)
        t += iov[i].iov_len;
    return t;
}

/* ------------------------------------------------------------------------ */
/* Proxy fixes                                                               */
/* ------------------------------------------------------------------------ */

static const char *find_bytes(const char *hay, size_t hlen, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen > hlen)
        return NULL;
    for (size_t i = 0; i + nlen <= hlen; i++)
        if (hay[i] == needle[0] && !memcmp(hay + i, needle, nlen))
            return hay + i;
    return NULL;
}

static int has_header(const char *buf, size_t len, const char *name)
{
    size_t nlen = strlen(name);
    for (size_t i = 0; i + 2 + nlen <= len; i++)
        if (buf[i] == '\r' && buf[i + 1] == '\n' && !strncasecmp(buf + i + 2, name, nlen))
            return 1;
    return 0;
}

/* Adds Proxy-Authorization to a request sent to the HTTP proxy. */
static int http_add_auth(int fd, const char *buf, size_t len, int flags, ssize_t *ret)
{
    const char *eol = find_bytes(buf, len, "\r\n");
    if (!eol)
        return 0;
    size_t line_len = (size_t)(eol - buf);
    int to_proxy = (len >= 8 && !memcmp(buf, "CONNECT ", 8)) || find_bytes(buf, line_len, " http://");
    if (!to_proxy || has_header(buf, len, "Proxy-Authorization:"))
        return 0;

    size_t hlen = strlen(cfg.auth_header);
    char *nb;

    /* Like Drover: overwrite the User-Agent line so the length stays the same. */
    const char *ua = find_bytes(buf, len, "\r\nUser-Agent:");
    const char *ua_end = ua ? find_bytes(ua + 2, len - (size_t)(ua + 2 - buf), "\r\n") : NULL;
    if (ua_end && (size_t)(ua_end - (ua + 2)) >= hlen + 6) {
        size_t start = (size_t)(ua + 2 - buf), ua_len = (size_t)(ua_end - (ua + 2));
        nb = malloc(len);
        if (!nb)
            return 0;
        memcpy(nb, buf, len);
        memcpy(nb + start, cfg.auth_header, hlen);
        size_t fill = ua_len - hlen;
        memcpy(nb + start + hlen, "\r\nX: ", 5);
        memset(nb + start + hlen + 5, 'X', fill - 5);
        *ret = real_send(fd, nb, len, flags | MSG_NOSIGNAL);
        free(nb);
        dlog("http proxy: added credentials (in place) on fd %d", fd);
        return 1;
    }

    /* Otherwise insert the header after the request line and send it all. */
    size_t nlen = len + hlen + 2;
    nb = malloc(nlen);
    if (!nb)
        return 0;
    size_t o = line_len + 2;
    memcpy(nb, buf, o);
    memcpy(nb + o, cfg.auth_header, hlen);
    memcpy(nb + o + hlen, "\r\n", 2);
    memcpy(nb + o + hlen + 2, buf + o, len - o);
    int r = send_all(fd, nb, nlen);
    free(nb);
    *ret = r == 0 ? (ssize_t)len : -1;
    dlog("http proxy: added credentials (inserted) on fd %d", fd);
    return 1;
}

/* Greeting plus optional username/password authentication. */
static int socks_negotiate(int fd)
{
    unsigned char g[3] = {5, 1, (unsigned char)(cfg.has_auth ? 2 : 0)};
    unsigned char r[2];
    if (send_all(fd, g, 3) || recv_exact(fd, r, 2))
        return -1;
    if (r[0] != 5 || r[1] != g[2]) {
        errno = ECONNREFUSED;
        return -1;
    }
    if (!cfg.has_auth)
        return 0;
    unsigned char a[515];
    size_t ul = strlen(cfg.user), pl = strlen(cfg.pass);
    if (ul > 255) ul = 255;
    if (pl > 255) pl = 255;
    a[0] = 1;
    a[1] = (unsigned char)ul;
    memcpy(a + 2, cfg.user, ul);
    a[2 + ul] = (unsigned char)pl;
    memcpy(a + 3 + ul, cfg.pass, pl);
    if (send_all(fd, a, 3 + ul + pl) || recv_exact(fd, r, 2))
        return -1;
    if (r[1] != 0) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

/* "CONNECT host:port HTTP/1.1" sent to what is really a SOCKS5 proxy. */
static int http_to_socks(int fd, const char *buf, size_t len, ssize_t *ret)
{
    char target[300];
    size_t i = 8, n = 0;
    while (i < len && buf[i] != ' ' && buf[i] != '\r' && n < sizeof(target) - 1)
        target[n++] = buf[i++];
    target[n] = 0;

    char host[300];
    char *colon = strrchr(target, ':');
    if (!colon)
        return 0;
    long port = strtol(colon + 1, NULL, 10);
    *colon = 0;
    if (target[0] == '[') {
        size_t hl = strlen(target);
        if (hl < 2 || target[hl - 1] != ']')
            return 0;
        target[hl - 1] = 0;
        snprintf(host, sizeof(host), "%s", target + 1);
    } else {
        snprintf(host, sizeof(host), "%s", target);
    }
    if (port < 1 || port > 65535 || !host[0] || strlen(host) > 255)
        return 0;

    unsigned char req[300];
    size_t rl = 0;
    req[rl++] = 5;
    req[rl++] = 1;
    req[rl++] = 0;
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        req[rl++] = 4;
        memcpy(req + rl, &a6, 16);
        rl += 16;
    } else {
        req[rl++] = 3;
        req[rl++] = (unsigned char)strlen(host);
        memcpy(req + rl, host, strlen(host));
        rl += strlen(host);
    }
    req[rl++] = (unsigned char)(port >> 8);
    req[rl++] = (unsigned char)(port & 255);

    if (socks_negotiate(fd) || send_all(fd, req, rl)) {
        dlog("http->socks5: handshake failed on fd %d (errno %d)", fd, errno);
        *ret = -1;
        errno = ECONNRESET;
        return 1;
    }
    add_pending(fd, PEND_SOCKS_REPLY_TO_HTTP, NULL, 0);
    *ret = (ssize_t)len;
    dlog("http->socks5: CONNECT %s:%ld converted on fd %d", host, port, fd);
    return 1;
}

/* A no-auth SOCKS5 greeting (Chromium's) while the proxy needs credentials. */
static int socks_add_auth(int fd, size_t len, ssize_t *ret)
{
    unsigned char g[3] = {5, 1, 2}, r[2];
    if (send_all(fd, g, 3) || recv_exact(fd, r, 2)) {
        *ret = -1;
        return 1;
    }
    if (r[0] == 5 && r[1] == 2) {
        unsigned char a[515];
        size_t ul = strlen(cfg.user), pl = strlen(cfg.pass);
        if (ul > 255) ul = 255;
        if (pl > 255) pl = 255;
        a[0] = 1;
        a[1] = (unsigned char)ul;
        memcpy(a + 2, cfg.user, ul);
        a[2 + ul] = (unsigned char)pl;
        memcpy(a + 3 + ul, cfg.pass, pl);
        if (send_all(fd, a, 3 + ul + pl)) {
            *ret = -1;
            return 1;
        }
        /* The proxy's 2-byte auth reply is translated when the app reads it. */
        add_pending(fd, PEND_SOCKS_AUTH_REPLY, NULL, 0);
    } else {
        unsigned char refuse[2] = {5, 0xff};
        add_pending(fd, PEND_FAKE, refuse, 2);
    }
    *ret = (ssize_t)len;
    dlog("socks5: added credentials on fd %d", fd);
    return 1;
}

/* Returns 1 when it handled the send (result in *ret), 0 to pass it through. */
static int tcp_first_send(int fd, const void *vbuf, size_t len, int flags, ssize_t *ret)
{
    if (!take_fresh(fd, ST_TCP) || cfg.kind == PROXY_NONE || !len)
        return 0;
    if (!sock_type_is(fd, SOCK_STREAM) || !peer_is_proxy_port(fd))
        return 0;
    const char *buf = vbuf;
    const unsigned char *ub = vbuf;

    if (cfg.kind == PROXY_HTTP && cfg.has_auth)
        return http_add_auth(fd, buf, len, flags, ret);

    if (cfg.kind == PROXY_SOCKS5) {
        if (len >= 8 && !memcmp(buf, "CONNECT ", 8))
            return http_to_socks(fd, buf, len, ret);
        if (cfg.has_auth && ub[0] == 5 && len >= 3 && len == (size_t)ub[1] + 2 && memchr(ub + 2, 0, ub[1]) &&
            !memchr(ub + 2, 2, ub[1]))
            return socks_add_auth(fd, len, ret);
    }
    return 0;
}

/* Serves replies we owe the app. Returns 1 if it handled the read. */
static int pending_read(int fd, void *buf, size_t len, int flags, ssize_t *ret)
{
    if (!(fdst(fd) & ST_PENDING))
        return 0;
    struct pending *p = take_pending(fd);
    if (!p)
        return 0;

    if (p->kind != PEND_FAKE) {
        if (is_nonblocking(fd) && !readable_now(fd)) {
            put_pending(p);
            errno = EAGAIN;
            *ret = -1;
            return 1;
        }
        unsigned char r[4];
        if (p->kind == PEND_SOCKS_AUTH_REPLY) {
            if (recv_exact(fd, r, 2)) {
                free(p);
                *ret = -1;
                return 1;
            }
            p->data[0] = 5;
            p->data[1] = (r[0] == 1 && r[1] == 0) ? 0 : 0xff;
            p->len = 2;
            if (p->data[1])
                dlog("socks5: proxy rejected the username/password (fd %d)", fd);
        } else {
            unsigned char skip[260];
            size_t extra = 0;
            int ok = recv_exact(fd, r, 4) == 0;
            if (ok) {
                if (r[3] == 1)
                    extra = 4 + 2;
                else if (r[3] == 4)
                    extra = 16 + 2;
                else if (r[3] == 3 && recv_exact(fd, skip, 1) == 0)
                    extra = (size_t)skip[0] + 2;
                else
                    ok = 0;
            }
            if (ok && recv_exact(fd, skip, extra) != 0)
                ok = 0;
            if (!ok) {
                free(p);
                *ret = -1;
                return 1;
            }
            const char *msg = (r[0] == 5 && r[1] == 0) ? "HTTP/1.1 200 Connection Established\r\n\r\n"
                                                       : "HTTP/1.1 502 Bad Gateway\r\n\r\n";
            p->len = strlen(msg);
            memcpy(p->data, msg, p->len);
        }
        p->kind = PEND_FAKE;
        p->off = 0;
    }

    size_t n = p->len - p->off;
    if (n > len)
        n = len;
    memcpy(buf, p->data + p->off, n);
    if (!(flags & MSG_PEEK))
        p->off += n;
    if (p->off < p->len)
        put_pending(p);
    else
        free(p);
    *ret = (ssize_t)n;
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Hooks                                                                     */
/* ------------------------------------------------------------------------ */

#if defined(__APPLE__)
#define ENTER() ((void)0)
#else
#define ENTER() resolve_real()
#endif

static int my_socket(int domain, int type, int protocol)
{
    ENTER();
    int fd = real_socket(domain, type, protocol);
    if (fd < 0 || fd >= MAX_TRACKED_FD || !cfg.enabled || in_hook)
        return fd;
    int base = type;
#if defined(SOCK_NONBLOCK)
    base &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
#endif
    uint8_t st = 0;
    if (domain == AF_INET || domain == AF_INET6) {
        if (base == SOCK_STREAM && (protocol == 0 || protocol == IPPROTO_TCP))
            st = ST_TCP | ST_FRESH;
        else if (base == SOCK_DGRAM && (protocol == 0 || protocol == IPPROTO_UDP))
            st = ST_UDP | ST_FRESH;
    }
    int saved = errno;
    in_hook++;
    forget_fd(fd);
    in_hook--;
    errno = saved;
    if (st)
        atomic_store(&fd_state[fd], st);
    return fd;
}

static int my_close(int fd)
{
    ENTER();
    if (fdst(fd) && !in_hook) {
        in_hook++;
        forget_fd(fd);
        in_hook--;
    }
    return real_close(fd);
}

static ssize_t my_write(int fd, const void *buf, size_t len)
{
    ENTER();
    uint8_t st = fdst(fd);
    if (in_hook || !(st & ST_FRESH))
        return real_write(fd, buf, len);
    ssize_t r;
    in_hook++;
    if (st & ST_UDP) {
        udp_first_send(fd, NULL, 0, len);
        r = real_write(fd, buf, len);
    } else if (!tcp_first_send(fd, buf, len, 0, &r)) {
        r = real_write(fd, buf, len);
    }
    in_hook--;
    return r;
}

static ssize_t my_send(int fd, const void *buf, size_t len, int flags)
{
    ENTER();
    uint8_t st = fdst(fd);
    if (in_hook || !(st & ST_FRESH))
        return real_send(fd, buf, len, flags);
    ssize_t r;
    in_hook++;
    if (st & ST_UDP) {
        udp_first_send(fd, NULL, 0, len);
        r = real_send(fd, buf, len, flags);
    } else if (!tcp_first_send(fd, buf, len, flags, &r)) {
        r = real_send(fd, buf, len, flags);
    }
    in_hook--;
    return r;
}

static ssize_t my_sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *to, socklen_t tolen)
{
    ENTER();
    uint8_t st = fdst(fd);
    if (in_hook || !(st & ST_FRESH))
        return real_sendto(fd, buf, len, flags, to, tolen);
    ssize_t r;
    in_hook++;
    if (st & ST_UDP) {
        udp_first_send(fd, to, tolen, len);
        r = real_sendto(fd, buf, len, flags, to, tolen);
    } else if (to || !tcp_first_send(fd, buf, len, flags, &r)) {
        r = real_sendto(fd, buf, len, flags, to, tolen);
    }
    in_hook--;
    return r;
}

static ssize_t my_sendmsg(int fd, const struct msghdr *msg, int flags)
{
    ENTER();
    uint8_t st = fdst(fd);
    if (in_hook || !(st & ST_FRESH) || !msg)
        return real_sendmsg(fd, msg, flags);
    in_hook++;
    if (st & ST_UDP)
        udp_first_send(fd, msg->msg_name, msg->msg_namelen, iov_total(msg->msg_iov, (int)msg->msg_iovlen));
    else
        take_fresh(fd, ST_TCP);
    ssize_t r = real_sendmsg(fd, msg, flags);
    in_hook--;
    return r;
}

static ssize_t my_read(int fd, void *buf, size_t len)
{
    ENTER();
    ssize_t r;
    if (!in_hook && (fdst(fd) & ST_PENDING)) {
        in_hook++;
        int handled = pending_read(fd, buf, len, 0, &r);
        in_hook--;
        if (handled)
            return r;
    }
    return real_read(fd, buf, len);
}

static ssize_t my_recv(int fd, void *buf, size_t len, int flags)
{
    ENTER();
    ssize_t r;
    if (!in_hook && (fdst(fd) & ST_PENDING)) {
        in_hook++;
        int handled = pending_read(fd, buf, len, flags, &r);
        in_hook--;
        if (handled)
            return r;
    }
    return real_recv(fd, buf, len, flags);
}

static ssize_t my_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from, socklen_t *fromlen)
{
    ENTER();
    ssize_t r;
    if (!in_hook && (fdst(fd) & ST_PENDING)) {
        in_hook++;
        int handled = pending_read(fd, buf, len, flags, &r);
        in_hook--;
        if (handled)
            return r;
    }
    return real_recvfrom(fd, buf, len, flags, from, fromlen);
}

#if defined(__APPLE__)

static int my_close_nocancel(int fd)
{
    if (fdst(fd) && !in_hook) {
        in_hook++;
        forget_fd(fd);
        in_hook--;
    }
    return close_nocancel_sym(fd);
}

static ssize_t my_sendmsg_x(int fd, const struct msghdr_x *msgp, unsigned int cnt, int flags)
{
    uint8_t st = fdst(fd);
    if (in_hook || !(st & ST_FRESH) || !msgp || !cnt)
        return sendmsg_x(fd, msgp, cnt, flags);
    in_hook++;
    if (st & ST_UDP)
        udp_first_send(fd, msgp[0].msg_name, msgp[0].msg_namelen, iov_total(msgp[0].msg_iov, msgp[0].msg_iovlen));
    else
        take_fresh(fd, ST_TCP);
    ssize_t r = sendmsg_x(fd, msgp, cnt, flags);
    in_hook--;
    return r;
}

DYLD_INTERPOSE(my_socket, socket)
DYLD_INTERPOSE(my_close, close)
DYLD_INTERPOSE(my_close_nocancel, close_nocancel_sym)
DYLD_INTERPOSE(my_write, write)
DYLD_INTERPOSE(my_send, send)
DYLD_INTERPOSE(my_sendto, sendto)
DYLD_INTERPOSE(my_sendmsg, sendmsg)
DYLD_INTERPOSE(my_sendmsg_x, sendmsg_x)
DYLD_INTERPOSE(my_read, read)
DYLD_INTERPOSE(my_recv, recv)
DYLD_INTERPOSE(my_recvfrom, recvfrom)

#else

#define EXPORT __attribute__((visibility("default")))
EXPORT int socket(int d, int t, int p) { return my_socket(d, t, p); }
EXPORT int close(int fd) { return my_close(fd); }
EXPORT ssize_t write(int fd, const void *b, size_t n) { return my_write(fd, b, n); }
EXPORT ssize_t send(int fd, const void *b, size_t n, int f) { return my_send(fd, b, n, f); }
EXPORT ssize_t sendto(int fd, const void *b, size_t n, int f, const struct sockaddr *a, socklen_t l)
{
    return my_sendto(fd, b, n, f, a, l);
}
EXPORT ssize_t sendmsg(int fd, const struct msghdr *m, int f) { return my_sendmsg(fd, m, f); }
EXPORT ssize_t read(int fd, void *b, size_t n) { return my_read(fd, b, n); }
EXPORT ssize_t recv(int fd, void *b, size_t n, int f) { return my_recv(fd, b, n, f); }
EXPORT ssize_t recvfrom(int fd, void *b, size_t n, int f, struct sockaddr *a, socklen_t *l)
{
    return my_recvfrom(fd, b, n, f, a, l);
}

#endif
