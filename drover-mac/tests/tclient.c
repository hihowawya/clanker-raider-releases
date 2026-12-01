/*
 * Test client for libdrover. It behaves like the parts of Discord that
 * libdrover cares about: Chromium's proxy client (non-blocking socket,
 * write()/read(), an immediate read attempt before waiting) and the voice
 * engine's UDP socket.
 *
 *   tclient udp <port> <sendto|send|write|sendmsg> <first-len>
 *   tclient http <proxy-port> <target-port> <user-agent> [sendrecv]
 *   tclient socks <proxy-port> <target-port> [sendrecv]
 *
 * Exits 0 when the tunnelled request returns "ok".
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int use_sendrecv;

static struct sockaddr_in local(int port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static int udp(int port, const char *how, int first_len)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = local(port);
    char first[2048];
    memset(first, 'A', sizeof(first));
    const char *after = "after";
    if (!strcmp(how, "sendto")) {
        sendto(fd, first, (size_t)first_len, 0, (struct sockaddr *)&a, sizeof(a));
        sendto(fd, after, 5, 0, (struct sockaddr *)&a, sizeof(a));
    } else if (!strcmp(how, "send") || !strcmp(how, "write")) {
        connect(fd, (struct sockaddr *)&a, sizeof(a));
        if (!strcmp(how, "send")) {
            send(fd, first, (size_t)first_len, 0);
            send(fd, after, 5, 0);
        } else {
            if (write(fd, first, (size_t)first_len) < 0 || write(fd, after, 5) < 0)
                return 1;
        }
    } else if (!strcmp(how, "sendmsg")) {
        struct iovec iov[2] = {{first, (size_t)first_len / 2}, {first, (size_t)(first_len - first_len / 2)}};
        struct msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_name = &a;
        m.msg_namelen = sizeof(a);
        m.msg_iov = iov;
        m.msg_iovlen = 2;
        sendmsg(fd, &m, 0);
        struct iovec iov2 = {(void *)after, 5};
        m.msg_iov = &iov2;
        m.msg_iovlen = 1;
        sendmsg(fd, &m, 0);
    } else {
        return 2;
    }
    close(fd);
    return 0;
}

static int connect_nb(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct sockaddr_in a = local(port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0 && errno != EINPROGRESS) {
        perror("connect");
        exit(3);
    }
    struct pollfd p = {fd, POLLOUT, 0};
    poll(&p, 1, 5000);
    return fd;
}

static ssize_t xwrite(int fd, const void *b, size_t n)
{
    ssize_t r = use_sendrecv ? send(fd, b, n, 0) : write(fd, b, n);
    if (r != (ssize_t)n) {
        fprintf(stderr, "short write %zd/%zu (errno %d)\n", r, n, errno);
        exit(4);
    }
    return r;
}

/* Reads at least `want` bytes (or until `until` appears), Chromium style:
 * try once right away, then wait for readability. */
static size_t xread(int fd, char *buf, size_t cap, size_t want, const char *until)
{
    size_t got = 0;
    for (;;) {
        ssize_t r = use_sendrecv ? recv(fd, buf + got, cap - 1 - got, 0) : read(fd, buf + got, cap - 1 - got);
        if (r > 0) {
            got += (size_t)r;
            buf[got] = 0;
            if ((want && got >= want) || (until && strstr(buf, until)))
                return got;
            continue;
        }
        if (r == 0)
            return got;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            perror("read");
            exit(5);
        }
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 5000) <= 0) {
            fprintf(stderr, "read timeout\n");
            exit(6);
        }
    }
}

static int finish(int fd)
{
    const char *get = "GET / HTTP/1.1\r\nHost: target\r\nConnection: close\r\n\r\n";
    xwrite(fd, get, strlen(get));
    char buf[4096];
    xread(fd, buf, sizeof(buf), 0, "\r\n\r\nok");
    printf("response: %s\n", strstr(buf, "\r\n\r\nok") ? "ok" : buf);
    return strstr(buf, "\r\n\r\nok") ? 0 : 7;
}

static int http(int proxy_port, int target_port, const char *ua)
{
    int fd = connect_nb(proxy_port);
    char req[2048];
    snprintf(req, sizeof(req),
             "CONNECT 127.0.0.1:%d HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nProxy-Connection: keep-alive\r\n"
             "User-Agent: %s\r\n\r\n",
             target_port, target_port, ua);
    xwrite(fd, req, strlen(req));
    char buf[4096];
    xread(fd, buf, sizeof(buf), 0, "\r\n\r\n");
    char *eol = strstr(buf, "\r\n");
    if (eol)
        *eol = 0;
    printf("proxy said: %s\n", buf);
    if (!strstr(buf, " 200 "))
        return 8;
    return finish(fd);
}

static int socks(int proxy_port, int target_port)
{
    int fd = connect_nb(proxy_port);
    unsigned char g[3] = {5, 1, 0};
    xwrite(fd, g, 3);
    char r[512];
    xread(fd, r, sizeof(r), 2, NULL);
    printf("greeting reply: %02x %02x\n", (unsigned char)r[0], (unsigned char)r[1]);
    if (r[0] != 5 || r[1] != 0)
        return 9;
    const char *host = "127.0.0.1";
    unsigned char req[64];
    size_t n = 0;
    req[n++] = 5;
    req[n++] = 1;
    req[n++] = 0;
    req[n++] = 3;
    req[n++] = (unsigned char)strlen(host);
    memcpy(req + n, host, strlen(host));
    n += strlen(host);
    req[n++] = (unsigned char)(target_port >> 8);
    req[n++] = (unsigned char)target_port;
    xwrite(fd, req, n);
    xread(fd, r, sizeof(r), 10, NULL);
    printf("connect reply: %02x\n", (unsigned char)r[1]);
    if (r[1] != 0)
        return 10;
    return finish(fd);
}

int main(int argc, char **argv)
{
    if (argc >= 5 && !strcmp(argv[1], "udp"))
        return udp(atoi(argv[2]), argv[3], atoi(argv[4]));
    if (argc >= 5 && !strcmp(argv[1], "http")) {
        use_sendrecv = argc > 5 && !strcmp(argv[5], "sendrecv");
        return http(atoi(argv[2]), atoi(argv[3]), argv[4]);
    }
    if (argc >= 4 && !strcmp(argv[1], "socks")) {
        use_sendrecv = argc > 4 && !strcmp(argv[4], "sendrecv");
        return socks(atoi(argv[2]), atoi(argv[3]));
    }
    fprintf(stderr, "usage: see source\n");
    return 2;
}
