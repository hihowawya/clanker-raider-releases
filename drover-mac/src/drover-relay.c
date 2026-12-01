/*
 * drover-relay: Drover's voice fix for macOS without touching Discord.
 *
 * Discord on macOS can no longer be re-signed for DYLD_INSERT_LIBRARIES: its
 * /Applications bundle is a small updater stub that stops working once its
 * signature changes. So instead of hooking Discord, this daemon sits on the
 * network path:
 *
 *   1. pf rules (in the anchor "com.apple/drover") send the user's outgoing
 *      UDP to public addresses on Discord's voice ports (19294-19344 and
 *      50000-65535, as Discord documents them) to lo0, where an rdr rule
 *      hands it to this relay. Flows that are not voice are forwarded
 *      unchanged.
 *   2. For each packet the relay asks pf (DIOCNATLOOK) where it was going, and
 *      forwards it there from its own socket, one socket per flow.
 *   3. When a flow's first packet is 74 bytes (Discord's voice "IP discovery"
 *      request), the relay first sends drover-packet.bin if present, then the
 *      bytes 0x00 and 0x01, waits 50 ms, and only then forwards the packet.
 *      This is what Drover does on Windows.
 *   4. Replies are sent back through the rdr state, so Discord sees them come
 *      from the voice server.
 *
 * Only packets from sockets owned by one user (the "user" rule in pf) are
 * redirected; the relay runs as root, so its own packets are never redirected.
 *
 *   drover-relay --uid 501 [--port 7853] [--ports "A:B, ..."] [--packet FILE] [--log FILE] [--verbose]
 *   drover-relay --no-pf --fixed-dest HOST:PORT ...    (tests: no pf, fixed target)
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RELAY_VERSION "0.2.0"
#define ANCHOR "com.apple/drover"
#define DEFAULT_PORT 7853
#define MAX_FLOWS 256
#define FLOW_IDLE_SEC 180
#define DISCOVERY_PACKET_LEN 74
#define MAX_PACKET_FILE 65507
/* Discord's voice UDP ports. --ports "1:52, 54:65535" widens it if needed. */
#define DEFAULT_PORTS "19294:19344, 50000:65535"
#define SELFTEST_ADDR "192.0.2.1" /* TEST-NET-1: never routed anywhere */
#define SELFTEST_PORT 50000

#if defined(__APPLE__)
/* From xnu bsd/net/pfvar.h, which is not in the public SDK. */
struct pf_addr {
    union {
        struct in_addr v4;
        struct in6_addr v6;
        uint8_t addr8[16];
        uint16_t addr16[8];
        uint32_t addr32[4];
    } pfa;
};
union pf_state_xport {
    uint16_t port;
    uint16_t call_id;
    uint32_t spi;
};
struct pfioc_natlook {
    struct pf_addr saddr;
    struct pf_addr daddr;
    struct pf_addr rsaddr;
    struct pf_addr rdaddr;
    union pf_state_xport sxport;
    union pf_state_xport dxport;
    union pf_state_xport rsxport;
    union pf_state_xport rdxport;
    sa_family_t af;
    uint8_t proto;
    uint8_t proto_variant;
    uint8_t direction;
};
#define DIOCNATLOOK _IOWR('D', 23, struct pfioc_natlook)
#define PF_OUT 2
#endif

static struct {
    int port;
    int uid;
    int use_pf;
    int verbose;
    const char *packet_path;
    const char *log_path;
    const char *ports; /* pf port list, e.g. "1:52, 54:122" */
    struct sockaddr_in fixed_dest; /* tests */
    int has_fixed_dest;
} opt = {.port = DEFAULT_PORT, .uid = -1, .use_pf = 1, .ports = DEFAULT_PORTS};

static FILE *logf;
static int pf_fd = -1;
static char pf_token[64];
static volatile sig_atomic_t stop;

