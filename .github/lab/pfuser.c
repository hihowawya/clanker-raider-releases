/* Which owner does pf see for the first packet of a new UDP socket?
 *
 *   sudo ./pfuser UID
 *
 * A process of UID opens sockets and sends one packet from each, while a process
 * of root does what drover-relay does. Rules with and without "user" count the
 * packets. They go to 192.0.2.1 (documentation only) with TTL 1. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define N 4000
static struct sockaddr_in to(int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((unsigned short)port)};
    inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);
    return a;
}

static int sock(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    setsockopt(fd, IPPROTO_IP, IP_TTL, &one, sizeof(one));
    return fd;
}

/* what root does meanwhile */
static void noise(int kind)
{
    struct sockaddr_in any = {.sin_family = AF_INET}, far = to(40000);
    int on = 1, keep = sock();
    for (int i = 0;; i++) {
        int fd = kind == 5 ? keep : sock();
        switch (kind) {
        case 2: bind(fd, (struct sockaddr *)&any, sizeof(any)); break;
        case 3: connect(fd, (struct sockaddr *)&far, sizeof(far)); break;
        case 4: sendto(fd, "", 1, 0, (struct sockaddr *)&far, sizeof(far)); break;
        case 5: far = to(40000 + i % 1000); sendto(fd, "", 1, 0, (struct sockaddr *)&far, sizeof(far)); break;
        case 6:
            setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
            bind(fd, (struct sockaddr *)&any, sizeof(any));
            connect(fd, (struct sockaddr *)&far, sizeof(far));
            send(fd, "", 1, 0);
            far.sin_port = htons(9);
            connect(fd, (struct sockaddr *)&far, sizeof(far));
            far.sin_port = htons(40000);
            break;
        }
        if (fd != keep)
            close(fd);
    }
}

/* the relay's sockets: a program's address and port, connected, as root */
static int relay_sender(void)
{
    int failed = 0, on = 1;
    for (int i = 0; i < N; i++) {
        struct sockaddr_in a = to(19294 + i % 51), me;
        socklen_t l = sizeof(me);
        int program = sock(), fd = sock();
        connect(program, (struct sockaddr *)&a, sizeof(a)); /* to learn our address */
        getsockname(program, (struct sockaddr *)&me, &l);
        close(program);
        me.sin_port = htons((unsigned short)(20000 + i % 20000));
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
        failed += bind(fd, (struct sockaddr *)&me, sizeof(me)) || connect(fd, (struct sockaddr *)&a, sizeof(a)) ||
                  send(fd, "", 1, 0) != 1;
        close(fd);
    }
    return failed;
}

static int sender(int kind, int uid)
{
    int failed = 0, fd = -1;
    if (kind == 'r')
        return relay_sender();
    if (kind != 'e' && setuid((uid_t)uid))
        _exit(2);
    for (int i = 0; i < N; i++) {
        struct sockaddr_in a = to(19294 + i % 51), any = {.sin_family = AF_INET};
        if (kind == 'e')
            seteuid((uid_t)uid);
        if (kind != 'k' || fd < 0)
            fd = sock();
        if (kind == 'e')
            seteuid(0);
        if (kind == 'b')
            bind(fd, (struct sockaddr *)&any, sizeof(any));
        failed += sendto(fd, "", 1, 0, (struct sockaddr *)&a, sizeof(a)) != 1;
        if (kind != 'k')
            close(fd);
    }
    return failed;
}

static void rules(int uid, const char *out)
{
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "printf '%%s\\n' "
             "'pass out on ! lo0 inet proto udp from any to 192.0.2.0/24 port 19294:19344 no state' "
             "'pass out on ! lo0 inet proto udp from any to 192.0.2.0/24 port 19294:19344 user %d no state' "
             "'pass out on ! lo0 inet proto udp from any to 192.0.2.0/24 port 19294:19344 user 0 no state' "
             "'pass out on ! lo0 inet proto udp from any to 192.0.2.0/24 port 19294:19344 user unknown no state' "
             "| pfctl -a com.apple/lab -f - 2>%s", uid, out);
    if (system(cmd))
        printf("pfctl failed\n");
}

int main(int argc, char **argv)
{
    int uid = argc > 1 ? atoi(argv[1]) : 0;
    const char *noises[] = {"nothing", "socket, close", "bind", "connect", "first send", "send from one socket", "like drover-relay"};
    const char kinds[] = "nbker", *names[] = {"new socket each", "new, bound first", "one socket", "new, by seteuid", "relay's, as root"};
    if (uid < 1)
        return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    system("pfctl -E 2>/dev/null");
    printf("%-22s %-18s %8s %8s %8s %8s   failed\n", "root meanwhile", "user", "as user", "as root", "unknown", "other");
    for (int n = 0; n < 7; n++)
        for (int k = 0; k < 5; k++) {
            pid_t p[2] = {0, 0};
            rules(uid, "/dev/null");
            for (int i = 0; n && i < 2; i++)
                if (!(p[i] = fork())) {
                    noise(n);
                    _exit(0);
                }
            usleep(50000);
            pid_t s = fork();
            if (!s)
                _exit(sender(kinds[k], uid) ? 1 : 0);
            int st = 0;
            waitpid(s, &st, 0);
            for (int i = 0; n && i < 2; i++) {
                kill(p[i], SIGKILL);
                waitpid(p[i], NULL, 0);
            }
            FILE *f = popen("pfctl -a com.apple/lab -v -s rules 2>/dev/null", "r");
            char line[512];
            long c[4] = {0};
            int r = 0;
            while (f && fgets(line, sizeof(line), f)) {
                char *q = strstr(line, "Packets:");
                if (q && r < 4)
                    c[r++] = strtol(q + 8, NULL, 10);
            }
            if (f)
                pclose(f);
            printf("%-22s %-18s %8ld %8ld %8ld %8ld   %s\n", noises[n], names[k], c[1], c[2], c[3], c[0],
                   WEXITSTATUS(st) ? "yes" : "no");
        }
    system("pfctl -a com.apple/lab -F all 2>/dev/null");
    return 0;
}
