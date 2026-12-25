/*
 * drover-relay: Drover's voice fix for macOS without touching Discord.
 *
 * Discord on macOS can no longer be re-signed for DYLD_INSERT_LIBRARIES: its
 * /Applications bundle is a small updater stub that stops working once its
 * signature changes. So instead of hooking Discord, this daemon sits on the
 * network path, but only for the start of each connection:
 *
 *   1. pf rules (in the anchor "com.apple/drover") hand the first packet of
 *      each UDP connection to a public address on Discord's voice ports
 *      (19294-19344 and 50000-50100; for the user's programs up to 65535, as
 *      Discord documents) to this relay, which asks pf (DIOCNATLOOK) where it was
 *      going.
 *   2. When that packet is 74 bytes (Discord's voice "IP discovery" request),
 *      the relay first sends drover-packet.bin if present, then the bytes 0x00
 *      and 0x01, waits 50 ms, and only then sends the packet. This is what
 *      Drover does on Windows. Other first packets are sent on at once.
 *   3. The relay sends all of that from the program's own address and port,
 *      through a raw socket. A second pf rule opens a state for it, and packets
 *      that match a state are not handed to the relay any more. So already the
 *      first answer goes to Discord itself, and from then on nothing the relay
 *      does (or fails to do) can delay or interrupt a call.
 *
 * That is direct mode. The relay tests it before using it. If it does not work
 * on this Mac, the relay stays in the path and forwards every packet from a port
 * of its own (relay mode).
 *
 * pf rules can disappear while the relay runs (other firewall or VPN programs
 * flush them), and then voice stops connecting. The relay sends itself a test
 * packet every few seconds and loads the rules again when it gets lost.
 *
 *   drover-relay --uid 501 [--mode direct|relay] [--port 7853] [--ports "A:B, ..."]
 *                [--packet FILE] [--log FILE] [--verbose]
 *   drover-relay --no-pf --fixed-dest HOST:PORT ...    (tests: no pf, fixed target)
 *
 * --ports replaces 50000-65535. It has to include 56400-56450, where test packets go.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#define RELAY_VERSION "0.3.0"
#define ANCHOR "com.apple/drover"
#define DEFAULT_PORT 7853
#define LISTENERS 64 /* see pf_rules() */
#define MAX_FLOWS 256
#define FLOW_IDLE_MS 180000
#define DISCOVERY_PACKET_LEN 74
#define PRELUDE_WAIT_MS 50
#define ANSWER_WAIT_MS 1000
#define UNANSWERED_MAX 3
#define QUEUE_MAX 256
#define LOOP_MAX 100
#define PROBE_EVERY_MS 10000
#define WATCH_EVERY_MS 5000
#define QUIET_MS 15000
#define MAX_FILES 1024 /* launchd allows 256 unless asked */
#define MAX_PACKET_FILE 65507
#define MAX_LOG (2 << 20)
/* The UDP ports of Discord's voice servers. Little else sends there (Google Meet does), so the
 * rules for them cover every program. Discord may use DEFAULT_PORTS, too, but so may anyone:
 * there the rules only cover the user's programs. --ports "1:52, 54:65535" widens that. */
#define VOICE_PORTS "19294:19344, 50000:50100"
#define DEFAULT_PORTS "50000:65535"
/* Destinations that are never a voice server: private, loopback, link-local, multicast... */
#define SKIP_NETS                                                                                                  \
    "0.0.0.0/8, 10.0.0.0/8, 100.64.0.0/10, 127.0.0.0/8, 169.254.0.0/16, 172.16.0.0/12, 192.0.0.0/24, "             \
    "192.168.0.0/16, 198.18.0.0/15, 224.0.0.0/3"
#define SELFTEST_ADDR 0xC0000201u /* 192.0.2.1, TEST-NET-1: never routed anywhere */
#define SELFTEST_VOICE_PORT 19294
#define SELFTEST_OTHER_PORT 56400 /* 50000 + 100 * LISTENERS: n ports higher is listener n */
#define SELFTEST_PORTS 51
/* A traffic class, "responsive data", from xnu bsd/sys/socket.h. Not in the public SDK. */
#define SO_TRAFFIC_CLASS 0x1086
#define SO_TC_RD 300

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
    int direct; /* -1: not specified */
    int verbose;
    const char *packet_path;
    const char *log_path;
    const char *ports;             /* pf port list, e.g. "1:52, 54:122", besides VOICE_PORTS */
    struct sockaddr_in fixed_dest; /* tests */
    int has_fixed_dest;
} opt = {.port = DEFAULT_PORT, .uid = -1, .use_pf = 1, .direct = -1, .ports = DEFAULT_PORTS};

struct pkt {
    struct pkt *next;
    size_t len;
    unsigned char data[];
};

/* A program's connection. In direct mode, only its first packets come through the relay. */
struct flow {
    int used;
    struct sockaddr_in client; /* the program's socket, as seen on lo0 */
    struct sockaddr_in dest;   /* where it was sending to */
    int listener;              /* the listener its packets arrive on */
    int fd;                    /* relay mode: our socket towards dest */
    int voice;                 /* started with an IP discovery request */
    unsigned long up, down;    /* packets that came through the relay */
    struct pkt *queue, **queue_end;
    int queued;
    /* times in ms, 0 = not set */
    uint64_t opened, last, sent_at;
    uint64_t hold;      /* the prelude is out; keep the program's packets until then */
    uint64_t answer_by; /* the voice server should have answered by then */
    /* direct mode: the last packets we sent, see looping() */
    struct {
        uint32_t hash;
        uint64_t at;
    } sent[8];
    unsigned nsent;
    int loops, resets;
    /* what becomes of the call, see watch_calls() */
    int watch, judged, quiet;
    unsigned long long seen_up, seen_down, base_up, base_down;
    uint64_t up_at, down_at;
};
static struct flow flows[MAX_FLOWS];

