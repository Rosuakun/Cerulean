// ldn:u - local wireless on the device's Wi-Fi (docs/local-wireless-plan.md). Pia's LDN mode builds a network with
// these calls and then sends its game packets over plain UDP sockets (runtime/services/sockets.c) to the node
// addresses, so the network's addresses are the device's real Wi-Fi ones, as ldn_mitm does on modded consoles.
//
// Finding and joining networks uses ldn_mitm's LAN protocol (reimplemented from its description; ldn_mitm is GPL-2),
// one port for both, 11452:
//  - UDP: a scanner broadcasts Scan (empty body); every host answers ScanResp (its NetworkInfo) to the sender.
//  - TCP: a joiner connects to the host (node 0's address) and sends Connect (its NodeInfo); the host puts it in a
//    free node slot and sends SyncNetwork (the whole NetworkInfo) to every joined node whenever the network changes.
//    The joiner is connected at its first SyncNetwork; a closed connection is a disconnect.
//  - Packets: {u32 magic 0x11451400, u8 type (Scan 0, ScanResp 1, Connect 2, SyncNetwork 3), u8 compressed,
//    u16 length, u16 decompressed length, u8[2]} + body, little endian; compressed bodies use a zero run length
//    code (00 n = n+1 zeros). We send uncompressed and read both.
// One background thread (net_main) serves the sockets; the IPC calls take the same lock.
//
// Layouts: libnx nx/include/switch/services/ldn.h (client side of the same commands). NetworkInfo 0x480 =
// NetworkId 0x20 + CommonNetworkInfo 0x30 (at 0x20) + LdnNetworkInfo 0x430 (at 0x50); NodeInfo 0x40. Addresses in
// NodeInfo and GetIpv4Address are numbers (192.168.1.10 = 0xc0a8010a).
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define HAVE_LAN 1
#endif

enum { ST_NONE, ST_INIT, ST_AP, ST_AP_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };
#define RESULT_BAD_STATE MAKE_RESULT(203, 32)  // (the module is ldn's; the descriptions are guesses: undocumented)
#define RESULT_NO_NETWORK MAKE_RESULT(203, 64)
#define RESULT_CONNECT_FAILED MAKE_RESULT(203, 65)

// NetworkInfo offsets
#define NI_INTENT 0x00
#define NI_SCENE 0x0a
#define NI_SESSION 0x10
#define NI_BSSID 0x20
#define NI_SSID 0x26
#define NI_CHANNEL 0x48
#define NI_LINK 0x4a
#define NI_NETTYPE 0x4b
#define NI_SERVER_RANDOM 0x50
#define NI_SECMODE 0x60
#define NI_ACCEPT 0x62
#define NI_NODE_MAX 0x66
#define NI_NODE_COUNT 0x67
#define NI_NODES 0x68
#define NI_AD_SIZE 0x26a
#define NI_AD 0x26c
// NodeInfo offsets
#define NODE_IP 0x00
#define NODE_MAC 0x04
#define NODE_ID 0x0a
#define NODE_CONNECTED 0x0b
#define NODE_NAME 0x0c
#define NODE_VERSION 0x2e

#define LAN_PORT 11452
#define LAN_MAGIC 0x11451400u
enum { PK_SCAN, PK_SCAN_RESP, PK_CONNECT, PK_SYNC };
#define MAX_RESULTS 16

typedef struct {
    int fd;
    uint8_t buf[4096];
    size_t len;
} Stream;

// One ldn:u session at a time (the game opens one, uses it, closes it).
static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int state;
    int16_t reason;
    uint8_t info[0x480];
    uint8_t config[0x20];    // NetworkConfig
    uint8_t secparam[0x20];  // SecurityParameter {server random, session id}
    uint8_t ad[0x180];
    uint16_t ad_size;
    KEvent *ev;
    uint32_t ev_read;
    uint32_t ip, mask;
    // LAN
    int udp, listen_fd;
    Stream station[8];  // host: joined nodes 1..7
    Stream client;      // joiner: the connection to the host
    bool scanning, synced;
    uint8_t results[MAX_RESULTS][0x480];
    int nresults;
    bool thread_on;
    pthread_t thread;
} g = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .udp = -1, .listen_fd = -1};

static const char *state_name(int s) {
    static const char *n[] = {"None", "Initialized", "AccessPoint", "AccessPointCreated", "Station", "StationConnected", "Error"};
    return s >= 0 && s <= 6 ? n[s] : "?";
}

