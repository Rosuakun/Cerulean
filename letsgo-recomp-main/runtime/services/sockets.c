// bsd:u - the game's sockets on the host's own (local wireless: Pia sends its packets over plain UDP to the LDN
// addresses, which runtime/services/ldn.c makes the device's real Wi-Fi addresses; see docs/local-wireless-plan.md).
//
// Wire format (libnx nx/source/services/bsd.c, the client side of the same commands): every reply is {i32 ret,
// i32 errno} then the command's own outputs; errno values are Linux's (Nintendo's FreeBSD build uses Linux errno),
// so the host's (Android = Linux) pass through. Everything else the guest sends is FreeBSD's: SOL_SOCKET 0xffff, SO_*
// option numbers, MSG_* flags, sockaddr {u8 len, u8 family, u16 port (big endian), u32 address}. Fcntl's O_NONBLOCK
// is Linux's 0x800 on the wire (libnx maps it). Options without a host equivalent are logged and accepted.
//
// Windows and other non-POSIX hosts keep the offline console's answers (a new socket fails with ENETDOWN).
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

#define BSD_ENETDOWN 100

#ifdef _WIN32

SERVICE("bsd:u", bsd_u) {
    (void)s;
    switch (req->cmd) {
    case 2: case 3:  // Socket / SocketExempt
        OUT(int32_t, 0) = -1, OUT(int32_t, 4) = BSD_ENETDOWN, resp_size(resp, 8);
        break;
    default: LOG("[bsd] bsd:u cmd %u (ok, offline)\n", req->cmd); OUT(int32_t, 0) = 0, resp_size(resp, 8);
    }
}

#else

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

// Guest fd -> host fd. Guest numbers start at 3 like a console's; -1 = free.
#define NFD 128
static int g_fd[NFD];
static pthread_mutex_t g_fdlock = PTHREAD_MUTEX_INITIALIZER;
static bool g_fdinit;

static int fd_new(int host) {
    pthread_mutex_lock(&g_fdlock);
    if (!g_fdinit) { for (int i = 0; i < NFD; i++) g_fd[i] = -1; g_fdinit = true; }
    int g = -1;
    for (int i = 3; i < NFD; i++) if (g_fd[i] < 0) { g_fd[i] = host; g = i; break; }
    pthread_mutex_unlock(&g_fdlock);
    return g;
}
static int fd_host(int g) {
    if (g < 0 || g >= NFD || !g_fdinit) return -1;
    return g_fd[g];
}

// ---- translation
static int level_host(int lv) { return lv == 0xffff ? SOL_SOCKET : lv; }  // IPPROTO_* are the same numbers

static int opt_host(int lv, int opt) {
    if (lv == 0xffff) {
        switch (opt) {
        case 0x0004: return SO_REUSEADDR;
        case 0x0008: return SO_KEEPALIVE;
        case 0x0020: return SO_BROADCAST;
        case 0x0080: return SO_LINGER;
        case 0x0100: return SO_OOBINLINE;
        case 0x0200: return SO_REUSEPORT;
        case 0x1001: return SO_SNDBUF;
        case 0x1002: return SO_RCVBUF;
        case 0x1003: return SO_SNDLOWAT;
        case 0x1004: return SO_RCVLOWAT;
        case 0x1005: return SO_SNDTIMEO;
        case 0x1006: return SO_RCVTIMEO;
        case 0x1007: return SO_ERROR;
        case 0x1008: return SO_TYPE;
        }
        return -1;
    }
    if (lv == IPPROTO_IP) {
        switch (opt) {
        case 3: return IP_TOS;
        case 4: return IP_TTL;
        case 9: return IP_MULTICAST_IF;
        case 10: return IP_MULTICAST_TTL;
        case 11: return IP_MULTICAST_LOOP;
        case 12: return IP_ADD_MEMBERSHIP;
        case 13: return IP_DROP_MEMBERSHIP;
        }
        return -1;
    }
    if (lv == IPPROTO_TCP) return opt == 1 ? TCP_NODELAY : -1;
    return -1;
}

static int msg_host(int f) {
    int h = 0;
    if (f & 0x01) h |= MSG_OOB;
    if (f & 0x02) h |= MSG_PEEK;
    if (f & 0x04) h |= MSG_DONTROUTE;
    if (f & 0x40) h |= MSG_WAITALL;
    if (f & 0x80) h |= MSG_DONTWAIT;
    return h | MSG_NOSIGNAL;
}