static FILE *log_file;
static int listeners[LISTENERS], nlisteners;
static int direct;     /* direct mode is on */
static int reaches;    /* programs get what we pass on to them, so relay mode can work */
static int unanswered; /* new calls in a row that the voice servers did not answer */
static struct in_addr own_public; /* this Mac's address, if it is a public one */
static int raw_fd = -1; /* direct mode sends through this */
static int pf_fd = -1;
static char pf_token[64];
static volatile sig_atomic_t stop;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void rlog(const char *fmt, ...)
{
    if (!log_file)
        return;
    char ts[32];
    time_t now = time(NULL);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(log_file, "%s [relay] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log_file, fmt, ap);
    va_end(ap);
    fputc('\n', log_file);
    fflush(log_file);
}

static void open_log(void)
{
    if (!opt.log_path) {
        log_file = stderr;
        return;
    }
    struct stat st;
    if (stat(opt.log_path, &st) == 0 && st.st_size > MAX_LOG) {
        char old[1024];
        snprintf(old, sizeof(old), "%s.old", opt.log_path);
        rename(opt.log_path, old);
    }
    log_file = fopen(opt.log_path, "a");
    if (log_file) {
        fchmod(fileno(log_file), 0644);
        fcntl(fileno(log_file), F_SETFD, FD_CLOEXEC);
    }
}

static const char *fmt_addr(const struct sockaddr_in *a, char *buf, size_t n)
{
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    snprintf(buf, n, "%s:%d", ip, ntohs(a->sin_port));
    return buf;
}

/* "10.0.0.5:54286 -> 104.29.146.13:19338", the way pfctl prints a state */
static const char *fmt_pair(const struct sockaddr_in *from, const struct sockaddr_in *to, char *buf, size_t n)
{
    char a[32], b[32];
    snprintf(buf, n, "%s -> %s", fmt_addr(from, a, sizeof(a)), fmt_addr(to, b, sizeof(b)));
    return buf;
}

static void flow_log(const struct flow *f, const char *fmt, ...)
{
    char pair[80], text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    rlog("%s %s: %s", f->voice ? "voice" : "other", fmt_pair(&f->client, &f->dest, pair, sizeof(pair)), text);
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static int in_skip_nets(struct in_addr addr)
{
    char nets[] = SKIP_NETS;
    for (char *t = strtok(nets, ", "); t; t = strtok(NULL, ", ")) {
        char *slash = strchr(t, '/');
        *slash = 0;
        uint32_t mask = 0xffffffffu << (32 - atoi(slash + 1));
        if ((ntohl(addr.s_addr) & mask) == ntohl(inet_addr(t)))
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* pf                                                                        */
/* ------------------------------------------------------------------------ */

/* Runs pfctl with up to four arguments. Feeds `input` to stdin if given and
 * captures the output (with error messages if `errors`). Returns its status. */
static int pfctl(const char *input, char *out, size_t outlen, int errors, const char *a1, const char *a2,
                 const char *a3, const char *a4)
{
    int in[2], o[2];
    if (pipe(in))
        return -1;
    if (pipe(o)) {
        close(in[0]);
        close(in[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        dup2(in[0], 0);
        dup2(o[1], 1);
        dup2(errors ? o[1] : null, 2);
        for (int fd = 3; fd < MAX_FILES; fd++)
            close(fd);
        const char *argv[6] = {"/sbin/pfctl", a1, a2, a3, a4, NULL};
        execv("/sbin/pfctl", (char *const *)argv);
        _exit(127);
    }
    close(in[0]);
    close(o[1]);
    if (pid > 0 && input)
        (void)!write(in[1], input, strlen(input));
    close(in[1]);
    size_t got = 0;
    char sink[512];
    while (pid > 0) {
        int room = out && got + 1 < outlen;
        ssize_t r = read(o[0], room ? out + got : sink, room ? outlen - got - 1 : sizeof(sink));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        if (room)
            got += (size_t)r;
    }
    if (out && outlen)
        out[got] = 0;
    close(o[0]);
    int st = -1;
    if (pid < 0)
        return -1;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/*
 * The rules. The "route-to" ones send programs' packets to lo0, and there the rdr rule
 * turns them over to the relay.
 *
 * In relay mode that goes for every packet: "keep state" repeats the rule for the
 * whole connection.
 *
 * In direct mode they keep no state, so they only apply while pf has none for the
 * connection. The relay's packets open one, and since they come from the program's own
 * address and port, it covers the program's packets too.
 *
 * pf cannot always tell whose packet it is. On macOS 27 it often fails to while any
 * program opens or closes a UDP socket, and then "user = 501" does not match. So on
 * Discord's own ports the rule takes everything that is not known to be root's, and the
 * relay's packets have a mark (see mark_socket) that the last rule goes by.
 *
 * pf cannot redirect two connections of one socket to the same listener at the same
 * time (their states would look alike), so it spreads them over many.
 */
static void pf_rules(char *rules, size_t n)
{
    const char *match = "inet proto udp from any to ! <drover_skip> port", *state = direct ? "no" : "keep";
    char own[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &own_public, own, sizeof(own));
    int len = snprintf(rules, n,
                       "table <drover_skip> const { " SKIP_NETS "%s%s }\n"
                       "rdr pass on lo0 %s { " VOICE_PORTS ", %s } -> 127.0.0.1 port %d:%d\n",
                       own_public.s_addr ? ", " : "", own_public.s_addr ? own : "", match, opt.ports, opt.port,
                       opt.port + nlisteners - 1);
    snprintf(rules + len, n - (size_t)len,
             "pass out on ! lo0 route-to (lo0 127.0.0.1) %s { %s } user %d %s state\n"
             "pass out on ! lo0 route-to (lo0 127.0.0.1) %s { " VOICE_PORTS " } user != 0 %s state\n"
             "pass out on ! lo0 %s { " VOICE_PORTS ", %s } sc rd %s state\n",
             match, opt.ports, opt.uid, state, match, state, match, opt.ports, direct ? "keep" : "no");
}

/* Makes pf forget what it does with packets from this Mac to dest. States outlive
 * their rules. */
static void pf_forget(const struct sockaddr_in *client, const struct sockaddr_in *dest)
{
    char from[INET_ADDRSTRLEN], to[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &client->sin_addr, from, sizeof(from));
    inet_ntop(AF_INET, &dest->sin_addr, to, sizeof(to));
    if (opt.use_pf)
        pfctl(NULL, NULL, 0, 0, "-k", from, "-k", to);
}

static char pf_states[1 << 21]; /* enough for the 10000 that pf keeps at most */
static uint64_t pf_states_at;

static void read_states(uint64_t now)
{
    pfctl(NULL, pf_states, sizeof(pf_states), 0, "-v", "-s", "state", NULL);
    pf_states_at = now;
}

/* How many packets has pf seen from one address to the other, and back?
 *   ALL udp 10.0.0.5:54286 -> 104.29.146.13:19338       MULTIPLE:MULTIPLE
 *      age 00:00:34, expires in 00:00:59, 97:638 pkts, 12345:67890 bytes, rule 1
 * -1 if it did not know the connection at the last read_states(). */
static int pf_counters(const struct sockaddr_in *from, const struct sockaddr_in *to, unsigned long long *up,
                       unsigned long long *down)
{
    char want[80], line[256];
    size_t n = strlen(fmt_pair(from, to, want, sizeof(want)));
    for (const char *s = pf_states; (s = strstr(s, want)); s += n) {
        if ((s > pf_states && s[-1] != ' ') || (s[n] != ' ' && s[n] != '\n'))
            continue;
        const char *next = strchr(s, '\n');
        if (!next)
            return -1;
        snprintf(line, sizeof(line), "%.*s", (int)strcspn(next + 1, "\n"), next + 1);
        char *pkts = strstr(line, " pkts");
        if (!pkts)
            return -1;
        while (pkts > line && strchr("0123456789:", pkts[-1]))
            pkts--;
        return sscanf(pkts, "%llu:%llu", up, down) == 2 ? 0 : -1;
    }
    return -1;
}

static void pf_down(void)
{
    if (!opt.use_pf)
        return;
    pfctl(NULL, NULL, 0, 0, "-a", ANCHOR, "-F", "all");
    if (pf_token[0])
        pfctl(NULL, NULL, 0, 0, "-X", pf_token, NULL, NULL);
    pf_token[0] = 0;
    rlog("pf rules removed");
}

static int pf_load(void)
{
    static char out[1 << 16];
    /* The anchor only runs if the main ruleset references com.apple/'*'. */
    int found = 0, empty = 1;
    pfctl(NULL, out, sizeof(out), 0, "-s", "nat", NULL, NULL);
    found += strstr(out, "rdr-anchor \"com.apple/*\"") != NULL;
    empty &= !out[strspn(out, " \r\n")];
    pfctl(NULL, out, sizeof(out), 0, "-s", "rules", NULL, NULL);
    for (char *l = out; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (!strncmp(l, "anchor \"com.apple/*\"", 20)) {
            found++;
            break;
        }
    empty &= !out[strspn(out, " \r\n")];
    if (found < 2 && empty) {
        rlog("pf has no rules; loading /etc/pf.conf");
        pfctl(NULL, out, sizeof(out), 1, "-f", "/etc/pf.conf", NULL, NULL);
    } else if (found < 2) {
        /* Not ours to overwrite: this may be a VPN's kill switch. */
        rlog("another program has replaced this Mac's pf rules, and the new ones leave out \"com.apple/*\"");
    }

    char rules[4096];
    pf_rules(rules, sizeof(rules));
    if (pfctl(rules, out, sizeof(out), 1, "-a", ANCHOR, "-f", "-") != 0) {
        rlog("pfctl could not load the rules: %s", out);
        return -1;
    }
    /* Take the new reference before giving up the old one, so pf stays on. */
    char old[sizeof(pf_token)];
    memcpy(old, pf_token, sizeof(old));
    pfctl(NULL, out, sizeof(out), 1, "-E", NULL, NULL, NULL);
    char *t = strstr(out, "Token : ");
    if (t) {
        snprintf(pf_token, sizeof(pf_token), "%s", t + 8);
        pf_token[strcspn(pf_token, " \r\n")] = 0;
        /* Switching pf off voids all references, and then a new one can be the same again. */
        if (old[0] && strcmp(old, pf_token))
            pfctl(NULL, NULL, 0, 0, "-X", old, NULL, NULL);
    }
    rlog("pf rules loaded in anchor %s for uid %d (%s mode)", ANCHOR, opt.uid, direct ? "direct" : "relay");

    if (pf_fd < 0)
        pf_fd = open("/dev/pf", O_RDONLY | O_CLOEXEC);
    if (pf_fd < 0) {
        rlog("cannot open /dev/pf: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* What the relay passes on to a program goes through lo0, too. The rdr rule must not
 * catch that, so if this Mac has a public address, it belongs in <drover_skip>. */
static void learn_address(struct in_addr a)
{
    if (in_skip_nets(a) || a.s_addr == own_public.s_addr)
        return;
    own_public = a;
    rlog("this Mac has a public address");
    pf_load();
}

/* How we learn a packet's original destination. NL_UNKNOWN until it works once. */
enum { NL_UNKNOWN, NL_IOCTL, NL_PFCTL };
static int nl_mode = NL_UNKNOWN;
static int nl_variant;
static int nl_reported;

#if defined(__APPLE__)
static int natlook_ioctl(const struct sockaddr_in *client, int port, int variant, struct sockaddr_in *dest)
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
    nl.dxport.port = htons((uint16_t)port);
    if (ioctl(pf_fd, DIOCNATLOOK, &nl) != 0)
        return -1;
    memset(dest, 0, sizeof(*dest));
    dest->sin_family = AF_INET;
    dest->sin_addr = nl.rdaddr.pfa.v4;
    dest->sin_port = nl.rdxport.port;
    return dest->sin_addr.s_addr && dest->sin_port ? 0 : -1;
}

/* Fallback: find the rdr state in `pfctl -s state`. A line looks like
 *   ALL udp 127.0.0.1:7853 (192.0.2.1:50000) <- 10.10.0.5:52956       NO_TRAFFIC:SINGLE
 * Any addr:port on a line that has both the client and our listener, and is
 * neither of them, is the original destination. */
static int natlook_pfctl(const struct sockaddr_in *client, int port, struct sockaddr_in *dest)
{
    static char out[1 << 20];
    char cl[64], me[64];
    fmt_addr(client, cl, sizeof(cl));
    snprintf(me, sizeof(me), "127.0.0.1:%d", port);
    pfctl(NULL, out, sizeof(out), 0, "-s", "state", NULL, NULL);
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
#endif

/* Where was this packet from `client`, redirected to our `port`, really going? */
static int original_dest(const struct sockaddr_in *client, int port, struct sockaddr_in *dest)
{
    if (opt.has_fixed_dest) {
        *dest = opt.fixed_dest;
        return 0;
    }
#if defined(__APPLE__)
    if (nl_mode == NL_IOCTL)
        return natlook_ioctl(client, port, nl_variant, dest);
    if (nl_mode == NL_UNKNOWN) {
        char errs[128] = "";
        for (int v = 0; v <= 4; v++) {
            if (natlook_ioctl(client, port, v, dest) == 0) {
                nl_mode = NL_IOCTL;
                nl_variant = v;
                rlog("original destinations come from DIOCNATLOOK (proto_variant %d)", v);
                return 0;
            }
            size_t l = strlen(errs);
            snprintf(errs + l, sizeof(errs) - l, " v%d=%d", v, errno);
        }
        if (natlook_pfctl(client, port, dest) == 0) {
            nl_mode = NL_PFCTL;
            rlog("DIOCNATLOOK failed (errno%s); original destinations come from pfctl -s state", errs);
            return 0;
        }
        if (!nl_reported++) {
            rlog("DIOCNATLOOK failed (errno%s) and pfctl -s state has no match; states:", errs);
            char out[4096];
            pfctl(NULL, out, sizeof(out), 0, "-s", "state", NULL, NULL);
            rlog("%s", out);
        }
        errno = ENOENT;
        return -1;
    }
    return natlook_pfctl(client, port, dest);
#else
    (void)client;
    (void)port;
    (void)dest;
    (void)nl_variant;
    (void)nl_reported;
    errno = ENOTSUP;
    return -1;
#endif
}

/* ------------------------------------------------------------------------ */
/* Sockets towards the voice server                                          */
/* ------------------------------------------------------------------------ */

static int new_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
    return fd;
}

/* Marks what the socket sends for the rules, see pf_rules(). The mark stays on this Mac. */
static void mark_socket(int fd)
{
#if defined(__APPLE__)
    int class = SO_TC_RD;
    setsockopt(fd, SOL_SOCKET, SO_TRAFFIC_CLASS, &class, sizeof(class));
#else
    (void)fd;
#endif
}

static int open_raw(void)
{
    int on = 1, size = 1 << 17;
    raw_fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
    if (raw_fd < 0 || setsockopt(raw_fd, IPPROTO_IP, IP_HDRINCL, &on, sizeof(on)))
        return -1;
    fcntl(raw_fd, F_SETFD, FD_CLOEXEC);
    fcntl(raw_fd, F_SETFL, fcntl(raw_fd, F_GETFL) | O_NONBLOCK);
    setsockopt(raw_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    mark_socket(raw_fd);
    return 0;
}

static uint32_t add_words(uint32_t sum, const void *data, size_t len)
{
    const unsigned char *p = data;
    for (; len > 1; p += 2, len -= 2)
        sum += (uint32_t)p[0] << 8 | p[1];
    return len ? sum + ((uint32_t)p[0] << 8) : sum;
}

/* Sends a packet from another program's address and port. This does not touch the
 * program's port: a second socket there would get answers that belong to the program.
 * macOS's traceroute sends its packets this way, too. */
static int send_as(const struct sockaddr_in *from, const struct sockaddr_in *to, const void *data, size_t len, int ttl)
{
    struct {
        struct ip ip;
        uint16_t udp[4]; /* source port, destination port, length, checksum */
    } h;
    if (len > 65535 - sizeof(h)) {
        errno = EMSGSIZE;
        return -1;
    }
    memset(&h, 0, sizeof(h));
    h.ip.ip_v = 4;
    h.ip.ip_hl = sizeof(h.ip) / 4;
    h.ip.ip_len = (uint16_t)(sizeof(h) + len); /* macOS wants host byte order, and Linux does not care */
    h.ip.ip_ttl = (uint8_t)ttl;
    h.ip.ip_p = IPPROTO_UDP;
    h.ip.ip_src = from->sin_addr;
    h.ip.ip_dst = to->sin_addr;
    h.udp[0] = from->sin_port;
    h.udp[1] = to->sin_port;
    h.udp[2] = htons((uint16_t)(sizeof(h.udp) + len));
    /* the checksum also covers the protocol, the addresses and, once more, the length */
    uint32_t sum = add_words(IPPROTO_UDP + ntohs(h.udp[2]), &h.ip.ip_src, sizeof(h.ip.ip_src));
    sum = add_words(sum, &h.ip.ip_dst, sizeof(h.ip.ip_dst));
    sum = add_words(add_words(sum, h.udp, sizeof(h.udp)), data, len);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    h.udp[3] = htons(sum == 0xffff ? 0xffff : (uint16_t)~sum); /* 0 means "no checksum" */

    struct sockaddr_in dest = *to;
    struct iovec parts[2] = {{&h, sizeof(h)}, {(void *)(uintptr_t)data, len}};
    struct msghdr msg = {.msg_name = &dest, .msg_namelen = sizeof(dest), .msg_iov = parts, .msg_iovlen = 2};
    return sendmsg(raw_fd, &msg, 0) < 0 ? -1 : 0;
}

/* ------------------------------------------------------------------------ */
/* Flows                                                                     */
/* ------------------------------------------------------------------------ */

static void use_mode(int want_direct, const char *why);

static struct flow *find_flow_by_client(const struct sockaddr_in *client, int listener)
{
    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used && flows[i].listener == listener && same_addr(&flows[i].client, client))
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

static void close_flow(struct flow *f)
{
    for (struct pkt *p = f->queue, *next; p; p = next) {
        next = p->next;
        free(p);
    }
    if (f->fd >= 0)
        close(f->fd);
    memset(f, 0, sizeof(*f));
    f->fd = -1;
}

/* A free slot, or the one that has been idle longest; calls go last. */
static struct flow *free_flow(void)
{
    struct flow *oldest = NULL;
    for (int i = 0; i < MAX_FLOWS; i++) {
        struct flow *f = &flows[i];
        if (!f->used)
            return f;
        if (!oldest || f->voice < oldest->voice || (f->voice == oldest->voice && f->last < oldest->last))
            oldest = f;
    }
    close_flow(oldest);
    return oldest;
}

static uint32_t hash(const void *data, size_t len)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++)
        h = (h ^ ((const unsigned char *)data)[i]) * 16777619u;
    return h;
}

/* Did pf send us our own packet? Counts how often that happens in a row. */
static int looping(struct flow *f, const void *data, size_t len, uint64_t now)
{
    uint32_t h = hash(data, len);
    int ours = 0;
    for (int i = 0; i < 8; i++)
        ours |= f->sent[i].at && f->sent[i].hash == h && now - f->sent[i].at < 200;
    f->loops = ours ? f->loops + 1 : 0;
    return f->loops;
}

static void send_up(struct flow *f, const void *data, size_t len)
{
    ssize_t r;
    if (direct) {
        f->sent[f->nsent % 8].hash = hash(data, len);
        f->sent[f->nsent++ % 8].at = now_ms();
        r = send_as(&f->client, &f->dest, data, len, IPDEFTTL);
    } else {
        r = sendto(f->fd, data, len, 0, (struct sockaddr *)&f->dest, sizeof(f->dest));
    }
    if (r < 0 && opt.verbose)
        flow_log(f, "send failed: %s", strerror(errno));
}

/* pf makes this come from dest. */
static ssize_t send_down(int listener, const struct sockaddr_in *client, const void *data, size_t len)
{
    return sendto(listeners[listener], data, len, 0, (const struct sockaddr *)client, sizeof(*client));
}

/* Relay mode: passes on what the server sent us. */
static void from_server(struct flow *f)
{
    static unsigned char buf[65536];
    for (int n = 0; n < 256; n++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        ssize_t len = recvfrom(f->fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (len < 0)
            break;
        if (!same_addr(&from, &f->dest))
            continue;
        f->last = now_ms();
        unanswered = 0;
        if (f->answer_by) {
            f->answer_by = 0;
            f->watch = 1;
            flow_log(f, "the server answered in %llu ms", (unsigned long long)(f->last - f->sent_at));
        }
        f->down++;
        send_down(f->listener, &f->client, buf, (size_t)len);
    }
}

static void send_prelude(struct flow *f)
{
    if (opt.packet_path && opt.packet_path[0]) {
        int file = open(opt.packet_path, O_RDONLY | O_CLOEXEC);
        if (file >= 0) {
            unsigned char *data = malloc(MAX_PACKET_FILE);
            if (data) {
                ssize_t n = read(file, data, MAX_PACKET_FILE);
                if (n > 0)
                    send_up(f, data, (size_t)n);
                free(data);
            }
            close(file);
        }
    }
    send_up(f, "\0", 1);
    send_up(f, "\1", 1);
}

static struct flow *new_flow(const struct sockaddr_in *client, const struct sockaddr_in *dest, int listener,
                             size_t first_len, uint64_t now)
{
    struct flow *f = free_flow();
    f->client = *client;
    f->dest = *dest;
    f->listener = listener;
    f->queue_end = &f->queue;
    f->opened = f->last = now;
    f->voice = first_len == DISCOVERY_PACKET_LEN;
    if (!direct) {
        /* Not connected: macOS drops everything a connected UDP socket sends while
         * the network is congested. */
        f->fd = new_socket();
        if (f->fd < 0) {
            flow_log(f, "cannot open a socket: %s", strerror(errno));
            return NULL;
        }
        mark_socket(f->fd);
    }
    f->used = 1;
    if (f->voice) {
        send_prelude(f);
        f->hold = now + PRELUDE_WAIT_MS;
        flow_log(f, "opening, sent prelude before the first packet");
    } else if (opt.verbose) {
        flow_log(f, "first packet %zu bytes", first_len);
    }
    return f;
}

static void from_program(struct flow *f, const unsigned char *data, size_t len, uint64_t now)
{
    if (direct && looping(f, data, len, now)) {
        if (f->loops == 1 && opt.verbose)
            flow_log(f, "pf sent us our own packet");
        if (f->loops >= LOOP_MAX) {
            /* pf still has a state for this connection from relay mode, or from an older
             * version, that sends everything here. If it is not that, give up. */
            pf_forget(&f->client, &f->dest);
            f->loops = 0;
            if (++f->resets == 3)
                use_mode(0, "pf sends the relay's own packets back to it");
            return;
        }
        if (f->hold) { /* pf did not recognize it, see pf_rules(). Try again. */
            send_up(f, data, len);
            return;
        }
    }
    f->up++;
    f->last = now;
    if (f->hold) {
        struct pkt *p = f->queued < QUEUE_MAX ? malloc(sizeof(*p) + len) : NULL;
        if (p) {
            p->next = NULL;
            p->len = len;
            memcpy(p->data, data, len);
            *f->queue_end = p;
            f->queue_end = &p->next;
            f->queued++;
        }
        return;
    }
    send_up(f, data, len);
}

static void end_hold(struct flow *f, uint64_t now)
{
    struct pkt *p = f->queue, *next;
    f->hold = 0;
    f->queue = NULL;
    f->queue_end = &f->queue;
    f->queued = 0;
    f->sent_at = f->up_at = f->down_at = now;
    f->answer_by = now + ANSWER_WAIT_MS;
    for (; p; p = next) {
        next = p->next;
        send_up(f, p->data, p->len);
        free(p);
    }
}

/* Is there a call that works? */
static int hearing(uint64_t now)
{
    for (int i = 0; i < MAX_FLOWS; i++) {
        struct flow *f = &flows[i];
        if (f->used && f->watch && f->base_down + f->seen_down > 10 && now - f->down_at < 2 * WATCH_EVERY_MS)
            return 1;
    }
    return 0;
}

/* Did the server answer? Only pf knows about calls that go direct. */
static void check_answer(struct flow *f, uint64_t now)
{
    unsigned long long up, down;
    f->answer_by = 0;
    f->watch = 1;
    if (direct) {
        if (now - pf_states_at >= 100) /* new calls come in bursts */
            read_states(now);
        if (pf_counters(&f->client, &f->dest, &up, &down) == 0 && down > 0) {
            flow_log(f, "the server answered, the call goes direct");
            unanswered = 0;
            return;
        }
    }
    flow_log(f, "no answer from the server in %d ms", ANSWER_WAIT_MS);
    /* Discord's servers always answer. Maybe this network prefers the other mode. */
    if (++unanswered >= UNANSWERED_MAX && opt.use_pf && opt.direct < 0 && (!direct || reaches) && !hearing(now))
        use_mode(!direct, "the voice servers do not answer");
}

/* ------------------------------------------------------------------------ */
/* What becomes of the calls                                                 */
/* ------------------------------------------------------------------------ */

static int watching(void)
{
    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used && flows[i].watch)
            return 1;
    return 0;
}

/* Logs how each call went. When it goes direct, the relay does not see it, but pf
 * counts its packets. */
static void watch_calls(uint64_t now)
{
    static int silent;
    if (direct)
        read_states(now);
    for (int i = 0; i < MAX_FLOWS; i++) {
        struct flow *f = &flows[i];
        if (!f->used || !f->watch)
            continue;
        unsigned long long up = f->up, down = f->down;
        if (direct && pf_counters(&f->client, &f->dest, &up, &down)) {
            up = f->seen_up;
            down = f->seen_down;
        }
        if (up < f->seen_up || down < f->seen_down) { /* pf started over */
            f->base_up += f->seen_up;
            f->base_down += f->seen_down;
            f->up_at = f->down_at = now;
        }
        if (up != f->seen_up)
            f->up_at = now;
        if (down != f->seen_down) {
            if (f->quiet)
                flow_log(f, "the server is back after %llu s", (unsigned long long)(now - f->down_at) / 1000);
            f->quiet = 0;
            f->down_at = now;
        }
        f->seen_up = up;
        f->seen_down = down;
        up += f->base_up;
        down += f->base_down;

        /* Discord talks but hears next to nothing: maybe direct mode does not work here,
         * whatever the self-test says. */
        if (direct && !f->judged && now - f->opened >= 8000) {
            f->judged = 1;
            if (down > 2) {
                silent = 0;
            } else if (up >= 100) {
                flow_log(f, "%llu packets sent, but only %llu came back", up, down);
                if (++silent >= 2 && reaches) {
                    use_mode(0, "calls that go direct stay silent");
                    return;
                }
            }
        }

        uint64_t end = f->up_at > f->down_at ? f->up_at : f->down_at;
        if (now - end >= QUIET_MS) {
            /* Discord also opens spare connections that it never uses. */
            if (down > 10)
                flow_log(f, "ended after %llu:%02llu min, %llu packets sent and %llu received",
                         (unsigned long long)(end - f->opened) / 60000,
                         (unsigned long long)(end - f->opened) / 1000 % 60, up, down);
            f->watch = 0;
            f->last = now;
        } else if (!f->quiet && down > 10 && now - f->down_at >= QUIET_MS) {
            f->quiet = 1;
            flow_log(f, "nothing from the server for %d s, though Discord keeps sending", QUIET_MS / 1000);
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Self-test: a packet sent as the user must come back to us through pf      */
/* ------------------------------------------------------------------------ */

enum { P_WAIT, P_REDIRECT, P_DIRECT };
static struct {
    int fd;       /* a UDP socket that belongs to the user, like Discord's */
    int step;
    uint64_t due; /* P_WAIT: send the next test packet; otherwise: stop waiting for it */
    struct sockaddr_in from, to;
    unsigned count;
    int misses, repairs, failures;
    int redirect_ok, direct_ok;
    int offline;
} probe = {.fd = -1};

/* Opens a socket as the user, so that pf treats its packets like Discord's. */
static int user_socket(void)
{
    int fd = -1, one = 1;
    if (seteuid((uid_t)opt.uid) == 0)
        fd = new_socket();
    if (seteuid(0) != 0)
        exit(1);
    if (fd >= 0)
        setsockopt(fd, IPPROTO_IP, IP_TTL, &one, sizeof(one)); /* no farther than the router */
    return fd;
}

static void probe_wait(uint64_t until)
{
    probe.step = P_WAIT;
    probe.due = until;
}

static void probe_send(uint64_t now)
{
    /* The two rules take turns. Another port each time: a state from last time must not
     * stand in for them. And another listener, see pf_rules(). */
    unsigned n = probe.count++;
    memset(&probe.to, 0, sizeof(probe.to));
    probe.to.sin_family = AF_INET;
    probe.to.sin_addr.s_addr = htonl(SELFTEST_ADDR);
    probe.to.sin_port = htons((uint16_t)((n % 2 ? SELFTEST_OTHER_PORT : SELFTEST_VOICE_PORT) + n % SELFTEST_PORTS));
    if (sendto(probe.fd, "", 1, 0, (struct sockaddr *)&probe.to, sizeof(probe.to)) < 0) {
        if (!probe.offline++)
            rlog("no network connection (%s); the self-test waits for one", strerror(errno));
        probe_wait(now + 5000);
        return;
    }
    probe.offline = 0;
    probe.step = P_REDIRECT;
    probe.due = now + 1000;
}

static void ready(uint64_t now)
{
    rlog("ready: %s", direct ? "calls go directly to the voice server" : "calls pass through the relay");
    probe.misses = probe.repairs = probe.failures = 0;
    probe_wait(now + PROBE_EVERY_MS);
}

/* Direct mode does not work here, unless the network was just changing. */
static void direct_failed(const char *why, uint64_t now)
{
    if (++probe.failures == 3)
        use_mode(0, why);
    else
        probe_wait(now + 1000);
}

/* Passes something on to the test socket, as if the server had sent it. */
static int answer_arrives(int listener)
{
    char c;
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    while (recv(probe.fd, &c, 1, 0) >= 0) {
    }
    send_down(listener, &probe.from, "", 1);
    struct pollfd p = {.fd = probe.fd, .events = POLLIN};
    return poll(&p, 1, 500) == 1 && recvfrom(probe.fd, &c, 1, 0, (struct sockaddr *)&from, &fl) >= 0 &&
           same_addr(&from, &probe.to);
}

/* Opens a connection for the test socket the way we do for a call. */
static void probe_direct(uint64_t now)
{
    if (send_as(&probe.from, &probe.to, "", 1, 1)) { /* no farther than the router */
        char why[128];
        snprintf(why, sizeof(why), "cannot send packets for other programs: %s", strerror(errno));
        direct_failed(why, now);
        return;
    }
    /* From now on, pf must not send us its packets any more. */
    if (sendto(probe.fd, "", 1, 0, (struct sockaddr *)&probe.to, sizeof(probe.to)) < 0) {
        probe_wait(now + 1000);
        return;
    }
    probe.step = P_DIRECT;
    probe.due = now_ms() + 300;
}

/* A test packet reached the relay. */
static void probe_arrived(int listener, const struct sockaddr_in *from, const struct sockaddr_in *to, uint64_t now)
{
    if (probe.step == P_WAIT || to->sin_port != probe.to.sin_port)
        return; /* late */
    if (probe.step == P_DIRECT) {
        direct_failed("pf keeps sending connections to the relay", now);
        return;
    }
    int first = !probe.redirect_ok, moved = !first && probe.from.sin_addr.s_addr != from->sin_addr.s_addr;
    probe.from = *from;
    if (first) {
        char pair[80];
        rlog("self-test ok: pf redirects uid %d's UDP to the relay (%s)", opt.uid,
             fmt_pair(from, to, pair, sizeof(pair)));
    }
    if (moved)
        rlog("this Mac has another address now: %s", inet_ntoa(from->sin_addr));
    learn_address(from->sin_addr);
    if (first || moved) {
        /* That goes through lo0. With a VPN, the Mac's own address may not lead there.
         * Direct mode works all the same. */
        reaches = answer_arrives(listener);
        if (!reaches)
            rlog("programs do not get what the relay passes on to them (is a VPN on?)%s",
                 direct ? "; direct mode does not need that" : "");
    }
    if (moved && !direct && opt.direct < 0) {
        use_mode(1, "it may work on this network");
        return;
    }
    probe.redirect_ok = 1;
    probe.misses = 0;
    if (direct && !probe.direct_ok)
        probe_direct(now);
    else if (first || probe.repairs)
        ready(now);
    else
        probe_wait(now + PROBE_EVERY_MS);
}

static void probe_timer(uint64_t now)
{
    if (probe.step == P_WAIT) {
        probe_send(now);
    } else if (probe.step == P_DIRECT) {
        /* It did not come here. pf should have let both packets out. */
        unsigned long long up, down;
        read_states(now);
        if (pf_counters(&probe.from, &probe.to, &up, &down) == 0 && up < 2) {
            direct_failed("pf does not let connections continue without the relay", now);
            return;
        }
        probe.direct_ok = 1;
        ready(now);
    } else if (++probe.misses < 3) {
        probe_send(now);
    } else {
        if (!probe.repairs && !probe.redirect_ok)
            rlog("self-test FAILED: no redirected packet arrived; pf redirection is not working");
        else if (!probe.repairs)
            rlog("pf stopped redirecting voice packets (something changed its rules or switched it off); "
                 "loading the rules again");
        pf_load();
        probe.misses = 0;
        probe.direct_ok = 0;
        /* Test again at once, then after 10, 20, 40... s, up to about 10 minutes. */
        probe_wait(now + (probe.repairs ? (uint64_t)5000 << (probe.repairs < 7 ? probe.repairs : 7) : 0));
        probe.repairs++;
    }
}

static void use_mode(int want_direct, const char *why)
{
    direct = want_direct;
    rlog("switching to %s mode: %s", direct ? "direct" : "relay", why);
    for (int i = 0; i < MAX_FLOWS; i++)
        if (flows[i].used)
            close_flow(&flows[i]);
    pf_load();
    probe.redirect_ok = probe.direct_ok = probe.misses = probe.repairs = probe.failures = 0;
    unanswered = 0;
    probe_wait(now_ms());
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

/* Listens on `want` ports in a row, starting at `port`. */
static int listen_on(int port, int want)
{
    for (nlisteners = 0; nlisteners < want; nlisteners++) {
        int fd = new_socket(), rcv = 1 << 20;
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)(port + nlisteners))};
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
            int e = errno;
            if (fd >= 0)
                close(fd);
            while (nlisteners > 0)
                close(listeners[--nlisteners]);
            errno = e;
            return -1;
        }
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        listeners[nlisteners] = fd;
    }
    opt.port = port;
    return 0;
}

static void from_listener(int l)
{
    static unsigned char buf[65536];
    static uint64_t complained;
    for (int i = 0; i < 256; i++) {
        struct sockaddr_in from, dest;
        socklen_t fl = sizeof(from);
        ssize_t len = recvfrom(listeners[l], buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (len < 0)
            return;
        uint64_t now = now_ms();
        /* Asking pfctl takes too long to do it for every packet of a call. */
        struct flow *f = nl_mode == NL_PFCTL && !direct ? find_flow_by_client(&from, l) : NULL;
        if (!f) {
            if (original_dest(&from, opt.port + l, &dest) != 0) {
                char a[32];
                if (!complained || now - complained > 10000)
                    rlog("packet from %s (%zd bytes): original destination unknown (%s)",
                         fmt_addr(&from, a, sizeof(a)), len, strerror(errno));
                complained = now;
                continue;
            }
            if (opt.use_pf && dest.sin_addr.s_addr == htonl(SELFTEST_ADDR)) {
                probe_arrived(l, &from, &dest, now);
                continue;
            }
            if (find_flow(&dest, &from)) { /* our own answer to a program came back */
                learn_address(dest.sin_addr);
                continue;
            }
            f = find_flow(&from, &dest);
        }
        if (f && direct && !f->hold && len == DISCOVERY_PACKET_LEN) {
            /* pf has forgotten the connection, so the network may have, too. */
            close_flow(f);
            f = NULL;
        }
        if (!f)
            f = new_flow(&from, &dest, l, (size_t)len, now);
        if (f) {
            f->listener = l;
            from_program(f, buf, (size_t)len, now);
        }
    }
}

/* Does what is due and returns when to do that next. */
static uint64_t timers(uint64_t now)
{
    static uint64_t next_watch;
    uint64_t due = now + 60000;
#define SOONER(t)                                                                                                  \
    do {                                                                                                           \
        if ((t) < due)                                                                                             \
            due = (t);                                                                                             \
    } while (0)
    for (int i = 0; i < MAX_FLOWS; i++) {
        struct flow *f = &flows[i];
        if (!f->used)
            continue;
        if (f->hold && now >= f->hold)
            end_hold(f, now);
        if (f->answer_by && now >= f->answer_by)
            check_answer(f, now);
        if (!f->used)
            continue;
        if (!f->watch && now - f->last >= FLOW_IDLE_MS) {
            close_flow(f);
            continue;
        }
        if (f->hold)
            SOONER(f->hold);
        if (f->answer_by)
            SOONER(f->answer_by);
        if (!f->watch)
            SOONER(f->last + FLOW_IDLE_MS);
    }
    if (watching()) {
        if (now >= next_watch) {
            watch_calls(now);
            next_watch = now + WATCH_EVERY_MS;
        }
        SOONER(next_watch);
    }
    if (probe.fd >= 0) {
        if (now >= probe.due)
            probe_timer(now);
        SOONER(probe.due);
    }
#undef SOONER
    return due;
}

static void usage(void)
{
    fprintf(stderr, "usage: drover-relay --uid UID [--mode direct|relay] [--port N] [--ports \"A:B, C:D\"]\n"
                    "                    [--packet FILE] [--log FILE] [--verbose]\n"
                    "       drover-relay --no-pf --fixed-dest HOST:PORT [--mode direct|relay] [--port N] ...\n");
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
        else if (!strcmp(a, "--mode") && v && (!strcmp(v, "direct") || !strcmp(v, "relay")))
            opt.direct = !strcmp(argv[++i], "direct");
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
    int want = opt.use_pf ? LISTENERS : 1;
    if (strspn(opt.ports, "0123456789:, ") != strlen(opt.ports) || !opt.ports[0])
        usage();
    if (opt.port < 1 || opt.port > 65536 - want || (opt.use_pf && opt.uid < 1) ||
        (!opt.use_pf && !opt.has_fixed_dest))
        usage();
    direct = opt.direct < 0 ? opt.use_pf : opt.direct;

    open_log();
    struct rlimit files;
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < MAX_FILES) {
        files.rlim_cur = MAX_FILES;
        setrlimit(RLIMIT_NOFILE, &files);
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (int i = 0; i < MAX_FLOWS; i++)
        flows[i].fd = -1;

    /* If another program has one of the ports, try 10000 higher. */
    int port = opt.port;
    while (listen_on(port, want)) {
        rlog("cannot listen on 127.0.0.1:%d-%d: %s", port, port + want - 1, strerror(errno));
        port += 10000;
        if (!opt.use_pf || port > 65536 - want)
            return 1;
    }
    if (direct && open_raw()) {
        rlog("no direct mode, because the relay cannot open a raw socket: %s", strerror(errno));
        direct = opt.direct = 0;
    }
    rlog("drover-relay %s listening on 127.0.0.1:%d", RELAY_VERSION, opt.port);

    if (opt.use_pf) {
        probe.fd = user_socket();
        if (probe.fd < 0)
            rlog("cannot open a socket as uid %d, so there is no self-test: %s", opt.uid, strerror(errno));
        if (pf_load() && direct) {
            direct = 0;
            pf_load();
        }
        if (pf_fd < 0) {
            pf_down();
            return 1;
        }
    }

    struct pollfd pfds[LISTENERS + MAX_FLOWS];
    int flow_of[LISTENERS + MAX_FLOWS];
    while (!stop) {
        uint64_t now = now_ms(), due = timers(now);
        int n = 0;
        for (; n < nlisteners; n++)
            pfds[n] = (struct pollfd){.fd = listeners[n], .events = POLLIN};
        for (int i = 0; i < MAX_FLOWS; i++)
            if (flows[i].used && flows[i].fd >= 0 && !flows[i].hold) {
                flow_of[n] = i;
                pfds[n++] = (struct pollfd){.fd = flows[i].fd, .events = POLLIN};
            }
        now = now_ms();
        if (poll(pfds, (nfds_t)n, due > now ? (int)(due - now) : 0) < 0) {
            if (errno == EINTR)
                continue;
            rlog("poll: %s", strerror(errno));
            break;
        }
        for (int i = nlisteners; i < n; i++) {
            struct flow *f = &flows[flow_of[i]];
            if (pfds[i].revents && f->used && f->fd == pfds[i].fd)
                from_server(f);
        }
        for (int i = 0; i < nlisteners; i++)
            if (pfds[i].revents)
                from_listener(i);
    }

    rlog("stopping");
    pf_down();
    return 0;
}