static void changed(void) {
    if (!g.ev) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal(g.ev);
    pthread_mutex_unlock(&g_klock);
}

static void set_state(int s) {
    if (g.state != s) LOG("[ldn] state %s -> %s\n", state_name(g.state), state_name(s));
    g.state = s;
    changed();
}

static void ip_str(uint32_t a, char *s, size_t n) { snprintf(s, n, "%u.%u.%u.%u", a >> 24, a >> 16 & 255, a >> 8 & 255, a & 255); }

// The device's Wi-Fi address and mask: the up IPv4 interface with a private address, broadcast-capable preferred
// (a phone hosting a hotspot names it otherwise than wlan0).
static bool local_ipv4(uint32_t *addr, uint32_t *mask, char *name, size_t name_size) {
    *addr = *mask = 0;
#ifndef HAVE_LAN
    (void)name, (void)name_size;
    return false;
#else
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0) return false;
    int best = -1;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
        uint32_t m = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
        bool priv = (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8;
        int score = (priv ? 2 : 0) + ((i->ifa_flags & IFF_BROADCAST) ? 1 : 0);
        if (score > best) best = score, *addr = a, *mask = m, snprintf(name, name_size, "%s", i->ifa_name);
    }
    freeifaddrs(list);
    return *addr != 0;
#endif
}

static void random_bytes(uint8_t *p, size_t n) {
    static bool seeded;
    if (!seeded) srand((unsigned)time(NULL) ^ (unsigned)(uintptr_t)p), seeded = true;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(rand() >> 7);
}

static void own_mac(uint8_t mac[6]) {
    uint8_t m[6] = {0x02, 0x00, (uint8_t)(g.ip >> 24), (uint8_t)(g.ip >> 16), (uint8_t)(g.ip >> 8), (uint8_t)g.ip};
    memcpy(mac, m, 6);
}

// ------------------------------------------------------------------ LAN protocol
#ifdef HAVE_LAN

static size_t lan_pack(uint8_t *out, int type, const void *body, uint16_t len) {
    uint32_t magic = LAN_MAGIC;
    memcpy(out, &magic, 4);
    out[4] = (uint8_t)type, out[5] = 0;
    memcpy(out + 6, &len, 2);
    memcpy(out + 8, &len, 2);
    out[10] = out[11] = 0;
    if (len) memcpy(out + 12, body, len);
    return 12 + (size_t)len;
}

// A packet's body, decompressed if needed. -1: bad packet; 0: incomplete (stream); else the bytes used.
static long lan_unpack(const uint8_t *p, size_t n, int *type, uint8_t *body, size_t body_max, size_t *body_len) {
    if (n < 12) return 0;
    uint32_t magic;
    uint16_t len, dlen;
    memcpy(&magic, p, 4), memcpy(&len, p + 6, 2), memcpy(&dlen, p + 8, 2);
    if (magic != LAN_MAGIC) return -1;
    if (n < 12u + len) return 0;
    *type = p[4];
    const uint8_t *src = p + 12;
    if (!p[5]) {
        if (len > body_max) return -1;
        memcpy(body, src, len), *body_len = len;
    } else {
        size_t o = 0;
        for (size_t i = 0; i < len; i++) {
            if (src[i] == 0) {
                if (i + 1 >= len) return -1;
                size_t run = (size_t)src[++i] + 1;
                if (o + run > body_max) return -1;
                memset(body + o, 0, run), o += run;
            } else {
                if (o >= body_max) return -1;
                body[o++] = src[i];
            }
        }
        if (o != dlen) return -1;
        *body_len = o;
    }
    return 12 + (long)len;
}

static void tcp_send(int fd, int type, const void *body, uint16_t len) {
    uint8_t pkt[12 + 0x480];
    size_t n = lan_pack(pkt, type, body, len);
    if (send(fd, pkt, n, MSG_NOSIGNAL) != (ssize_t)n) LOG("[ldn] lan: send to %d failed: %s\n", fd, strerror(errno));
}

static void stream_close(Stream *s) {
    if (s->fd >= 0) shutdown(s->fd, SHUT_RDWR), close(s->fd);
    s->fd = -1, s->len = 0;
}

