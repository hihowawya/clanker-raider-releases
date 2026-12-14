/*
 * drover-router: Drover's Discord voice fix on an OpenWrt router, for every
 * device on the network (iPhone, Android, consoles, computers).
 *
 * The trick is the one Drover uses on Windows (github.com/hdrover/discord-drover)
 * and drover-relay uses on macOS, moved to the router:
 *
 *   1. An nftables rule (table "ip drover") hands this program the UDP that a
 *      device on the LAN sends to a public address on Discord's voice ports
 *      (19294-19344 and 50000-65535), but only connections whose first packet
 *      is 74 bytes: Discord's voice "IP discovery" request. NAT decides on a
 *      connection's first packet, so games and calls on the same ports keep
 *      going their usual way.
 *   2. For each new connection the program asks the kernel's connection table
 *      (ctnetlink, or /proc/net/nf_conntrack) where the device was really
 *      sending, and opens its own socket to that address.
 *   3. On that socket it first sends drover-packet.bin (if there is one), then
 *      the bytes 0x00 and 0x01, waits 50 ms, and only then sends the device's
 *      packet. Providers that block Discord voice judge a UDP stream by its
 *      first packets, and these get through.
 *   4. After that everything is passed along unchanged, both ways. Replies go
 *      back through the redirected connection, so the device sees them come
 *      from the voice server.
 *
 * The nftables table is added when the program starts and removed when it
 * stops; nothing else on the router is changed.
 *
 *   drover-router [--lan br-lan] [--ports "19294-19344, 50000-65535"] [--port 7853]
 *                 [--mode discord|all] [--packet /etc/drover/drover-packet.bin]
 *                 [--lookup auto|netlink|proc] [--verbose] [--no-nft]
 *   drover-router --check      (can this router run it? exit status 0 = yes)
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VERSION "0.1.0"
#define DEFAULT_PORT 7853
#define DEFAULT_PORTS "19294-19344, 50000-65535"
#define DEFAULT_LAN "br-lan"
#define DEFAULT_PACKET "/etc/drover/drover-packet.bin"
#define DEFAULT_CONNTRACK "/proc/net/nf_conntrack"
#define NFT_TABLE "drover"
#define NFT_PRIORITY "-105" /* just before the firewall's own port forwards (dstnat = -100) */

#define MAX_FLOWS 256
#define FLOW_IDLE_MS (180 * 1000)  /* forget a connection after 3 minutes of silence */
#define RECHECK_IDLE_MS (20 * 1000) /* after 20 s of silence, check the device's port still goes to the same place */
#define HOLD_MS 50                 /* Drover's Sleep(50) between the prelude and the first packet */
#define HOLD_MAX 16
#define DISCOVERY_LEN 74
#define MAX_PACKET_FILE 65507
#define BUF_SIZE 65536
#define LOOKUPS_PER_SEC 50
#define MISS_CACHE 64
#define MISS_MS 2000

/* ctnetlink, from linux/netfilter/nfnetlink*.h (spelled out so any libc's headers do). */
#define NFNL_SUBSYS_CTNETLINK_ID 1
#define CT_MSG_GET 1
#define CTA_TUPLE_ORIG_ID 1
#define CTA_TUPLE_REPLY_ID 2
#define CTA_TUPLE_IP_ID 1
#define CTA_TUPLE_PROTO_ID 2
#define CTA_IP_V4_SRC_ID 1
#define CTA_IP_V4_DST_ID 2
#define CTA_PROTO_NUM_ID 1
#define CTA_PROTO_SRC_PORT_ID 2
#define CTA_PROTO_DST_PORT_ID 3

struct nfgen {
    uint8_t family;
    uint8_t version;
    uint16_t res_id;
};

enum { MODE_DISCORD, MODE_ALL };
enum { LOOKUP_AUTO, LOOKUP_NETLINK, LOOKUP_PROC };

static struct {
    int port;
    const char *ports;
    const char *lan;
    const char *packet;
    const char *conntrack;
    int mode;
    int lookup;
    int verbose;
    int manage_nft;
} opt = {DEFAULT_PORT, DEFAULT_PORTS, DEFAULT_LAN, DEFAULT_PACKET, DEFAULT_CONNTRACK, MODE_DISCORD, LOOKUP_AUTO, 0, 1};

struct held {
    unsigned char *data;
    size_t len;
};