struct flow {
    int used;
    struct sockaddr_in client; /* Discord's socket, as seen on lo0 */
    struct sockaddr_in dest;   /* the voice server it was sending to */
    int fd;                    /* our socket towards dest */
    time_t last;
    unsigned long up, down;
};
static struct flow flows[MAX_FLOWS];

static void rlog(const char *fmt, ...)
{
    if (!logf)
        return;
    char ts[32];
    time_t now = time(NULL);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(logf, "%s [relay] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fputc('\n', logf);
    fflush(logf);
}

static const char *fmt_addr(const struct sockaddr_in *a, char *buf, size_t n)
{
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    snprintf(buf, n, "%s:%d", ip, ntohs(a->sin_port));
    return buf;
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* ------------------------------------------------------------------------ */
/* pf                                                                        */
/* ------------------------------------------------------------------------ */

/* Runs pfctl with args; feeds `input` to stdin if given; captures output. */
static int pfctl(const char *input, char *out, size_t outlen, const char *a1, const char *a2, const char *a3,
                 const char *a4)
{
    int in[2], o[2];
    if (pipe(in) || pipe(o))
        return -1;
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(o[1], 1);
        dup2(o[1], 2);
        close(in[1]);
        close(o[0]);
        const char *argv[6] = {"/sbin/pfctl", a1, a2, a3, a4, NULL};
        execv("/sbin/pfctl", (char *const *)argv);
        _exit(127);
    }
    close(in[0]);
    close(o[1]);
    if (input)
        (void)!write(in[1], input, strlen(input));
    close(in[1]);
    size_t got = 0;
    ssize_t r;
    char sink[512];
    while ((r = read(o[0], out && got + 1 < outlen ? out + got : sink,
                     out && got + 1 < outlen ? outlen - got - 1 : sizeof(sink))) > 0)
        if (out && got + 1 < outlen)
            got += (size_t)r;
    if (out && outlen)
        out[got] = 0;
    close(o[0]);
    int st;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void pf_down(void)
{
    if (!opt.use_pf)
        return;
    pfctl(NULL, NULL, 0, "-a", ANCHOR, "-F", "all");
    if (pf_token[0])
        pfctl(NULL, NULL, 0, "-X", pf_token, NULL, NULL);
    pf_token[0] = 0;
    rlog("pf rules removed");
}

static int pf_up(void)
{
    char out[8192];
    /* The anchor only runs if the main ruleset references com.apple/'*'. */
    pfctl(NULL, out, sizeof(out), "-s", "nat", NULL, NULL);
    if (!strstr(out, "rdr-anchor \"com.apple/*\"")) {
        rlog("main pf ruleset has no com.apple anchors; loading /etc/pf.conf");
        pfctl(NULL, out, sizeof(out), "-f", "/etc/pf.conf", NULL, NULL);
    }

    char rules[4096];
    snprintf(rules, sizeof(rules),
             "table <drover_skip> const { 0.0.0.0/8, 10.0.0.0/8, 100.64.0.0/10, 127.0.0.0/8, 169.254.0.0/16, "
             "172.16.0.0/12, 192.168.0.0/16, 224.0.0.0/3 }\n"
             "rdr pass on lo0 inet proto udp from any to ! <drover_skip> port { %s } -> 127.0.0.1 port %d\n"
             "pass out on ! lo0 route-to (lo0 127.0.0.1) inet proto udp from any to ! <drover_skip> "
             "port { %s } user %d keep state\n",
             opt.ports, opt.port, opt.ports, opt.uid);
    /* TEST-NET-1 is in no skip range, so the self-test packet is redirected too. */
    if (pfctl(rules, out, sizeof(out), "-a", ANCHOR, "-f", "-") != 0) {
        rlog("pfctl could not load the rules: %s", out);
        return -1;
    }
    pfctl(NULL, out, sizeof(out), "-E", NULL, NULL, NULL);
    char *t = strstr(out, "Token : ");
    if (t) {
        snprintf(pf_token, sizeof(pf_token), "%s", t + 8);
        pf_token[strcspn(pf_token, " \r\n")] = 0;
    }
    rlog("pf rules loaded in anchor %s for uid %d (pf token %s)", ANCHOR, opt.uid, pf_token[0] ? pf_token : "?");

    pf_fd = open("/dev/pf", O_RDONLY | O_CLOEXEC);
    if (pf_fd < 0) {
        rlog("cannot open /dev/pf: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* How we learn a packet's original destination. NL_UNKNOWN until it works once. */
enum { NL_UNKNOWN, NL_IOCTL, NL_PFCTL };
static int nl_mode = NL_UNKNOWN;
static int nl_variant;
static int nl_reported;

#if defined(__APPLE__)
static int natlook_ioctl(const struct sockaddr_in *client, int variant, struct sockaddr_in *dest)
{
    struct pfioc_natlook nl;
    memset(&nl, 0, sizeof(nl));
    nl.af = AF_INET;
    nl.proto = IPPROTO_UDP;
    nl.proto_variant = (uint8_t)variant;
    nl.direction = PF_OUT; /* "lan" = our listener, "ext" = the client */
    nl.saddr.pfa.v4 = client->sin_addr;
    nl.sxport.port = client->sin_port;
    nl.daddr.pfa.v4.s_addr = htonl(INADDR_LOOPBACK);
    nl.dxport.port = htons((uint16_t)opt.port);
    if (ioctl(pf_fd, DIOCNATLOOK, &nl) != 0)
        return -1;
    memset(dest, 0, sizeof(*dest));
    dest->sin_family = AF_INET;
    dest->sin_addr = nl.rdaddr.pfa.v4;
    dest->sin_port = nl.rdxport.port;
    return dest->sin_addr.s_addr && dest->sin_port ? 0 : -1;
}
#endif

/* Fallback: find the rdr state in `pfctl -s state`. A line looks like
 *   ALL udp 127.0.0.1:7853 (192.0.2.1:50000) <- 10.10.0.5:52956       NO_TRAFFIC:SINGLE
 * Any addr:port on a line that has both the client and our listener, and is
 * neither of them, is the original destination. */
static int natlook_pfctl(const struct sockaddr_in *client, struct sockaddr_in *dest)
{
    static char out[1 << 20];
    char cl[64], me[64];
    fmt_addr(client, cl, sizeof(cl));
    snprintf(me, sizeof(me), "127.0.0.1:%d", opt.port);
    pfctl(NULL, out, sizeof(out), "-s", "state", NULL, NULL);
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        if (!strstr(line, " udp ") || !strstr(line, me))
            continue;
        /* exact token match for the client */
        int has_client = 0;
        struct sockaddr_in cand;
        int has_cand = 0;
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "%s", line);
        for (char *t = tmp; *t;) {
            while (*t && strchr(" \t()<->", *t))
                t++;
            char *e = t;
            while (*e && !strchr(" \t()<->", *e))
                e++;
            char c = *e;
            *e = 0;
            if (!strcmp(t, cl))
                has_client = 1;
            else if (strcmp(t, me) && strchr(t, ':') && strchr(t, '.')) {
                struct sockaddr_in a;
                char hp[128];
                snprintf(hp, sizeof(hp), "%s", t);
                char *colon = strrchr(hp, ':');
                *colon = 0;
                memset(&a, 0, sizeof(a));
                a.sin_family = AF_INET;
                a.sin_port = htons((uint16_t)atoi(colon + 1));
                if (inet_pton(AF_INET, hp, &a.sin_addr) == 1 && a.sin_port) {
                    cand = a;
                    has_cand = 1;
                }
            }
            *e = c;
            t = e;
        }
        if (has_client && has_cand) {
            *dest = cand;
            return 0;
        }
    }
    errno = ENOENT;
    return -1;
}

/* Where was this packet from `client` (redirected to us) really going? */
static int original_dest(const struct sockaddr_in *client, struct sockaddr_in *dest)
{
    if (opt.has_fixed_dest) {
        *dest = opt.fixed_dest;
        return 0;
    }
#if defined(__APPLE__)
    if (nl_mode == NL_IOCTL)
        return natlook_ioctl(client, nl_variant, dest);
    if (nl_mode == NL_UNKNOWN) {
        char errs[128] = "";
        for (int v = 0; v <= 4; v++) {
            if (natlook_ioctl(client, v, dest) == 0) {
                nl_mode = NL_IOCTL;
                nl_variant = v;
                rlog("original destinations come from DIOCNATLOOK (proto_variant %d)", v);
                return 0;
            }
            size_t l = strlen(errs);
            snprintf(errs + l, sizeof(errs) - l, " v%d=%d", v, errno);
        }
        if (natlook_pfctl(client, dest) == 0) {
            nl_mode = NL_PFCTL;
            rlog("DIOCNATLOOK failed (errno%s); original destinations come from pfctl -s state", errs);
            return 0;
        }
        if (!nl_reported++) {
            rlog("DIOCNATLOOK failed (errno%s) and pfctl -s state has no match; states:", errs);
            char out[4096];
            pfctl(NULL, out, sizeof(out), "-s", "state", NULL, NULL);
            rlog("%s", out);
        }
        errno = ENOENT;
        return -1;
    }
    return natlook_pfctl(client, dest);
#else
    (void)client;
    (void)dest;
    errno = ENOTSUP;
    return -1;
#endif
}

/* ------------------------------------------------------------------------ */
/* Flows                                                                     */
/* ------------------------------------------------------------------------ */

static struct flow *find_flow_by_client(const struct sockaddr_in *client)
{
    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used && same_addr(&flows[i].client, client))
            return &flows[i];
    return NULL;
}

static struct flow *find_flow(const struct sockaddr_in *client, const struct sockaddr_in *dest)
{
    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used && same_addr(&flows[i].client, client) && same_addr(&flows[i].dest, dest))
            return &flows[i];
    return NULL;
}

static void close_flow(struct flow *f, const char *why)
{
    char a[64], b[64];
    rlog("flow %s -> %s closed (%s; %lu packets up, %lu down)", fmt_addr(&f->client, a, sizeof(a)),
         fmt_addr(&f->dest, b, sizeof(b)), why, f->up, f->down);
    close(f->fd);
    memset(f, 0, sizeof(*f));
}

static struct flow *new_flow(const struct sockaddr_in *client, const struct sockaddr_in *dest)
{
    struct flow *f = NULL, *oldest = NULL;
    for (int i = 0; i < MAX_FLOWS; i++) {
        if (!flows[i].used) {
            f = &flows[i];
            break;
        }
        if (!oldest || flows[i].last < oldest->last)
            oldest = &flows[i];
    }
    if (!f) {
        close_flow(oldest, "too many flows");
        f = oldest;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return NULL;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (connect(fd, (const struct sockaddr *)dest, sizeof(*dest)) != 0) {
        close(fd);
        return NULL;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    f->used = 1;
    f->client = *client;
    f->dest = *dest;
    f->fd = fd;
    f->last = time(NULL);
    return f;
}

static void send_prelude(struct flow *f)
{
    if (opt.packet_path && opt.packet_path[0]) {
        int pf = open(opt.packet_path, O_RDONLY | O_CLOEXEC);
        if (pf >= 0) {
            unsigned char *data = malloc(MAX_PACKET_FILE);
            if (data) {
                ssize_t n = read(pf, data, MAX_PACKET_FILE);
                if (n > 0)
                    send(f->fd, data, (size_t)n, 0);
                free(data);
            }
            close(pf);
        }
    }
    unsigned char b = 0;
    send(f->fd, &b, 1, 0);
    b = 1;
    send(f->fd, &b, 1, 0);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------------ */
/* Self-test: a packet sent as the user must come back to us via pf          */
/* ------------------------------------------------------------------------ */

static void self_test_send(void)
{
    if (!opt.use_pf || opt.uid <= 0)
        return;
    pid_t pid = fork();
    if (pid != 0)
        return;
    struct passwd *pw = getpwuid((uid_t)opt.uid);
    if (setgid(pw ? pw->pw_gid : 20) != 0 || setuid((uid_t)opt.uid) != 0)
        _exit(1);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(SELFTEST_PORT)};
    inet_pton(AF_INET, SELFTEST_ADDR, &to.sin_addr);
    sendto(s, "drover-selftest", 15, 0, (struct sockaddr *)&to, sizeof(to));
    _exit(0);
}

/* ------------------------------------------------------------------------ */
/* Main loop                                                                 */
/* ------------------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static int parse_hostport(const char *s, struct sockaddr_in *a)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", s);
    char *c = strrchr(buf, ':');
    if (!c)
        return -1;
    *c = 0;
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)atoi(c + 1));
    return inet_pton(AF_INET, buf, &a->sin_addr) == 1 ? 0 : -1;
}

static void usage(void)
{
    fprintf(stderr, "usage: drover-relay --uid UID [--port N] [--ports \"A:B, C:D\"] [--packet FILE] [--log FILE] [--verbose]\n"
                    "       drover-relay --no-pf --fixed-dest HOST:PORT [--port N] [--log FILE]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--port") && v) opt.port = atoi(argv[++i]);
        else if (!strcmp(a, "--uid") && v) opt.uid = atoi(argv[++i]);
        else if (!strcmp(a, "--packet") && v) opt.packet_path = argv[++i];
        else if (!strcmp(a, "--log") && v) opt.log_path = argv[++i];
        else if (!strcmp(a, "--verbose")) opt.verbose = 1;
        else if (!strcmp(a, "--ports") && v) opt.ports = argv[++i];
        else if (!strcmp(a, "--no-pf")) opt.use_pf = 0;
        else if (!strcmp(a, "--fixed-dest") && v) {
            if (parse_hostport(argv[++i], &opt.fixed_dest))
                usage();
            opt.has_fixed_dest = 1;
        } else if (!strcmp(a, "--version")) {
            printf("drover-relay %s\n", RELAY_VERSION);
            return 0;
        } else
            usage();
    }
    if (strspn(opt.ports, "0123456789:, ") != strlen(opt.ports) || !opt.ports[0])
        usage();
    if (opt.port < 1 || opt.port > 65535 || (opt.use_pf && opt.uid < 1) || (!opt.use_pf && !opt.has_fixed_dest))
        usage();

    if (opt.log_path) {
        logf = fopen(opt.log_path, "a");
        if (logf)
            fchmod(fileno(logf), 0644);
    } else {
        logf = stderr;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    int ls = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in la = {.sin_family = AF_INET, .sin_port = htons((uint16_t)opt.port)};
    la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&la, sizeof(la)) != 0) {
        rlog("cannot listen on 127.0.0.1:%d: %s", opt.port, strerror(errno));
        return 1;
    }
    fcntl(ls, F_SETFL, fcntl(ls, F_GETFL) | O_NONBLOCK);
    int rcv = 1 << 20;
    setsockopt(ls, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));

    rlog("drover-relay %s listening on 127.0.0.1:%d", RELAY_VERSION, opt.port);
    if (opt.use_pf) {
        if (pf_up() != 0) {
            pf_down();
            return 1;
        }
        self_test_send();
    }

    int selftest_ok = 0;
    time_t started = time(NULL);
    unsigned char buf[65536];
    struct pollfd pfds[MAX_FLOWS + 1];
    struct flow *pmap[MAX_FLOWS + 1];

    while (!stop) {
        int n = 0;
        pfds[n].fd = ls;
        pfds[n].events = POLLIN;
        pmap[n++] = NULL;
        for (int i = 0; i < MAX_FLOWS; i++) {
            if (!flows[i].used)
                continue;
            pfds[n].fd = flows[i].fd;
            pfds[n].events = POLLIN;
            pmap[n++] = &flows[i];
        }
        int r = poll(pfds, (nfds_t)n, 1000);
        while (waitpid(-1, NULL, WNOHANG) > 0) {
        }
        time_t now = time(NULL);
        if (opt.use_pf && !selftest_ok && started && now - started >= 5) {
            rlog("self-test FAILED: no redirected packet arrived; pf redirection is not working");
            started = 0; /* report once */
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            for (;;) {
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                ssize_t len = recvfrom(ls, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
                if (len < 0)
                    break;
                struct sockaddr_in dest;
                char a[64], b[64];
                struct flow *known = nl_mode == NL_PFCTL ? find_flow_by_client(&from) : NULL;
                if (known) {
                    dest = known->dest;
                } else if (original_dest(&from, &dest) != 0) {
                    rlog("packet from %s (%zd bytes): original destination unknown (%s)",
                         fmt_addr(&from, a, sizeof(a)), len, strerror(errno));
                    continue;
                }
                char st[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &dest.sin_addr, st, sizeof(st));
                if (!strcmp(st, SELFTEST_ADDR)) {
                    if (!selftest_ok)
                        rlog("self-test ok: pf redirects uid %d's UDP to the relay (%s -> %s)", opt.uid,
                             fmt_addr(&from, a, sizeof(a)), fmt_addr(&dest, b, sizeof(b)));
                    selftest_ok = 1;
                    continue;
                }
                struct flow *f = find_flow(&from, &dest);
                if (!f) {
                    f = new_flow(&from, &dest);
                    if (!f) {
                        rlog("cannot open a socket to %s: %s", fmt_addr(&dest, b, sizeof(b)), strerror(errno));
                        continue;
                    }
                    rlog("flow %s -> %s opened, first packet %zd bytes%s", fmt_addr(&from, a, sizeof(a)),
                         fmt_addr(&dest, b, sizeof(b)), len,
                         len == DISCOVERY_PACKET_LEN ? " (voice IP discovery)" : "");
                    if (len == DISCOVERY_PACKET_LEN) {
                        send_prelude(f);
                        rlog("voice: sent prelude before first packet to %s", fmt_addr(&dest, b, sizeof(b)));
                    }
                }
                f->last = now;
                f->up++;
                if (send(f->fd, buf, (size_t)len, 0) < 0 && opt.verbose)
                    rlog("send to %s failed: %s", fmt_addr(&dest, b, sizeof(b)), strerror(errno));
            }
        }

        for (int i = 1; i < n; i++) {
            struct flow *f = pmap[i];
            if (!(pfds[i].revents & (POLLIN | POLLERR)))
                continue;
            for (;;) {
                ssize_t len = recv(f->fd, buf, sizeof(buf), 0);
                if (len < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK && opt.verbose) {
                        char b[64];
                        rlog("recv from %s: %s", fmt_addr(&f->dest, b, sizeof(b)), strerror(errno));
                    }
                    break;
                }
                if (f->down == 0) {
                    char a[64];
                    rlog("flow -> %s: first reply, %zd bytes", fmt_addr(&f->dest, a, sizeof(a)), len);
                }
                f->down++;
                f->last = now;
                sendto(ls, buf, (size_t)len, 0, (struct sockaddr *)&f->client, sizeof(f->client));
            }
        }

        for (int i = 0; i < MAX_FLOWS; i++)
            if (flows[i].used && now - flows[i].last > FLOW_IDLE_SEC)
                close_flow(&flows[i], "idle");
    }

    rlog("stopping");
    pf_down();
    return 0;
}