// Host: node count and slots from the joined connections, then everyone gets the new NetworkInfo.
static void host_update_nodes(void) {
    int count = 1;
    for (int i = 1; i < 8; i++) {
        uint8_t *n = g.info + NI_NODES + i * 0x40;
        bool on = g.station[i].fd >= 0 && n[NODE_CONNECTED];
        if (!on) memset(n, 0, 0x40);
        n[NODE_ID] = (uint8_t)i;
        if (on) count++;
    }
    g.info[NI_NODE_COUNT] = (uint8_t)count;
    for (int i = 1; i < 8; i++)
        if (g.station[i].fd >= 0 && g.info[NI_NODES + i * 0x40 + NODE_CONNECTED]) tcp_send(g.station[i].fd, PK_SYNC, g.info, 0x480);
    changed();
}

static void lan_close_all(void) {
    for (int i = 0; i < 8; i++) stream_close(&g.station[i]);
    stream_close(&g.client);
    if (g.listen_fd >= 0) close(g.listen_fd), g.listen_fd = -1;
}

static int host_listen(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LAN_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 8) < 0) {
        LOG("[ldn] lan: can't listen on TCP %d: %s\n", LAN_PORT, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void udp_open(void) {
    if (g.udp >= 0) return;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { LOG("[ldn] lan: no UDP socket: %s\n", strerror(errno)); return; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LAN_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        LOG("[ldn] lan: can't bind UDP %d: %s\n", LAN_PORT, strerror(errno));
        close(fd);
        return;
    }
    g.udp = fd;
}

static void on_udp(void) {
    uint8_t pkt[2048], body[0x480];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(g.udp, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0) return;
    int type;
    size_t blen;
    if (lan_unpack(pkt, (size_t)n, &type, body, sizeof body, &blen) <= 0) return;
    uint32_t src = ntohl(from.sin_addr.s_addr);
    if (src == g.ip) return;  // (our own broadcast)
    char s[20];
    ip_str(src, s, sizeof s);
    if (type == PK_SCAN && g.state == ST_AP_CREATED) {
        uint8_t out[12 + 0x480];
        size_t m = lan_pack(out, PK_SCAN_RESP, g.info, 0x480);
        sendto(g.udp, out, m, 0, (struct sockaddr *)&from, sizeof from);
        LOG("[ldn] lan: scan from %s answered\n", s);
    } else if (type == PK_SCAN_RESP && g.scanning && blen == 0x480) {
        int k = 0;
        while (k < g.nresults && memcmp(g.results[k] + NI_BSSID, body + NI_BSSID, 6)) k++;
        if (k == MAX_RESULTS) return;
        memcpy(g.results[k], body, 0x480);
        if (k == g.nresults) g.nresults++, LOG("[ldn] lan: network from %s (%u/%u nodes)\n", s, body[NI_NODE_COUNT], body[NI_NODE_MAX]);
    }
}

static void on_station(int slot) {
    Stream *st = &g.station[slot];
    ssize_t n = recv(st->fd, st->buf + st->len, sizeof st->buf - st->len, 0);
    if (n <= 0) {
        LOG("[ldn] lan: node %d left\n", slot);
        stream_close(st);
        host_update_nodes();
        return;
    }
    st->len += (size_t)n;
    for (;;) {
        int type;
        uint8_t body[0x480];
        size_t blen;
        long used = lan_unpack(st->buf, st->len, &type, body, sizeof body, &blen);
        if (used == 0) break;
        if (used < 0) { st->len = 0; break; }
        memmove(st->buf, st->buf + used, st->len - (size_t)used), st->len -= (size_t)used;
        if (type == PK_CONNECT && blen >= 0x40) {
            uint8_t *node = g.info + NI_NODES + slot * 0x40;
            memcpy(node, body, 0x40);
            node[NODE_ID] = (uint8_t)slot, node[NODE_CONNECTED] = 1;
            uint32_t ip;
            memcpy(&ip, node + NODE_IP, 4);
            char s[20];
            ip_str(ip, s, sizeof s);
            LOG("[ldn] lan: node %d joined: %s \"%.32s\"\n", slot, s, (const char *)node + NODE_NAME);
            host_update_nodes();
        }
    }
}

static void on_client(void) {
    Stream *st = &g.client;
    ssize_t n = recv(st->fd, st->buf + st->len, sizeof st->buf - st->len, 0);
    if (n <= 0) {
        LOG("[ldn] lan: the host closed the connection\n");
        stream_close(st);
        if (g.state == ST_STATION_CONNECTED) g.reason = 4, set_state(ST_STATION);  // (DestroyedBySystem)
        pthread_cond_broadcast(&g.cond);
        return;
    }
    st->len += (size_t)n;
    for (;;) {
        int type;
        uint8_t body[0x480];
        size_t blen;
        long used = lan_unpack(st->buf, st->len, &type, body, sizeof body, &blen);
        if (used == 0) break;
        if (used < 0) { st->len = 0; break; }
        memmove(st->buf, st->buf + used, st->len - (size_t)used), st->len -= (size_t)used;
        if (type == PK_SYNC && blen == 0x480 && (g.state == ST_STATION || g.state == ST_STATION_CONNECTED)) {
            memcpy(g.info, body, 0x480);
            g.synced = true;
            if (g.state == ST_STATION) set_state(ST_STATION_CONNECTED);
            else changed();
            pthread_cond_broadcast(&g.cond);
        }
    }
}

static void on_accept(void) {
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    int fd = accept(g.listen_fd, (struct sockaddr *)&from, &fl);
    if (fd < 0) return;
    int max = g.info[NI_NODE_MAX] ? g.info[NI_NODE_MAX] : 8;
    int slot = -1;
    if (g.state == ST_AP_CREATED && g.info[NI_ACCEPT] != 1)
        for (int i = 1; i < 8 && i < max; i++) if (g.station[i].fd < 0) { slot = i; break; }
    if (slot < 0) { close(fd); LOG("[ldn] lan: a join refused (no free node)\n"); return; }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    g.station[slot].fd = fd, g.station[slot].len = 0;
    g.info[NI_NODES + slot * 0x40 + NODE_CONNECTED] = 0;  // (until its Connect arrives)
}

static void *net_main(void *arg) {
    (void)arg;
    for (;;) {
        struct pollfd p[12];
        int kind[12], n = 0;
        pthread_mutex_lock(&g.lock);
        if (!g.thread_on) { pthread_mutex_unlock(&g.lock); return NULL; }
        if (g.udp >= 0) p[n].fd = g.udp, kind[n++] = -1;
        if (g.listen_fd >= 0) p[n].fd = g.listen_fd, kind[n++] = -2;
        if (g.client.fd >= 0) p[n].fd = g.client.fd, kind[n++] = -3;
        for (int i = 1; i < 8; i++) if (g.station[i].fd >= 0) p[n].fd = g.station[i].fd, kind[n++] = i;
        pthread_mutex_unlock(&g.lock);
        for (int i = 0; i < n; i++) p[i].events = POLLIN, p[i].revents = 0;
        int r = poll(p, (nfds_t)n, 100);
        if (r <= 0) continue;
        pthread_mutex_lock(&g.lock);
        for (int i = 0; i < n; i++) {
            if (!p[i].revents) continue;
            // (only if that socket is still the one polled: an IPC call may have closed it meanwhile)
            if (kind[i] == -1 && g.udp == p[i].fd) on_udp();
            else if (kind[i] == -2 && g.listen_fd == p[i].fd) on_accept();
            else if (kind[i] == -3 && g.client.fd == p[i].fd) on_client();
            else if (kind[i] > 0 && g.station[kind[i]].fd == p[i].fd) on_station(kind[i]);
        }
        pthread_mutex_unlock(&g.lock);
    }
}

static void lan_start(void) {
    udp_open();
    if (!g.thread_on) {
        g.thread_on = true;
        pthread_create(&g.thread, NULL, net_main, NULL);
    }
}

static void lan_stop(void) {
    lan_close_all();
    if (g.udp >= 0) close(g.udp), g.udp = -1;
    if (g.thread_on) {
        g.thread_on = false;
        pthread_t t = g.thread;
        pthread_mutex_unlock(&g.lock);
        pthread_join(t, NULL);
        pthread_mutex_lock(&g.lock);
    }
}

// Scan: broadcast, then collect the answers for a while (the lock released meanwhile).
static int lan_scan(void) {
    g.nresults = 0;
    if (g.udp < 0) return 0;
    g.scanning = true;
    uint8_t pkt[12];
    size_t n = lan_pack(pkt, PK_SCAN, NULL, 0);
    uint32_t bc = g.mask ? (g.ip | ~g.mask) : 0xffffffffu;
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(LAN_PORT), .sin_addr.s_addr = htonl(bc)};
    if (sendto(g.udp, pkt, n, 0, (struct sockaddr *)&to, sizeof to) < 0) LOG("[ldn] lan: scan broadcast failed: %s\n", strerror(errno));
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 500 * 1000000L;
    if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
    while (pthread_cond_timedwait(&g.cond, &g.lock, &until) != ETIMEDOUT) {}
    g.scanning = false;
    return g.nresults;
}

// Join the network described by `ni` (from a scan): TCP to node 0, Connect with our node, wait for SyncNetwork.
static uint32_t lan_connect(const uint8_t *ni, const uint8_t *user, int16_t version) {
    uint32_t host;
    memcpy(&host, ni + NI_NODES + NODE_IP, 4);
    char s[20];
    ip_str(host, s, sizeof s);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return RESULT_CONNECT_FAILED;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LAN_PORT), .sin_addr.s_addr = htonl(host)};
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    pthread_mutex_unlock(&g.lock);
    int r = connect(fd, (struct sockaddr *)&a, sizeof a);
    pthread_mutex_lock(&g.lock);
    if (r < 0 || g.state != ST_STATION) {
        LOG("[ldn] lan: can't reach host %s: %s\n", s, r < 0 ? strerror(errno) : "state changed");
        close(fd);
        return RESULT_CONNECT_FAILED;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    uint8_t node[0x40] = {0};
    memcpy(node + NODE_IP, &g.ip, 4);
    own_mac(node + NODE_MAC);
    node[NODE_CONNECTED] = 1;
    memcpy(node + NODE_NAME, user, 0x20);
    memcpy(node + NODE_VERSION, &version, 2);
    g.client.fd = fd, g.client.len = 0, g.synced = false;
    tcp_send(fd, PK_CONNECT, node, 0x40);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 4;
    while (!g.synced && g.client.fd >= 0 && pthread_cond_timedwait(&g.cond, &g.lock, &until) != ETIMEDOUT) {}
    if (!g.synced) {
        LOG("[ldn] lan: host %s didn't take us in\n", s);
        stream_close(&g.client);
        return RESULT_CONNECT_FAILED;
    }
    LOG("[ldn] lan: joined %s's network (%u nodes)\n", s, g.info[NI_NODE_COUNT]);
    return 0;
}