struct flow {
    int used;
    int fd;                    /* our socket, connected to dest */
    struct sockaddr_in client; /* the device */
    struct sockaddr_in dest;   /* where the device was sending */
    struct in_addr local;      /* our address the device's packets were redirected to */
    int64_t last;
    int64_t hold_until; /* while set, the device's packets wait (the 50 ms after the prelude) */
    struct held held[HOLD_MAX];
    int nheld;
    unsigned long up, down;
};

static struct flow flows[MAX_FLOWS];
static volatile sig_atomic_t stop_flag;
static int nft_installed;
static int use_netlink, use_proc;
static int nl_fd = -1;
static uint32_t nl_seq;
static unsigned char packet_buf[MAX_PACKET_FILE];

/* Messages go to stdout and problems to stderr: OpenWrt's procd logs stderr as errors. */
static void vlog_to(FILE *out, const char *fmt, va_list ap)
{
    char buf[768];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    fprintf(out, "drover: %s\n", buf);
    fflush(out);
}

static void rlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog_to(stdout, fmt, ap);
    va_end(ap);
}

static void rerr(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog_to(stderr, fmt, ap);
    va_end(ap);
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *fmt_addr(const struct sockaddr_in *a, char *buf, size_t n)
{
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    snprintf(buf, n, "%s:%u", ip, ntohs(a->sin_port));
    return buf;
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* Discord's voice IP discovery request: type 0x0001, length 70, SSRC, address, port. */
static int is_discovery(const unsigned char *b, size_t n)
{
    return n == DISCOVERY_LEN && b[0] == 0 && b[1] == 1 && b[2] == 0 && b[3] == 70;
}

/* ------------------------------------------------------------------------ */
/* nftables                                                                  */
/* ------------------------------------------------------------------------ */

static int run_nft(const char *script, int quiet)
{
    int p[2];
    if (pipe(p) != 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(p[0], 0);
        close(p[0]);
        close(p[1]);
        if (quiet) {
            int nul = open("/dev/null", O_WRONLY);
            if (nul >= 0) {
                dup2(nul, 1);
                dup2(nul, 2);
            }
        }
        execlp("nft", "nft", "-f", "-", (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    size_t len = strlen(script), off = 0;
    while (off < len) {
        ssize_t w = write(p[1], script + off, len - off);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
    close(p[1]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int only_chars(const char *s, const char *allowed)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (!strchr(allowed, *s))
            return 0;
    return 1;
}

/* "br-lan, br-guest" -> "\"br-lan\", \"br-guest\"" */
static int lan_set(char *out, size_t n)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", opt.lan);
    size_t len = 0;
    out[0] = 0;
    char *save = NULL;
    for (char *tok = strtok_r(tmp, ", ", &save); tok; tok = strtok_r(NULL, ", ", &save)) {
        if (strlen(tok) > 15)
            return -1;
        int w = snprintf(out + len, n - len, "%s\"%s\"", len ? ", " : "", tok);
        if (w < 0 || (size_t)w >= n - len)
            return -1;
        len += (size_t)w;
    }
    return len ? 0 : -1;
}

static int nft_up(void)
{
    char lans[300], script[2048];
    if (lan_set(lans, sizeof(lans)) != 0)
        return -1;
    /* fib needs kmod-nft-fib, which the firewall normally brings; without it, go on without that line. */
    for (int with_fib = 1; with_fib >= 0; with_fib--) {
        snprintf(script, sizeof(script),
                 "table ip " NFT_TABLE "\n"
                 "delete table ip " NFT_TABLE "\n"
                 "table ip " NFT_TABLE " {\n"
                 "  chain prerouting {\n"
                 "    type nat hook prerouting priority " NFT_PRIORITY "; policy accept;\n"
                 "    iifname != { %s } return\n"
                 "%s"
                 "    ip daddr { 0.0.0.0/8, 10.0.0.0/8, 100.64.0.0/10, 127.0.0.0/8, 169.254.0.0/16,"
                 " 172.16.0.0/12, 192.168.0.0/16, 224.0.0.0/3 } return\n"
                 "    udp dport { %s } %scounter redirect to :%d\n"
                 "  }\n"
                 "}\n",
                 lans, with_fib ? "    fib daddr type local return\n" : "", opt.ports,
                 opt.mode == MODE_DISCORD ? "udp length 82 " : "", opt.port);
        if (run_nft(script, with_fib) == 0)
            return 0;
    }
    return -1;
}

static void nft_down(void)
{
    if (nft_installed)
        run_nft("table ip " NFT_TABLE "\ndelete table ip " NFT_TABLE "\n", 1);
    nft_installed = 0;
}

/* ------------------------------------------------------------------------ */
/* Where was a redirected connection really going?                           */
/* ------------------------------------------------------------------------ */

static size_t put_attr(unsigned char *b, size_t off, uint16_t type, const void *data, uint16_t len)
{
    struct nlattr *a = (struct nlattr *)(b + off);
    a->nla_type = type;
    a->nla_len = (uint16_t)(NLA_HDRLEN + len);
    memcpy(b + off + NLA_HDRLEN, data, len);
    return off + NLA_ALIGN(NLA_HDRLEN + len);
}

static size_t begin_nest(unsigned char *b, size_t off, uint16_t type)
{
    struct nlattr *a = (struct nlattr *)(b + off);
    a->nla_type = type | NLA_F_NESTED;
    a->nla_len = NLA_HDRLEN;
    return off + NLA_HDRLEN;
}

static void end_nest(unsigned char *b, size_t start, size_t off)
{
    ((struct nlattr *)(b + start))->nla_len = (uint16_t)(off - start);
}

static const struct nlattr *find_attr(const unsigned char *p, size_t len, uint16_t type)
{
    size_t off = 0;
    while (off + NLA_HDRLEN <= len) {
        const struct nlattr *a = (const struct nlattr *)(p + off);
        if (a->nla_len < NLA_HDRLEN || off + a->nla_len > len)
            break;
        if ((a->nla_type & NLA_TYPE_MASK) == type)
            return a;
        off += NLA_ALIGN(a->nla_len);
    }
    return NULL;
}

#define ATTR_DATA(a) ((const unsigned char *)(a) + NLA_HDRLEN)
#define ATTR_LEN(a) ((size_t)(a)->nla_len - NLA_HDRLEN)

static const struct nlattr *nested(const struct nlattr *a, uint16_t type)
{
    return a ? find_attr(ATTR_DATA(a), ATTR_LEN(a), type) : NULL;
}

/* Fills *dest from a conntrack message's original tuple, if the device really sent it. */
static int parse_ct(const struct nlmsghdr *h, const struct sockaddr_in *client, struct sockaddr_in *dest)
{
    size_t hdr = NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(struct nfgen));
    if (h->nlmsg_len < hdr)
        return -1;
    const unsigned char *p = (const unsigned char *)h + hdr;
    const struct nlattr *orig = find_attr(p, h->nlmsg_len - hdr, CTA_TUPLE_ORIG_ID);
    const struct nlattr *ip = nested(orig, CTA_TUPLE_IP_ID), *pr = nested(orig, CTA_TUPLE_PROTO_ID);
    const struct nlattr *src = nested(ip, CTA_IP_V4_SRC_ID), *dst = nested(ip, CTA_IP_V4_DST_ID);
    const struct nlattr *num = nested(pr, CTA_PROTO_NUM_ID), *sport = nested(pr, CTA_PROTO_SRC_PORT_ID),
                        *dport = nested(pr, CTA_PROTO_DST_PORT_ID);
    if (!src || !dst || !num || !sport || !dport || ATTR_LEN(src) != 4 || ATTR_LEN(dst) != 4 || ATTR_LEN(num) < 1 ||
        ATTR_LEN(sport) != 2 || ATTR_LEN(dport) != 2 || ATTR_DATA(num)[0] != IPPROTO_UDP)
        return -1;
    if (memcmp(ATTR_DATA(src), &client->sin_addr.s_addr, 4) != 0 || memcmp(ATTR_DATA(sport), &client->sin_port, 2) != 0)
        return -1;
    memset(dest, 0, sizeof(*dest));
    dest->sin_family = AF_INET;
    memcpy(&dest->sin_addr.s_addr, ATTR_DATA(dst), 4);
    memcpy(&dest->sin_port, ATTR_DATA(dport), 2);
    return 0;
}

static int nl_open(void)
{
    nl_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER);
    if (nl_fd < 0)
        return -1;
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    struct timeval tv = {0, 300 * 1000};
    if (bind(nl_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        setsockopt(nl_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        close(nl_fd);
        nl_fd = -1;
        return -1;
    }
    return 0;
}

/*
 * Ask the kernel for the connection whose reply direction is local:port -> device.
 * Returns 0 (found, *dest filled), 1 (no such connection) or -1 (ctnetlink can't be used).
 */
static int nl_lookup(struct in_addr local, const struct sockaddr_in *client, struct sockaddr_in *dest)
{
    union {
        struct nlmsghdr h;
        unsigned char b[256];
    } req;
    memset(&req, 0, sizeof(req));
    size_t off = NLMSG_HDRLEN;
    struct nfgen *g = (struct nfgen *)(req.b + off);
    g->family = AF_INET;
    off += NLMSG_ALIGN(sizeof(*g));
    size_t tuple = off;
    off = begin_nest(req.b, off, CTA_TUPLE_REPLY_ID);
    size_t ip = off;
    off = begin_nest(req.b, off, CTA_TUPLE_IP_ID);
    off = put_attr(req.b, off, CTA_IP_V4_SRC_ID, &local.s_addr, 4);
    off = put_attr(req.b, off, CTA_IP_V4_DST_ID, &client->sin_addr.s_addr, 4);
    end_nest(req.b, ip, off);
    size_t proto = off;
    off = begin_nest(req.b, off, CTA_TUPLE_PROTO_ID);
    uint8_t udp = IPPROTO_UDP;
    uint16_t sport = htons((uint16_t)opt.port);
    off = put_attr(req.b, off, CTA_PROTO_NUM_ID, &udp, 1);
    off = put_attr(req.b, off, CTA_PROTO_SRC_PORT_ID, &sport, 2);
    off = put_attr(req.b, off, CTA_PROTO_DST_PORT_ID, &client->sin_port, 2);
    end_nest(req.b, proto, off);
    end_nest(req.b, tuple, off);
    req.h.nlmsg_len = (uint32_t)off;
    req.h.nlmsg_type = (NFNL_SUBSYS_CTNETLINK_ID << 8) | CT_MSG_GET;
    req.h.nlmsg_flags = NLM_F_REQUEST;
    req.h.nlmsg_seq = ++nl_seq;
    if (send(nl_fd, req.b, off, 0) < 0)
        return -1;

    union {
        struct nlmsghdr h;
        unsigned char b[8192];
    } resp;
    for (int tries = 0; tries < 8; tries++) {
        ssize_t n = recv(nl_fd, resp.b, sizeof(resp.b), 0);
        if (n < 0)
            return -1;
        size_t len = (size_t)n, at = 0;
        while (at + NLMSG_HDRLEN <= len) {
            const struct nlmsghdr *h = (const struct nlmsghdr *)(resp.b + at);
            if (h->nlmsg_len < NLMSG_HDRLEN || h->nlmsg_len > len - at)
                break;
            at += NLMSG_ALIGN(h->nlmsg_len);
            if (h->nlmsg_seq != nl_seq)
                continue; /* an answer to an earlier question that timed out */
            if (h->nlmsg_type == NLMSG_ERROR) {
                const struct nlmsgerr *e = (const struct nlmsgerr *)NLMSG_DATA(h);
                if (e->error == -ENOENT)
                    return 1;
                errno = e->error ? -e->error : EPROTO;
                return -1;
            }
            return parse_ct(h, client, dest) == 0 ? 0 : 1;
        }
    }
    return -1;
}

/*
 * The same from /proc/net/nf_conntrack, whose lines look like:
 *   ipv4 2 udp 17 29 src=192.168.1.20 dst=66.22.231.10 sport=53000 dport=50004 [UNREPLIED]
 *        src=192.168.1.1 dst=192.168.1.20 sport=7853 dport=53000 mark=0 zone=0 use=2
 * The first tuple is what the device sent; the second is the reply direction after our
 * redirect. There is only one connection with a given reply tuple.
 */
static int proc_lookup(const struct sockaddr_in *client, struct sockaddr_in *dest)
{
    FILE *f = fopen(opt.conntrack, "re");
    if (!f)
        return -1;
    char needle[48];
    snprintf(needle, sizeof(needle), " sport=%d dport=%u ", opt.port, ntohs(client->sin_port));
    char *line = NULL;
    size_t cap = 0;
    int found = 0;
    while (!found && getline(&line, &cap, f) > 0) {
        if (strncmp(line, "ipv4", 4) != 0 || !strstr(line, needle) || !strstr(line, " udp "))
            continue;
        uint32_t src[2] = {0, 0}, dst[2] = {0, 0};
        long sport[2] = {-1, -1}, dport[2] = {-1, -1};
        int ns = 0, nd = 0, nsp = 0, ndp = 0;
        char *save = NULL;
        for (char *tok = strtok_r(line, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
            if (!strncmp(tok, "src=", 4) && ns < 2)
                ns += inet_pton(AF_INET, tok + 4, &src[ns]) == 1;
            else if (!strncmp(tok, "dst=", 4) && nd < 2)
                nd += inet_pton(AF_INET, tok + 4, &dst[nd]) == 1;
            else if (!strncmp(tok, "sport=", 6) && nsp < 2)
                sport[nsp++] = strtol(tok + 6, NULL, 10);
            else if (!strncmp(tok, "dport=", 6) && ndp < 2)
                dport[ndp++] = strtol(tok + 6, NULL, 10);
        }
        if (ns < 2 || nd < 2 || nsp < 2 || ndp < 2)
            continue;
        if (sport[1] != opt.port || dst[1] != client->sin_addr.s_addr || dport[1] != ntohs(client->sin_port) ||
            src[0] != client->sin_addr.s_addr || sport[0] != ntohs(client->sin_port))
            continue;
        memset(dest, 0, sizeof(*dest));
        dest->sin_family = AF_INET;
        dest->sin_addr.s_addr = dst[0];
        dest->sin_port = htons((uint16_t)dport[0]);
        found = 1;
    }
    free(line);
    fclose(f);
    return found ? 0 : 1;
}

/* 0: found, 1: not found, -1: could not look */
static int lookup_dest(const struct sockaddr_in *client, struct in_addr local, struct sockaddr_in *dest)
{
    if (use_netlink) {
        int r = nl_lookup(local, client, dest);
        if (r == 0 || !use_proc)
            return r;
        /* Not found by netlink: make sure, and if /proc knows better, keep using /proc. */
        if (proc_lookup(client, dest) == 0) {
            rlog("ctnetlink did not find a connection that %s has; using %s from now on", opt.conntrack,
                 opt.conntrack);
            use_netlink = 0;
            return 0;
        }
        return r;
    }
    return use_proc ? proc_lookup(client, dest) : -1;
}

/* Lookups cost something (a /proc read can take milliseconds): limit them, and remember misses. */
static struct {
    struct sockaddr_in client;
    int64_t until;
} misses[MISS_CACHE];
static int miss_next;
static int64_t bucket_ts;
static int bucket = LOOKUPS_PER_SEC;
static int64_t last_miss_log = -100000;

static int lookup_allowed(int64_t now)
{
    if (now - bucket_ts >= 1000) {
        bucket_ts = now;
        bucket = LOOKUPS_PER_SEC;
    }
    if (bucket <= 0)
        return 0;
    bucket--;
    return 1;
}

static int recently_missed(const struct sockaddr_in *c, int64_t now)
{
    for (int i = 0; i < MISS_CACHE; i++)
        if (misses[i].until > now && same_addr(&misses[i].client, c))
            return 1;
    return 0;
}

static void remember_miss(const struct sockaddr_in *c, int64_t now)
{
    misses[miss_next].client = *c;
    misses[miss_next].until = now + MISS_MS;
    miss_next = (miss_next + 1) % MISS_CACHE;
}

/* At start: which way of reading the connection table works here? */
static int choose_lookup(void)
{
    use_proc = (opt.lookup != LOOKUP_NETLINK) && access(opt.conntrack, R_OK) == 0;
    use_netlink = 0;
    if (opt.lookup != LOOKUP_PROC && nl_open() == 0) {
        struct sockaddr_in probe, d;
        memset(&probe, 0, sizeof(probe));
        probe.sin_family = AF_INET;
        probe.sin_addr.s_addr = htonl(0x7f000001);
        probe.sin_port = htons(9);
        struct in_addr any = {0};
        use_netlink = nl_lookup(any, &probe, &d) >= 0;
        if (!use_netlink) {
            close(nl_fd);
            nl_fd = -1;
        }
    }
    return (use_netlink || use_proc) ? 0 : -1;
}

/* ------------------------------------------------------------------------ */
/* Connections                                                               */
/* ------------------------------------------------------------------------ */

static struct flow *find_flow(const struct sockaddr_in *client)
{
    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used && same_addr(&flows[i].client, client))
            return &flows[i];
    return NULL;
}

static void close_flow(struct flow *f, const char *why)
{
    char a[32], b[32];
    if (opt.verbose)
        rlog("%s -> %s closed (%s; %lu packets out, %lu back)", fmt_addr(&f->client, a, sizeof(a)),
             fmt_addr(&f->dest, b, sizeof(b)), why, f->up, f->down);
    for (int i = 0; i < f->nheld; i++)
        free(f->held[i].data);
    close(f->fd);
    memset(f, 0, sizeof(*f));
}

static struct flow *new_flow(const struct sockaddr_in *client, const struct sockaddr_in *dest, struct in_addr local,
                             int64_t now)
{
    struct flow *f = NULL, *oldest = NULL;
    for (int i = 0; i < MAX_FLOWS && !f; i++) {
        if (!flows[i].used)
            f = &flows[i];
        else if (!oldest || flows[i].last < oldest->last)
            oldest = &flows[i];
    }
    if (!f) {
        close_flow(oldest, "too many connections");
        f = oldest;
    }
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return NULL;
    if (connect(fd, (const struct sockaddr *)dest, sizeof(*dest)) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    f->used = 1;
    f->fd = fd;
    f->client = *client;
    f->dest = *dest;
    f->local = local;
    f->last = now;
    return f;
}

/* drover-packet.bin (if there is one), then 0x00, then 0x01: what Drover sends before Discord's first voice packet. */
static void send_prelude(struct flow *f)
{
    if (opt.packet && opt.packet[0]) {
        int pf = open(opt.packet, O_RDONLY | O_CLOEXEC);
        if (pf >= 0) {
            ssize_t n = read(pf, packet_buf, sizeof(packet_buf));
            if (n > 0)
                send(f->fd, packet_buf, (size_t)n, 0);
            close(pf);
        }
    }
    unsigned char b = 0;
    send(f->fd, &b, 1, 0);
    b = 1;
    send(f->fd, &b, 1, 0);
}

static void hold_packet(struct flow *f, const unsigned char *buf, size_t n)
{
    if (f->nheld >= HOLD_MAX)
        return;
    unsigned char *copy = malloc(n ? n : 1);
    if (!copy)
        return;
    memcpy(copy, buf, n);
    f->held[f->nheld].data = copy;
    f->held[f->nheld].len = n;
    f->nheld++;
}

static void release_hold(struct flow *f)
{
    for (int i = 0; i < f->nheld; i++) {
        if (send(f->fd, f->held[i].data, f->held[i].len, 0) >= 0)
            f->up++;
        free(f->held[i].data);
    }
    f->nheld = 0;
    f->hold_until = 0;
}

/* A packet from a device, redirected to us. */
static void on_device_packet(const unsigned char *buf, size_t n, const struct sockaddr_in *client, struct in_addr local,
                             int64_t now)
{
    char a[32], b[32];
    struct sockaddr_in dest;
    struct flow *f = find_flow(client);

    /* The device's port may now be a new connection to another server (its old one expired). */
    if (f && (is_discovery(buf, n) || now - f->last > RECHECK_IDLE_MS) && lookup_allowed(now) &&
        lookup_dest(client, local, &dest) == 0 && !same_addr(&dest, &f->dest)) {
        close_flow(f, "the device's port now goes somewhere else");
        f = NULL;
    }
    if (!f) {
        if (recently_missed(client, now) || !lookup_allowed(now))
            return;
        int r = lookup_dest(client, local, &dest);
        if (r != 0) {
            remember_miss(client, now);
            if (now - last_miss_log > 10000) {
                last_miss_log = now;
                rlog("packet from %s (%zu bytes) is not a redirected connection (%s); dropped",
                     fmt_addr(client, a, sizeof(a)), n,
                     r < 0 ? strerror(errno) : "no entry in the connection table");
            }
            return;
        }
        f = new_flow(client, &dest, local, now);
        if (!f) {
            rerr("cannot open a socket to %s: %s", fmt_addr(&dest, b, sizeof(b)), strerror(errno));
            return;
        }
        if (n == DISCOVERY_LEN || opt.mode == MODE_ALL) {
            send_prelude(f);
            /* Counted from now (the lookup took a moment), +1 for the clock's whole milliseconds. */
            f->hold_until = now_ms() + HOLD_MS + 1;
            rlog("voice: %s -> %s, sent the Drover prelude", fmt_addr(client, a, sizeof(a)),
                 fmt_addr(&dest, b, sizeof(b)));
        } else if (opt.verbose) {
            rlog("%s -> %s picked up mid-stream (%zu-byte packet), passed along as is", fmt_addr(client, a, sizeof(a)),
                 fmt_addr(&dest, b, sizeof(b)), n);
        }
    }
    f->last = now;
    if (f->hold_until) {
        hold_packet(f, buf, n);
        return;
    }
    if (send(f->fd, buf, n, 0) >= 0)
        f->up++;
}

/* A reply from the server, back to the device through the redirected connection. */
static void to_device(int lfd, struct flow *f, const unsigned char *buf, size_t n)
{
    struct iovec iov = {(void *)buf, n};
    union {
        char b[CMSG_SPACE(sizeof(struct in_pktinfo))];
        struct cmsghdr align;
    } c;
    memset(&c, 0, sizeof(c));
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_name = &f->client;
    m.msg_namelen = sizeof(f->client);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (f->local.s_addr) {
        /* From the exact address the device's packets were redirected to, so the kernel un-NATs it. */
        m.msg_control = c.b;
        m.msg_controllen = sizeof(c.b);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
        cm->cmsg_level = IPPROTO_IP;
        cm->cmsg_type = IP_PKTINFO;
        cm->cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo));
        struct in_pktinfo pi;
        memset(&pi, 0, sizeof(pi));
        pi.ipi_spec_dst = f->local;
        memcpy(CMSG_DATA(cm), &pi, sizeof(pi));
    }
    if (sendmsg(lfd, &m, 0) >= 0)
        f->down++;
}

/* ------------------------------------------------------------------------ */
/* Main                                                                      */
/* ------------------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    stop_flag = 1;
}

static void usage(void)
{
    fprintf(stderr,
            "drover-router %s: Drover's Discord voice fix for OpenWrt routers\n"
            "usage: drover-router [--lan \"br-lan, ...\"] [--ports \"19294-19344, 50000-65535\"] [--port 7853]\n"
            "                     [--mode discord|all] [--packet FILE] [--lookup auto|netlink|proc]\n"
            "                     [--conntrack FILE] [--verbose] [--no-nft]\n"
            "       drover-router --check | --version\n",
            VERSION);
}

static int check(void)
{
    int table = choose_lookup() == 0;
    if (table)
        printf("connection table: %s\n", use_netlink ? "ctnetlink" : opt.conntrack);
    else
        printf("connection table: NOT READABLE (no %s and no ctnetlink; install kmod-nf-conntrack-netlink)\n",
               opt.conntrack);
    int nft = run_nft("list tables\n", 1) == 0;
    printf("nftables: %s\n", nft ? "ok" : "NOT AVAILABLE (this needs OpenWrt 22.03 or newer)");
    printf("%s\n", table && nft ? "ready" : "not ready");
    return table && nft ? 0 : 1;
}

int main(int argc, char **argv)
{
    int do_check = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--port") && v)
            opt.port = atoi(argv[++i]);
        else if (!strcmp(a, "--lan") && v)
            opt.lan = argv[++i];
        else if (!strcmp(a, "--ports") && v)
            opt.ports = argv[++i];
        else if (!strcmp(a, "--packet") && v)
            opt.packet = argv[++i];
        else if (!strcmp(a, "--conntrack") && v)
            opt.conntrack = argv[++i];
        else if (!strcmp(a, "--mode") && v) {
            i++;
            if (!strcmp(v, "discord"))
                opt.mode = MODE_DISCORD;
            else if (!strcmp(v, "all"))
                opt.mode = MODE_ALL;
            else {
                usage();
                return 2;
            }
        } else if (!strcmp(a, "--lookup") && v) {
            i++;
            if (!strcmp(v, "auto"))
                opt.lookup = LOOKUP_AUTO;
            else if (!strcmp(v, "netlink"))
                opt.lookup = LOOKUP_NETLINK;
            else if (!strcmp(v, "proc"))
                opt.lookup = LOOKUP_PROC;
            else {
                usage();
                return 2;
            }
        } else if (!strcmp(a, "--verbose"))
            opt.verbose = 1;
        else if (!strcmp(a, "--no-nft"))
            opt.manage_nft = 0;
        else if (!strcmp(a, "--check"))
            do_check = 1;
        else if (!strcmp(a, "--version")) {
            printf("%s\n", VERSION);
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    char lans[300];
    if (opt.port < 1 || opt.port > 65535 || !only_chars(opt.ports, "0123456789-, ") ||
        !only_chars(opt.lan, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-, ") ||
        lan_set(lans, sizeof(lans)) != 0) {
        usage();
        return 2;
    }
    if (do_check)
        return check();

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    int lfd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int one = 1;
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_port = htons((uint16_t)opt.port);
    if (lfd < 0 || setsockopt(lfd, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one)) != 0 ||
        bind(lfd, (struct sockaddr *)&la, sizeof(la)) != 0) {
        rerr("cannot listen on UDP port %d: %s", opt.port, strerror(errno));
        return 1;
    }
    if (choose_lookup() != 0) {
        rerr("cannot read the router's connection table: no %s and no ctnetlink "
             "(install kmod-nf-conntrack-netlink)",
             opt.conntrack);
        return 1;
    }
    if (opt.manage_nft) {
        if (nft_up() != 0) {
            rerr("could not add the nftables rules (this needs OpenWrt 22.03 or newer)");
            return 1;
        }
        nft_installed = 1;
    }
    rlog("%s running: devices on %s, UDP ports %s, %s, connection table from %s", VERSION, opt.lan, opt.ports,
         opt.mode == MODE_DISCORD ? "Discord voice connections only" : "every connection",
         use_netlink ? "ctnetlink" : opt.conntrack);

    static unsigned char buf[BUF_SIZE];
    struct pollfd pfd[MAX_FLOWS + 1];
    struct flow *pflow[MAX_FLOWS + 1];
    int64_t last_sweep = now_ms();

    while (!stop_flag) {
        int64_t now = now_ms();
        int timeout = 1000;
        int np = 0;
        pfd[np].fd = lfd;
        pfd[np].events = POLLIN;
        pflow[np++] = NULL;
        for (int i = 0; i < MAX_FLOWS; i++) {
            if (!flows[i].used)
                continue;
            pfd[np].fd = flows[i].fd;
            pfd[np].events = POLLIN;
            pflow[np++] = &flows[i];
            if (flows[i].hold_until) {
                int64_t d = flows[i].hold_until - now;
                if (d < timeout)
                    timeout = d < 0 ? 0 : (int)d;
            }
        }
        int r = poll(pfd, (nfds_t)np, timeout);
        if (r < 0 && errno != EINTR)
            break;
        now = now_ms();

        if (r > 0 && (pfd[0].revents & POLLIN)) {
            for (int k = 0; k < 64; k++) {
                struct sockaddr_in from;
                struct iovec iov = {buf, sizeof(buf)};
                union {
                    char b[CMSG_SPACE(sizeof(struct in_pktinfo))];
                    struct cmsghdr align;
                } c;
                struct msghdr m;
                memset(&m, 0, sizeof(m));
                m.msg_name = &from;
                m.msg_namelen = sizeof(from);
                m.msg_iov = &iov;
                m.msg_iovlen = 1;
                m.msg_control = c.b;
                m.msg_controllen = sizeof(c.b);
                ssize_t n = recvmsg(lfd, &m, 0);
                if (n < 0)
                    break;
                if (from.sin_family != AF_INET)
                    continue;
                /* IP_PKTINFO is the only control message this socket asks for. */
                struct in_addr local = {0};
                struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
                if (cm && cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO) {
                    struct in_pktinfo pi;
                    memcpy(&pi, CMSG_DATA(cm), sizeof(pi));
                    local = pi.ipi_addr;
                }
                on_device_packet(buf, (size_t)n, &from, local, now);
            }
        }
        for (int i = 1; r > 0 && i < np; i++) {
            struct flow *f = pflow[i];
            if (!f->used || f->fd != pfd[i].fd || !(pfd[i].revents & (POLLIN | POLLERR)))
                continue;
            for (int k = 0; k < 64; k++) {
                ssize_t n = recv(f->fd, buf, sizeof(buf), 0);
                if (n < 0)
                    break; /* nothing more, or an ICMP error from the far end: keep the connection */
                to_device(lfd, f, buf, (size_t)n);
                f->last = now;
            }
        }
        for (int i = 0; i < MAX_FLOWS; i++)
            if (flows[i].used && flows[i].hold_until && flows[i].hold_until <= now)
                release_hold(&flows[i]);

        if (now - last_sweep >= 5000) {
            last_sweep = now;
            for (int i = 0; i < MAX_FLOWS; i++)
                if (flows[i].used && now - flows[i].last > FLOW_IDLE_MS)
                    close_flow(&flows[i], "idle");
        }
    }

    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used)
            close_flow(&flows[i], "stopping");
    nft_down();
    rlog("stopped");
    close(lfd);
    return 0;
}