// Guest sockaddr_in (FreeBSD layout) -> host. false: not IPv4.
static bool addr_in(const uint8_t *g, uint64_t size, struct sockaddr_in *h) {
    memset(h, 0, sizeof *h);
    if (!g || size < 8 || g[1] != 2) return false;
    h->sin_family = AF_INET;
    memcpy(&h->sin_port, g + 2, 2);
    memcpy(&h->sin_addr, g + 4, 4);
    return true;
}
static uint32_t addr_out(const struct sockaddr_in *h, uint8_t *g, uint64_t size) {
    uint8_t b[16] = {16, 2};
    memcpy(b + 2, &h->sin_port, 2);
    memcpy(b + 4, &h->sin_addr, 4);
    if (g && size) memcpy(g, b, size < 16 ? size : 16);
    return 16;
}
static const char *addr_str(const struct sockaddr_in *h, char *s, size_t n) {
    const uint8_t *a = (const uint8_t *)&h->sin_addr;
    snprintf(s, n, "%u.%u.%u.%u:%u", a[0], a[1], a[2], a[3], ntohs(h->sin_port));
    return s;
}

static void *buf_ptr(IpcBuf *b) { return b && b->size ? (void *)(uintptr_t)b->addr : NULL; }

static void reply(IpcResp *resp, long ret, int err, uint32_t extra_size) {
    OUT(int32_t, 0) = (int32_t)ret;
    OUT(int32_t, 4) = ret < 0 ? err : 0;
    resp_size(resp, 8 + extra_size);
}

static bool g_trace = true;  // the first socket calls, for checking the layouts on a new game path
#define TRACE(...) do { if (g_trace) LOG(__VA_ARGS__); } while (0)