#else
static void lan_start(void) {}
static void lan_stop(void) {}
static void host_update_nodes(void) { changed(); }
static int lan_scan(void) { g.nresults = 0; return 0; }
static uint32_t lan_connect(const uint8_t *ni, const uint8_t *user, int16_t version) {
    (void)ni, (void)user, (void)version;
    return RESULT_CONNECT_FAILED;
}
#endif

// ------------------------------------------------------------------ the service
// Host side: the network as a console makes it, node 0 = this device.
static uint32_t create_network(const uint8_t *sec, const uint8_t *secparam, const uint8_t *user, const uint8_t *cfg) {
    char ifname[32] = "";
    if (!local_ipv4(&g.ip, &g.mask, ifname, sizeof ifname)) LOG("[ldn] no Wi-Fi address: the network gets 0.0.0.0\n");
    memcpy(g.config, cfg, 0x20);
    if (secparam) memcpy(g.secparam, secparam, 0x20);
    else random_bytes(g.secparam, 0x20);

    uint8_t *ni = g.info;
    memset(ni, 0, sizeof g.info);
    memcpy(ni + NI_INTENT, cfg, 0x10);
    memcpy(ni + NI_SESSION, g.secparam + 0x10, 0x10);
    uint8_t mac[6];
    own_mac(mac);
    memcpy(ni + NI_BSSID, mac, 6);
    ni[NI_SSID] = 32;
    memcpy(ni + NI_SSID + 1, "12345678123456781234567812345678", 32);  // (ldn_mitm's)
    int16_t ch = (int16_t)(cfg[0x10] | cfg[0x11] << 8);
    if (ch <= 0) ch = 6;
    memcpy(ni + NI_CHANNEL, &ch, 2);
    ni[NI_LINK] = 3;
    ni[NI_NETTYPE] = 2;
    memcpy(ni + NI_SERVER_RANDOM, g.secparam, 0x10);
    memcpy(ni + NI_SECMODE, sec, 2);  // SecurityConfig.security_mode
    ni[NI_NODE_MAX] = cfg[0x12];
    ni[NI_NODE_COUNT] = 1;
    for (int i = 0; i < 8; i++) ni[NI_NODES + i * 0x40 + NODE_ID] = (uint8_t)i;
    uint8_t *n0 = ni + NI_NODES;
    memcpy(n0 + NODE_IP, &g.ip, 4);
    memcpy(n0 + NODE_MAC, mac, 6);
    n0[NODE_CONNECTED] = 1;
    memcpy(n0 + NODE_NAME, user, 0x20);
    memcpy(n0 + NODE_VERSION, cfg + 0x14, 2);
    memcpy(ni + NI_AD_SIZE, &g.ad_size, 2);
    memcpy(ni + NI_AD, g.ad, g.ad_size);

    uint64_t lcid;
    memcpy(&lcid, cfg, 8);
    char s[20], m[20];
    ip_str(g.ip, s, sizeof s), ip_str(g.mask, m, sizeof m);
    LOG("[ldn] network created on %s %s/%s: local id %016llx scene %u, channel %d, nodes max %u, version %d, security %u, "
        "advertise %u bytes, user \"%.32s\"\n", ifname, s, m, (unsigned long long)lcid, (unsigned)(cfg[0xa] | cfg[0xb] << 8), ch,
        cfg[0x12], (int16_t)(cfg[0x14] | cfg[0x15] << 8), (unsigned)(sec[0] | sec[1] << 8), g.ad_size, (const char *)user);
#ifdef HAVE_LAN
    if (g.listen_fd < 0) g.listen_fd = host_listen();
#endif
    set_state(ST_AP_CREATED);
    return 0;
}

static void destroy_network(void) {
#ifdef HAVE_LAN
    for (int i = 1; i < 8; i++) stream_close(&g.station[i]);
    if (g.listen_fd >= 0) close(g.listen_fd), g.listen_fd = -1;
#endif
}

// ScanFilter {NetworkId 0x20, u32 network type, bssid[6], Ssid 0x22, reserved 0x10, u32 flags at 0x5c}
static bool filter_match(const uint8_t *f, const uint8_t *ni) {
    uint32_t flags, type;
    memcpy(&flags, f + 0x5c, 4), memcpy(&type, f + 0x20, 4);
    if ((flags & 1) && memcmp(f + 0x00, ni + NI_INTENT, 8)) return false;            // local communication id
    if ((flags & 2) && memcmp(f + 0x10, ni + NI_SESSION, 0x10)) return false;        // session id
    if ((flags & 4) && type != ni[NI_NETTYPE]) return false;                         // network type
    if ((flags & 8) && memcmp(f + 0x24, ni + NI_BSSID, 6)) return false;             // bssid
    if ((flags & 16) && memcmp(f + 0x2a, ni + NI_SSID, 1 + f[0x2a])) return false;   // ssid
    if ((flags & 32) && memcmp(f + 0x0a, ni + NI_SCENE, 2)) return false;            // scene id
    return true;
}