SERVICE("bsd:u", bsd_u) {
    (void)s;
    int err = 0;
    long ret = 0;
    switch (req->cmd) {
    case 0:  // RegisterClient(config, pid, transfer memory size; transfer memory) -> u64
        OUT(uint64_t, 0) = 0, resp_size(resp, 8);
        return;
    case 1:  // StartMonitoring
        return;
    case 2: case 3: {  // Socket / SocketExempt(domain, type, protocol)
        int dom = IN(int32_t, 0), type = IN(int32_t, 4), proto = IN(int32_t, 8);
        int htype = type & 0xffff;
        bool nb = (type & 0x20000000) != 0;  // FreeBSD SOCK_NONBLOCK
        int h = dom == 2 ? socket(AF_INET, htype, proto) : (errno = EAFNOSUPPORT, -1);
        if (h >= 0 && nb) fcntl(h, F_SETFL, fcntl(h, F_GETFL) | O_NONBLOCK);
        int g = h >= 0 ? fd_new(h) : -1;
        if (h >= 0 && g < 0) close(h), errno = EMFILE;
        TRACE("[bsd] Socket(%d, %#x, %d) -> %d (host %d)%s\n", dom, type, proto, g, h, g < 0 ? strerror(errno) : "");
        ret = g, err = errno;
        break;
    }
    case 5: {  // Select(nfds, timeval{i64 sec, i64 usec}, bool is_null; in: read, write, except sets; out: same)
        int n = IN(int32_t, 0);
        int64_t sec = IN(int64_t, 8), usec = IN(int64_t, 16);
        bool null = IN(uint8_t, 24) != 0;
        uint8_t *set_in[3], *set_out[3];
        uint64_t set_size[3];
        for (int i = 0; i < 3; i++) {
            IpcBuf *a = in_buf(req, i), *b = out_buf(req, i);
            set_in[i] = buf_ptr(a), set_out[i] = buf_ptr(b), set_size[i] = b ? b->size : 0;
        }
        struct pollfd p[64];
        int map[64], np = 0;
        for (int fd = 0; fd < n && np < 64; fd++) {
            short ev = 0;
            for (int i = 0; i < 3; i++)
                if (set_in[i] && (uint64_t)fd / 8 < set_size[i] && (set_in[i][fd / 8] >> (fd % 8) & 1))
                    ev |= i == 0 ? POLLIN : i == 1 ? POLLOUT : POLLPRI;
            if (!ev) continue;
            p[np].fd = fd_host(fd), p[np].events = ev, p[np].revents = 0, map[np++] = fd;
        }
        int ms = null ? -1 : (int)(sec * 1000 + usec / 1000);
        int r = poll(p, (nfds_t)np, ms);
        for (int i = 0; i < 3; i++) if (set_out[i]) memset(set_out[i], 0, set_size[i]);
        int count = 0;
        if (r > 0)
            for (int k = 0; k < np; k++) {
                int fd = map[k];
                bool hit[3] = {(p[k].revents & (POLLIN | POLLHUP)) != 0, (p[k].revents & (POLLOUT | POLLHUP)) != 0,
                               (p[k].revents & (POLLERR | POLLPRI)) != 0};
                for (int i = 0; i < 3; i++)
                    if (hit[i] && set_out[i] && set_in[i] && (set_in[i][fd / 8] >> (fd % 8) & 1))
                        set_out[i][fd / 8] |= (uint8_t)(1u << (fd % 8)), count++;
            }
        ret = r < 0 ? -1 : count, err = errno;
        break;
    }
    case 6: {  // Poll(u64 nfds, i32 timeout; in fds, out fds)
        uint64_t n = IN(uint64_t, 0);
        int ms = IN(int32_t, 8);
        IpcBuf *a = in_buf(req, 0), *b = out_buf(req, 0);
        const uint8_t *gi = buf_ptr(a);
        uint8_t *go = buf_ptr(b);
        if (n > 256 || (n && (!gi || a->size < n * 8))) { ret = -1, err = EINVAL; break; }
        struct pollfd p[256];
        for (uint64_t i = 0; i < n; i++) {
            int32_t gfd;
            int16_t ev;
            memcpy(&gfd, gi + i * 8, 4), memcpy(&ev, gi + i * 8 + 4, 2);
            p[i].fd = gfd < 0 ? -1 : fd_host(gfd), p[i].events = ev & 0xff, p[i].revents = 0;
            if (gfd >= 0 && p[i].fd < 0) p[i].fd = -2;  // (an unknown guest fd: POLLNVAL, not ignored)
        }
        int r = poll(p, (nfds_t)n, ms);
        err = errno;
        if (go && b->size >= n * 8)
            for (uint64_t i = 0; i < n; i++) {
                memcpy(go + i * 8, gi + i * 8, 6);
                int16_t rev = (int16_t)(p[i].fd == -2 ? POLLNVAL : p[i].revents & 0xff);
                memcpy(go + i * 8 + 6, &rev, 2);
            }
        ret = r;
        break;
    }
    case 8: case 9: {  // Recv / RecvFrom(fd, flags; out data[, out address]) -> [u32 addrlen]
        int h = fd_host(IN(int32_t, 0)), fl = msg_host(IN(int32_t, 4));
        IpcBuf *d = out_buf(req, 0), *ab = req->cmd == 9 ? out_buf(req, 1) : NULL;
        struct sockaddr_in from;
        socklen_t fl_len = sizeof from;
        memset(&from, 0, sizeof from);
        ssize_t r = h < 0 ? (errno = EBADF, -1)
                          : recvfrom(h, buf_ptr(d), d ? d->size : 0, fl, req->cmd == 9 ? (struct sockaddr *)&from : NULL,
                                     req->cmd == 9 ? &fl_len : NULL);
        ret = r, err = errno;
        if (req->cmd == 9) {
            uint32_t n = r >= 0 && from.sin_family == AF_INET ? addr_out(&from, buf_ptr(ab), ab ? ab->size : 0) : 0;
            OUT(uint32_t, 8) = n;
            reply(resp, ret, err, 4);
            return;
        }
        break;
    }
    case 10: case 11: {  // Send / SendTo(fd, flags; in data[, in address])
        int gfd = IN(int32_t, 0), h = fd_host(gfd), fl = msg_host(IN(int32_t, 4));
        IpcBuf *d = in_buf(req, 0), *ab = req->cmd == 11 ? in_buf(req, 1) : NULL;
        struct sockaddr_in to;
        bool have_to = ab && addr_in(buf_ptr(ab), ab->size, &to);
        ssize_t r = h < 0 ? (errno = EBADF, -1)
                          : sendto(h, buf_ptr(d), d ? d->size : 0, fl, have_to ? (struct sockaddr *)&to : NULL,
                                   have_to ? sizeof to : 0);
        ret = r, err = errno;
        if (r < 0 && g_trace) {
            char a[32] = "-";
            if (have_to) addr_str(&to, a, sizeof a);
            LOG("[bsd] SendTo(%d -> %s, %llu bytes) failed: %s\n", gfd, a, (unsigned long long)(d ? d->size : 0), strerror(err));
        }
        break;
    }
    case 12: {  // Accept(fd; out address) -> u32 addrlen
        int h = fd_host(IN(int32_t, 0));
        IpcBuf *ab = out_buf(req, 0);
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        int c = h < 0 ? (errno = EBADF, -1) : accept(h, (struct sockaddr *)&from, &len);
        int g = c >= 0 ? fd_new(c) : -1;
        if (c >= 0 && g < 0) close(c), errno = EMFILE;
        ret = g, err = errno;
        OUT(uint32_t, 8) = g >= 0 ? addr_out(&from, buf_ptr(ab), ab ? ab->size : 0) : 0;
        reply(resp, ret, err, 4);
        return;
    }
    case 13: case 14: {  // Bind / Connect(fd; in address)
        int gfd = IN(int32_t, 0), h = fd_host(gfd);
        IpcBuf *ab = in_buf(req, 0);
        const uint8_t *raw = buf_ptr(ab);
        struct sockaddr_in a = {0};
        int r;
        if (h < 0) r = -1, errno = EBADF;
        else if (!addr_in(raw, ab ? ab->size : 0, &a)) r = -1, errno = EAFNOSUPPORT;
        else r = req->cmd == 13 ? bind(h, (struct sockaddr *)&a, sizeof a) : connect(h, (struct sockaddr *)&a, sizeof a);
        ret = r, err = errno;
        if (g_trace) {
            char s2[32] = "?";
            if (raw && ab->size >= 8) addr_str(&a, s2, sizeof s2);
            LOG("[bsd] %s(%d, %s; raw %02x %02x) -> %d%s%s\n", req->cmd == 13 ? "Bind" : "Connect", gfd, s2,
                raw ? raw[0] : 0, raw ? raw[1] : 0, r, r < 0 ? " " : "", r < 0 ? strerror(err) : "");
        }
        break;
    }
    case 15: case 16: {  // GetPeerName / GetSockName(fd; out address) -> u32 addrlen
        int h = fd_host(IN(int32_t, 0));
        IpcBuf *ab = out_buf(req, 0);
        struct sockaddr_in a;
        socklen_t len = sizeof a;
        memset(&a, 0, sizeof a);
        int r = h < 0 ? (errno = EBADF, -1)
                      : req->cmd == 15 ? getpeername(h, (struct sockaddr *)&a, &len) : getsockname(h, (struct sockaddr *)&a, &len);
        ret = r, err = errno;
        OUT(uint32_t, 8) = r == 0 ? addr_out(&a, buf_ptr(ab), ab ? ab->size : 0) : 0;
        reply(resp, ret, err, 4);
        return;
    }
    case 17: {  // GetSockOpt(fd, level, option; out value) -> u32 length
        int gfd = IN(int32_t, 0), h = fd_host(gfd), lv = IN(int32_t, 4), opt = IN(int32_t, 8);
        IpcBuf *b = out_buf(req, 0);
        int ho = opt_host(lv, opt);
        uint8_t v[64] = {0};
        socklen_t len = b && b->size < sizeof v ? (socklen_t)b->size : sizeof v;
        int r;
        if (h < 0) r = -1, errno = EBADF;
        else if (ho < 0) {
            r = 0, len = b && b->size >= 4 ? 4 : 0;
            TRACE("[bsd] GetSockOpt(%d, %#x, %#x): no host option, 0\n", gfd, lv, opt);
        } else r = getsockopt(h, level_host(lv), ho, v, &len);
        if (r == 0 && b && buf_ptr(b)) memcpy(buf_ptr(b), v, len);
        ret = r, err = errno;
        OUT(uint32_t, 8) = r == 0 ? len : 0;
        reply(resp, ret, err, 4);
        return;
    }
    case 18: {  // Listen(fd, backlog)
        int h = fd_host(IN(int32_t, 0));
        ret = h < 0 ? (errno = EBADF, -1) : listen(h, IN(int32_t, 4)), err = errno;
        break;
    }
    case 19: {  // Ioctl(fd, request, buffer count; 4 in, 4 out)
        int gfd = IN(int32_t, 0), h = fd_host(gfd);
        uint32_t rq = IN(uint32_t, 4);
        if (rq == 0x4004667fu) {  // FIONREAD
            int n = 0;
            int r = h < 0 ? (errno = EBADF, -1) : ioctl(h, FIONREAD, &n);
            IpcBuf *b = out_buf(req, 0);
            if (r == 0 && buf_ptr(b) && b->size >= 4) memcpy(buf_ptr(b), &n, 4);
            ret = r, err = errno;
        } else {
            TRACE("[bsd] Ioctl(%d, %#x): not handled, 0\n", gfd, rq);
        }
        break;
    }
    case 20: {  // Fcntl(fd, cmd, flags): F_GETFL 3 / F_SETFL 4, O_NONBLOCK 0x800 (Linux's, as on the host)
        int h = fd_host(IN(int32_t, 0)), cmd = IN(int32_t, 4), fl = IN(int32_t, 8);
        if (h < 0) { ret = -1, err = EBADF; break; }
        int cur = fcntl(h, F_GETFL);
        if (cmd == 3) ret = (cur & O_NONBLOCK) ? 0x800 : 0;
        else if (cmd == 4) ret = fcntl(h, F_SETFL, (fl & 0x800) ? cur | O_NONBLOCK : cur & ~O_NONBLOCK), err = errno;
        else ret = -1, err = EINVAL;
        break;
    }
    case 21: {  // SetSockOpt(fd, level, option; in value)
        int gfd = IN(int32_t, 0), h = fd_host(gfd), lv = IN(int32_t, 4), opt = IN(int32_t, 8);
        IpcBuf *b = in_buf(req, 0);
        int ho = opt_host(lv, opt);
        const uint8_t *v = buf_ptr(b);
        int r;
        if (h < 0) r = -1, errno = EBADF;
        else if (ho < 0) {
            r = 0;
            TRACE("[bsd] SetSockOpt(%d, %#x, %#x, %u bytes): no host option, ignored\n", gfd, lv, opt, b ? (unsigned)b->size : 0);
        } else r = setsockopt(h, level_host(lv), ho, v, b ? (socklen_t)b->size : 0);
        if (g_trace && ho >= 0)
            LOG("[bsd] SetSockOpt(%d, %#x, %#x, %d) -> %d%s%s\n", gfd, lv, opt, v && b->size >= 4 ? *(const int32_t *)v : -1, r,
                r < 0 ? " " : "", r < 0 ? strerror(errno) : "");
        ret = r, err = errno;
        break;
    }
    case 22: {  // Shutdown(fd, how): 0/1/2 as on the host
        int h = fd_host(IN(int32_t, 0));
        ret = h < 0 ? (errno = EBADF, -1) : shutdown(h, IN(int32_t, 4)), err = errno;
        break;
    }
    case 24: case 25: {  // Write / Read(fd; buffer)
        int h = fd_host(IN(int32_t, 0));
        IpcBuf *b = req->cmd == 24 ? in_buf(req, 0) : out_buf(req, 0);
        ret = h < 0 ? (errno = EBADF, -1)
                    : req->cmd == 24 ? send(h, buf_ptr(b), b ? b->size : 0, MSG_NOSIGNAL) : recv(h, buf_ptr(b), b ? b->size : 0, 0);
        err = errno;
        break;
    }
    case 26: {  // Close(fd): shut down first, so a thread blocked in a receive on it wakes up
        int gfd = IN(int32_t, 0), h = fd_host(gfd);
        if (h < 0) { ret = -1, err = EBADF; break; }
        pthread_mutex_lock(&g_fdlock);
        g_fd[gfd] = -1;
        pthread_mutex_unlock(&g_fdlock);
        shutdown(h, SHUT_RDWR);
        ret = close(h), err = errno;
        TRACE("[bsd] Close(%d)\n", gfd);
        break;
    }
    default:
        LOG("[bsd] bsd:u cmd %u: not handled (ok)\n", req->cmd);
        break;
    }
    reply(resp, ret, err, 0);
}

#endif