#define NEED(cond)                                                                      \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            LOG("[ldn] cmd %u in state %s: refused\n", req->cmd, state_name(g.state));  \
            resp->result = RESULT_BAD_STATE;                                            \
            goto out;                                                                   \
        }                                                                               \
    } while (0)

static void ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    pthread_mutex_lock(&g.lock);
    if (req->cmd > 5 && req->cmd != 103 && req->cmd != 102)
        LOG("[ldn] cmd %u (in %u bytes, a%d b%d x%d c%d)\n", req->cmd, req->data_size, req->na, req->nb, req->nx, req->nc);
    switch (req->cmd) {
    case 0:  // GetState
        OUT(uint32_t, 0) = (uint32_t)g.state, resp_size(resp, 4);
        break;
    case 1: {  // GetNetworkInfo(out NetworkInfo)
        if (g.state != ST_AP_CREATED && g.state != ST_STATION_CONNECTED) { resp->result = RESULT_BAD_STATE; break; }
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) memcpy((void *)(uintptr_t)b->addr, g.info, b->size < 0x480 ? b->size : 0x480);
        break;
    }
    case 2: {  // GetIpv4Address -> {u32 address, u32 mask}
        char ifname[32];
        local_ipv4(&g.ip, &g.mask, ifname, sizeof ifname);
        OUT(uint32_t, 0) = g.ip, OUT(uint32_t, 4) = g.mask, resp_size(resp, 8);
        break;
    }
    case 3:  // GetDisconnectReason -> s16
        OUT(int32_t, 0) = g.reason, resp_size(resp, 4);
        break;
    case 4:  // GetSecurityParameter
        NEED(g.state == ST_AP_CREATED || g.state == ST_STATION_CONNECTED);
        if (g.state == ST_STATION_CONNECTED) memcpy(g.secparam, g.info + NI_SERVER_RANDOM, 0x10), memcpy(g.secparam + 0x10, g.info + NI_SESSION, 0x10);
        memcpy(resp->data, g.secparam, 0x20), resp_size(resp, 0x20);
        break;
    case 5:  // GetNetworkConfig
        NEED(g.state == ST_AP_CREATED || g.state == ST_STATION_CONNECTED);
        memcpy(resp->data, g.config, 0x20), resp_size(resp, 0x20);
        break;
    case 100:  // GetStateChangeEvent
        if (!g.ev) {
            uint32_t w;
            g.ev = kernel_create_event_pair(&w, &g.ev_read);
        }
        resp->copy_handles[resp->ncopy++] = g.ev_read;
        break;
    case 101: {  // GetNetworkInfoAndHistory(out NetworkInfo, out NodeLatestUpdate[8])
        NEED(g.state == ST_AP_CREATED || g.state == ST_STATION_CONNECTED);
        IpcBuf *b = out_buf(req, 0), *h = out_buf(req, 1);
        if (b && b->size) memcpy((void *)(uintptr_t)b->addr, g.info, b->size < 0x480 ? b->size : 0x480);
        if (h && h->size) memset((void *)(uintptr_t)h->addr, 0, h->size);
        break;
    }
    case 102: case 103: {  // Scan / ScanPrivate(s16 channel, pad, ScanFilter at 8; out NetworkInfo[]) -> s16 count
        NEED(g.state == ST_AP_CREATED || g.state == ST_STATION || g.state == ST_STATION_CONNECTED);
        uint8_t filter[0x60];
        memcpy(filter, req->data + 8, 0x60);
        int found = lan_scan();
        IpcBuf *b = out_buf(req, 0);
        int room = b ? (int)(b->size / 0x480) : 0, count = 0;
        for (int i = 0; i < found && count < room; i++)
            if (filter_match(filter, g.results[i])) memcpy((uint8_t *)(uintptr_t)b->addr + count * 0x480, g.results[i], 0x480), count++;
        if (found) {
            uint32_t fl;
            memcpy(&fl, filter + 0x5c, 4);
            LOG("[ldn] scan: %d network(s), %d through the filter (flags %#x)\n", found, count, fl);
        }
        OUT(int16_t, 0) = (int16_t)count, resp_size(resp, 4);
        break;
    }
    case 200: NEED(g.state == ST_INIT); set_state(ST_AP); break;  // OpenAccessPoint
    case 201:  // CloseAccessPoint
        NEED(g.state == ST_AP || g.state == ST_AP_CREATED);
        destroy_network();
        set_state(ST_INIT);
        break;
    case 202:  // CreateNetwork(SecurityConfig, UserConfig, pad, NetworkConfig)
        NEED(g.state == ST_AP);
        resp->result = create_network(req->data, NULL, req->data + 0x44, req->data + 0x78);
        break;
    case 203:  // CreateNetworkPrivate(SecurityConfig, SecurityParameter, UserConfig, pad, NetworkConfig; AddressEntry[])
        NEED(g.state == ST_AP);
        resp->result = create_network(req->data, req->data + 0x44, req->data + 0x64, req->data + 0x98);
        break;
    case 204:  // DestroyNetwork
        NEED(g.state == ST_AP_CREATED);
        destroy_network();
        set_state(ST_AP);
        break;
    case 205: {  // Reject(u32 address)
        NEED(g.state == ST_AP_CREATED);
        uint32_t ip = IN(uint32_t, 0);
        for (int i = 1; i < 8; i++)
            if (!memcmp(g.info + NI_NODES + i * 0x40 + NODE_IP, &ip, 4)) {
#ifdef HAVE_LAN
                stream_close(&g.station[i]);
#endif
                host_update_nodes();
            }
        break;
    }
    case 206: {  // SetAdvertiseData(in data <= 0x180)
        NEED(g.state == ST_AP || g.state == ST_AP_CREATED);
        IpcBuf *b = in_buf(req, 0);
        g.ad_size = b ? (uint16_t)(b->size < 0x180 ? b->size : 0x180) : 0;
        if (g.ad_size) memcpy(g.ad, (const void *)(uintptr_t)b->addr, g.ad_size);
        memcpy(g.info + NI_AD_SIZE, &g.ad_size, 2);
        memset(g.info + NI_AD, 0, 0x180);
        memcpy(g.info + NI_AD, g.ad, g.ad_size);
        if (g.state == ST_AP_CREATED) host_update_nodes();
        break;
    }
    case 207: case 208: case 209:  // SetStationAcceptPolicy / AddAcceptFilterEntry / ClearAcceptFilter
        NEED(g.state == ST_AP || g.state == ST_AP_CREATED);
        if (req->cmd == 207) g.info[NI_ACCEPT] = IN(uint8_t, 0);
        break;
    case 300: NEED(g.state == ST_INIT); set_state(ST_STATION); break;  // OpenStation
    case 301:  // CloseStation
        NEED(g.state == ST_STATION || g.state == ST_STATION_CONNECTED);
#ifdef HAVE_LAN
        stream_close(&g.client);
#endif
        set_state(ST_INIT);
        break;
    case 302: case 303: {  // Connect(SecurityConfig, UserConfig, s32 version, u32 option; NetworkInfo) /
                           // ConnectPrivate(SecurityConfig, SecurityParameter, UserConfig, s32 version, u32 option, pad, NetworkConfig)
        NEED(g.state == ST_STATION);
        char ifname[32];
        local_ipv4(&g.ip, &g.mask, ifname, sizeof ifname);
        const uint8_t *user, *ni = NULL;
        int16_t version;
        if (req->cmd == 302) {
            IpcBuf *x = in_buf(req, 0);
            ni = x && x->size >= 0x480 ? (const uint8_t *)(uintptr_t)x->addr : NULL;
            user = req->data + 0x44, version = (int16_t)IN(int32_t, 0x74);
        } else {  // the network of the last scan with this session id
            const uint8_t *sp = req->data + 0x44;
            user = req->data + 0x64, version = (int16_t)IN(int32_t, 0x94);
            for (int i = 0; i < g.nresults && !ni; i++) if (!memcmp(g.results[i] + NI_SESSION, sp + 0x10, 0x10)) ni = g.results[i];
            memcpy(g.config, req->data + 0xa0, 0x20);
        }
        if (!ni) { LOG("[ldn] Connect: no such network in the last scan\n"); resp->result = RESULT_NO_NETWORK; break; }
        uint8_t target[0x480];
        memcpy(target, ni, 0x480);
        if (req->cmd == 302) memcpy(g.config, target + NI_INTENT, 0x10);
        g.reason = 0;
        resp->result = lan_connect(target, user, version);
        break;
    }
    case 304:  // Disconnect
        NEED(g.state == ST_STATION_CONNECTED);
#ifdef HAVE_LAN
        stream_close(&g.client);
#endif
        g.reason = 1;
        set_state(ST_STATION);
        break;
    case 400: case 402:  // Initialize / InitializeWithVersion
        g.reason = 0;
        local_ipv4(&g.ip, &g.mask, (char[32]){0}, 32);
        lan_start();
        set_state(ST_INIT);
        break;
    case 401:  // Finalize
        lan_stop();
        set_state(ST_NONE);
        break;
    default:
        LOG("[ldn] cmd %u: not handled (ok)\n", req->cmd);
    }
out:
    pthread_mutex_unlock(&g.lock);
}

static void ldn_close(Service *s) {
    (void)s;
    pthread_mutex_lock(&g.lock);
    lan_stop();
    g.state = ST_NONE;
    g.ev = NULL;  // (the next session gets its own event)
    pthread_mutex_unlock(&g.lock);
}

SERVICE("ldn:u", ldn_u) {
    (void)s;
    if (req->cmd == 0) {  // CreateUserLocalCommunicationService
        pthread_mutex_lock(&g.lock);
        for (int i = 0; i < 8; i++) g.station[i].fd = -1;
        g.client.fd = -1;
        g.ev = NULL;
        pthread_mutex_unlock(&g.lock);
        Service *o = service_new("IUserLocalCommunicationService", ldn_user, NULL);
        o->on_close = ldn_close;
        ipc_return_object(resp, o);
    } else LOG("[ldn] ldn:u cmd %u (ok)\n", req->cmd);
}
