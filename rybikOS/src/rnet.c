// rnet - the rybikOS network daemon, written from scratch.
//   rnet daemon     runs in the background from boot: finds network devices, brings them up,
//                   starts wpa_supplicant for Wi-Fi adapters, gets an address with DHCP,
//                   keeps /etc/resolv.conf and /run/rnet/state up to date.
//   rnet status     prints the state file
//
// State file (one line per interface):  name kind state ip gateway dns mac
//   kind: eth | wifi        state: nolink | link | dhcp | up | failed
//
// Wi-Fi itself (scanning, WPA2/WPA3 handshakes) is done by wpa_supplicant; the Network app in the
// desktop talks to it through its control socket in /run/wpa_supplicant.
//
// Testing knobs (RNET_TEST=1): DHCP runs over UDP on 127.0.0.1 (server port 6767, client port 6868),
// interfaces are read from $RNET_SYSNET, nothing on the system is changed, no wpa_supplicant is started.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/if_ether.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef BUILD_EPOCH
#define BUILD_EPOCH 1767225600L   /* a clock earlier than the build is certainly wrong */
#endif

static int testmode;
static const char *run_dir = "/run/rnet";
static const char *sysnet = "/sys/class/net";
static char state_path[200], log_path[200];

/* ------------------------------------------------------------------ small helpers */
static long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    FILE *f = fopen(log_path, "a");
    if (!f)
        return;
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    fprintf(f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int read_text(const char *path, char *out, size_t n)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        out[0] = 0;
        return -1;
    }
    ssize_t r = read(fd, out, n - 1);
    close(fd);
    if (r < 0)
        r = 0;
    out[r] = 0;
    while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == ' '))
        out[--r] = 0;
    return (int)r;
}

static int read_int(const char *path, int def)
{
    char b[40];
    return read_text(path, b, sizeof b) > 0 ? atoi(b) : def;
}

static int write_text(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    ssize_t w = write(fd, s, strlen(s));
    close(fd);
    return w < 0 ? -1 : 0;
}

static int exists(const char *p) { return access(p, F_OK) == 0; }

/* ------------------------------------------------------------------ interface control (real system) */
static void sa_in(struct sockaddr *sa, uint32_t ip_be)
{
    struct sockaddr_in *s = (struct sockaddr_in *)sa;
    memset(s, 0, sizeof *s);
    s->sin_family = AF_INET;
    s->sin_addr.s_addr = ip_be;
}

static int if_flags(const char *name, int set_up)
{
    if (testmode)
        return 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%.15s", name);
    int r = ioctl(s, SIOCGIFFLAGS, &ifr);
    if (r == 0) {
        if (set_up) ifr.ifr_flags |= IFF_UP;
        else ifr.ifr_flags &= ~IFF_UP;
        r = ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    close(s);
    return r;
}

static void lo_up(void)
{
    if (testmode)
        return;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "lo");
    sa_in(&ifr.ifr_addr, htonl(INADDR_LOOPBACK));
    ioctl(s, SIOCSIFADDR, &ifr);
    sa_in(&ifr.ifr_netmask, htonl(0xff000000));
    ioctl(s, SIOCSIFNETMASK, &ifr);
    ioctl(s, SIOCGIFFLAGS, &ifr);
    ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
    ioctl(s, SIOCSIFFLAGS, &ifr);
    close(s);
}

struct lease {
    uint32_t ip, mask, gw, server;
    uint32_t dns[4];
    int ndns;
    uint32_t secs;   /* lease time */
};

static int if_configure(const char *name, const struct lease *l, int metric)
{
    logf_("configure %s ip=%s", name, inet_ntoa(*(struct in_addr *)&l->ip));
    if (testmode)
        return 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%.15s", name);
    sa_in(&ifr.ifr_addr, l->ip);
    if (ioctl(s, SIOCSIFADDR, &ifr) < 0) { close(s); return -1; }
    sa_in(&ifr.ifr_netmask, l->mask ? l->mask : htonl(0xffffff00));
    if (ioctl(s, SIOCSIFNETMASK, &ifr) < 0) { close(s); return -1; }
    if (l->gw) {
        struct rtentry rt;
        memset(&rt, 0, sizeof rt);
        sa_in(&rt.rt_dst, 0);
        sa_in(&rt.rt_genmask, 0);
        sa_in(&rt.rt_gateway, l->gw);
        rt.rt_flags = RTF_UP | RTF_GATEWAY;
        rt.rt_metric = (short)(metric + 1);
        rt.rt_dev = (char *)name;
        if (ioctl(s, SIOCADDRT, &rt) < 0 && errno != EEXIST)
            logf_("route add failed: %s", strerror(errno));
    }
    close(s);
    return 0;
}

static void if_deconfigure(const char *name)
{
    logf_("deconfigure %s", name);
    if (testmode)
        return;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%.15s", name);
    sa_in(&ifr.ifr_addr, 0);
    ioctl(s, SIOCSIFADDR, &ifr);   /* dropping the address also drops the routes through it */
    close(s);
}

/* ------------------------------------------------------------------ DHCP */
static uint16_t ip_checksum(const void *data, int len)
{
    const uint8_t *p = data;
    uint32_t sum = 0;
    for (; len > 1; len -= 2, p += 2)
        sum += (uint32_t)(p[0] << 8 | p[1]);
    if (len)
        sum += (uint32_t)(p[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return htons((uint16_t)~sum);
}

/* Builds the BOOTP/DHCP message itself (no IP/UDP headers). Returns its length. */
static int dhcp_payload(uint8_t *b, int type, uint32_t xid, const uint8_t *mac, uint32_t req_ip, uint32_t server)
{
    memset(b, 0, 320);
    b[0] = 1; b[1] = 1; b[2] = 6;
    b[4] = (uint8_t)(xid >> 24); b[5] = (uint8_t)(xid >> 16); b[6] = (uint8_t)(xid >> 8); b[7] = (uint8_t)xid;
    b[10] = 0x80;   /* broadcast flag: the server answers to everyone, so we can hear it without an address */
    memcpy(b + 28, mac, 6);
    int o = 236;
    b[o++] = 99; b[o++] = 130; b[o++] = 83; b[o++] = 99;
    b[o++] = 53; b[o++] = 1; b[o++] = (uint8_t)type;
    b[o++] = 61; b[o++] = 7; b[o++] = 1; memcpy(b + o, mac, 6); o += 6;
    b[o++] = 12; b[o++] = 7; memcpy(b + o, "rybikos", 7); o += 7;
    if (type == 3) {
        b[o++] = 50; b[o++] = 4; memcpy(b + o, &req_ip, 4); o += 4;
        b[o++] = 54; b[o++] = 4; memcpy(b + o, &server, 4); o += 4;
    }
    b[o++] = 55; b[o++] = 5; b[o++] = 1; b[o++] = 3; b[o++] = 6; b[o++] = 51; b[o++] = 28;
    b[o++] = 255;
    return o < 300 ? 300 : o;
}

/* returns the DHCP message type (2 offer, 5 ack, 6 nak), or 0 if the message is not an answer for us */
static int dhcp_parse(const uint8_t *b, int blen, uint32_t xid, const uint8_t *mac, struct lease *l)
{
    if (blen < 241 || b[0] != 2)
        return 0;
    uint8_t x[4] = {(uint8_t)(xid >> 24), (uint8_t)(xid >> 16), (uint8_t)(xid >> 8), (uint8_t)xid};
    if (memcmp(b + 4, x, 4) || memcmp(b + 28, mac, 6) || b[236] != 99 || b[237] != 130 || b[238] != 83 || b[239] != 99)
        return 0;
    memcpy(&l->ip, b + 16, 4);
    int type = 0;
    for (int i = 240; i < blen;) {
        int code = b[i++];
        if (code == 255)
            break;
        if (code == 0)
            continue;
        if (i >= blen)
            break;
        int len = b[i++];
        if (i + len > blen)
            break;
        const uint8_t *v = b + i;
        switch (code) {
        case 53: type = v[0]; break;
        case 1: if (len >= 4) memcpy(&l->mask, v, 4); break;
        case 3: if (len >= 4) memcpy(&l->gw, v, 4); break;
        case 54: if (len >= 4) memcpy(&l->server, v, 4); break;
        case 51: if (len >= 4) l->secs = (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3]; break;
        case 6:
            for (int k = 0; k + 4 <= len && l->ndns < 4; k += 4)
                memcpy(&l->dns[l->ndns++], v + k, 4);
            break;
        }
        i += len;
    }
    return type;
}

struct dsock {
    int fd;
    struct sockaddr_ll sll;     /* real transport */
    struct sockaddr_in peer;    /* test transport */
};

static int dsock_open(struct dsock *d, const char *ifname)
{
    memset(d, 0, sizeof *d);
    if (testmode) {
        d->fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (d->fd < 0)
            return -1;
        struct sockaddr_in me;
        memset(&me, 0, sizeof me);
        me.sin_family = AF_INET;
        me.sin_port = htons(6868);
        me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int one = 1;
        setsockopt(d->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(d->fd, (struct sockaddr *)&me, sizeof me) < 0) {
            close(d->fd);
            return -1;
        }
        d->peer = me;
        d->peer.sin_port = htons(6767);
        return 0;
    }
    int idx = (int)if_nametoindex(ifname);
    if (!idx)
        return -1;
    d->fd = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));
    if (d->fd < 0)
        return -1;
    d->sll.sll_family = AF_PACKET;
    d->sll.sll_protocol = htons(ETH_P_IP);
    d->sll.sll_ifindex = idx;
    if (bind(d->fd, (struct sockaddr *)&d->sll, sizeof d->sll) < 0) {
        close(d->fd);
        return -1;
    }
    d->sll.sll_halen = 6;
    memset(d->sll.sll_addr, 0xff, 6);
    return 0;
}

static void dsock_send(struct dsock *d, const uint8_t *payload, int plen)
{
    if (testmode) {
        sendto(d->fd, payload, (size_t)plen, 0, (struct sockaddr *)&d->peer, sizeof d->peer);
        return;
    }
    uint8_t pkt[600];
    int udp_len = 8 + plen, tot = 20 + udp_len;
    memset(pkt, 0, 28);
    pkt[0] = 0x45; pkt[2] = (uint8_t)(tot >> 8); pkt[3] = (uint8_t)tot; pkt[8] = 64; pkt[9] = 17;
    memset(pkt + 16, 0xff, 4);   /* from 0.0.0.0 to 255.255.255.255 */
    uint16_t cs = ip_checksum(pkt, 20);
    memcpy(pkt + 10, &cs, 2);
    pkt[21] = 68; pkt[23] = 67;
    pkt[24] = (uint8_t)(udp_len >> 8); pkt[25] = (uint8_t)udp_len;
    memcpy(pkt + 28, payload, (size_t)plen);
    sendto(d->fd, pkt, (size_t)tot, 0, (struct sockaddr *)&d->sll, sizeof d->sll);
}

/* waits up to ms for a DHCP message of type `want`; returns 1 = got it, 0 = timeout, -1 = NAK */
static int dhcp_wait(struct dsock *d, int want, uint32_t xid, const uint8_t *mac, struct lease *l, int ms)
{
    long end = mono_ms() + ms;
    for (;;) {
        long left = end - mono_ms();
        if (left <= 0)
            return 0;
        struct pollfd pf = {d->fd, POLLIN, 0};
        if (poll(&pf, 1, (int)left) <= 0)
            return 0;
        uint8_t buf[1600];
        ssize_t n = recv(d->fd, buf, sizeof buf, 0);
        if (n <= 0)
            continue;
        const uint8_t *b = buf;
        int blen = (int)n;
        if (!testmode) {
            if (n < 28 || (buf[0] >> 4) != 4 || buf[9] != 17)
                continue;
            int ihl = (buf[0] & 15) * 4;
            if (n < ihl + 8 || (buf[ihl + 2] << 8 | buf[ihl + 3]) != 68)
                continue;
            b = buf + ihl + 8;
            blen = (int)n - ihl - 8;
        }
        struct lease tmp;
        memset(&tmp, 0, sizeof tmp);
        int t = dhcp_parse(b, blen, xid, mac, &tmp);
        if (t == want) {
            *l = tmp;
            return 1;
        }
        if (t == 6)
            return -1;
    }
}

static int dhcp(const char *ifname, const uint8_t *mac, struct lease *l)
{
    struct dsock d;
    if (dsock_open(&d, ifname) != 0)
        return -1;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t xid = (uint32_t)(ts.tv_nsec ^ (ts.tv_sec << 12) ^ ((uint32_t)mac[5] << 24) ^ (uint32_t)getpid());
    uint8_t msg[400];
    struct lease offer;
    memset(&offer, 0, sizeof offer);
    int got = 0;
    for (int attempt = 0; attempt < 4 && !got; attempt++) {
        int n = dhcp_payload(msg, 1, xid, mac, 0, 0);
        dsock_send(&d, msg, n);
        got = dhcp_wait(&d, 2, xid, mac, &offer, 2000 + attempt * 500);
    }
    if (got <= 0) {
        close(d.fd);
        return -1;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        int n = dhcp_payload(msg, 3, xid, mac, offer.ip, offer.server);
        dsock_send(&d, msg, n);
        struct lease ack;
        memset(&ack, 0, sizeof ack);
        int r = dhcp_wait(&d, 5, xid, mac, &ack, 2500);
        if (r > 0) {
            *l = ack;
            if (!l->mask)
                l->mask = htonl(0xffffff00);
            if (!l->secs)
                l->secs = 3600;
            close(d.fd);
            return 0;
        }
        if (r < 0)
            break;
    }
    close(d.fd);
    return -1;
}

/* ------------------------------------------------------------------ the clock (TLS needs a sane date) */
static void ntp_if_needed(void)
{
    if (testmode || time(NULL) >= BUILD_EPOCH)
        return;
    static const char *servers[] = {"162.159.200.1", "216.239.35.0", "129.6.15.28"};   /* Cloudflare, Google, NIST */
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return;
    for (int i = 0; i < 3; i++) {
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(123);
        inet_pton(AF_INET, servers[i], &sa.sin_addr);
        uint8_t pkt[48] = {0x1b};
        sendto(s, pkt, sizeof pkt, 0, (struct sockaddr *)&sa, sizeof sa);
        struct pollfd pf = {s, POLLIN, 0};
        uint8_t r[128];
        if (poll(&pf, 1, 2000) > 0 && recv(s, r, sizeof r, 0) >= 48) {
            uint32_t secs = (uint32_t)r[40] << 24 | (uint32_t)r[41] << 16 | (uint32_t)r[42] << 8 | r[43];
            if (secs > 2208988800u) {
                struct timespec t = {.tv_sec = (time_t)(secs - 2208988800u)};
                if (clock_settime(CLOCK_REALTIME, &t) == 0)
                    logf_("clock was wrong, set from %s", servers[i]);
                break;
            }
        }
    }
    close(s);
}

/* ------------------------------------------------------------------ interfaces */
enum { ST_NOLINK, ST_LINK, ST_DHCP, ST_UP, ST_FAILED };
static const char *const st_name[] = {"nolink", "link", "dhcp", "up", "failed"};

struct nif {
    char name[32];
    int wifi, st, seen, metric;
    uint8_t mac[6];
    struct lease lease;
    long renew_at, retry_at, born;
    pid_t wpa;
    int wpa_fails;
    long wpa_retry;
};
static struct nif nifs[8];
static int nnifs;
static int dirty = 1;

static const char *wpa_conf_path(void)
{
    static char p[200];
    if (testmode)
        snprintf(p, sizeof p, "%.150s/wpa.conf", run_dir);
    else if (getenv("RYBIKOS_PERSIST") && getenv("RYBIKOS_PERSIST")[0] == '1')
        snprintf(p, sizeof p, "/data/wifi/wpa.conf");
    else
        snprintf(p, sizeof p, "%.150s/wpa.conf", run_dir);
    return p;
}

static void wpa_start(struct nif *n)
{
    if (testmode || n->wpa > 0 || mono_ms() < n->wpa_retry)
        return;
    const char *conf = wpa_conf_path();
    if (!strncmp(conf, "/data/wifi", 10))
        mkdir("/data/wifi", 0700);
    if (!exists(conf)) {
        FILE *f = fopen(conf, "w");
        if (f) {
            fputs("ctrl_interface=DIR=/run/wpa_supplicant GROUP=0\nupdate_config=1\nap_scan=1\n", f);
            fclose(f);
            chmod(conf, 0600);
        }
    }
    if (!exists("/usr/sbin/wpa_supplicant") && !exists("/sbin/wpa_supplicant")) {
        logf_("wpa_supplicant is not installed in this image: Wi-Fi cannot connect");
        n->wpa_retry = mono_ms() + 3600000L;
        return;
    }
    mkdir("/run/wpa_supplicant", 0755);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
        const char *bin = exists("/usr/sbin/wpa_supplicant") ? "/usr/sbin/wpa_supplicant" : "/sbin/wpa_supplicant";
        char logfile[220];
        snprintf(logfile, sizeof logfile, "%.150s/wpa.log", run_dir);
        execl(bin, "wpa_supplicant", "-i", n->name, "-c", conf, "-f", logfile, (char *)NULL);
        _exit(127);
    }
    n->wpa = pid;
    n->wpa_retry = mono_ms() + 4000;
    logf_("started wpa_supplicant for %s (pid %d)", n->name, (int)pid);
}

static void wpa_reap(void)
{
    int st;
    pid_t p;
    while ((p = waitpid(-1, &st, WNOHANG)) > 0)
        for (int i = 0; i < nnifs; i++)
            if (nifs[i].wpa == p) {
                nifs[i].wpa = 0;
                nifs[i].wpa_fails++;
                logf_("wpa_supplicant for %s exited (%d)", nifs[i].name, st);
                if (nifs[i].wpa_fails >= 6)
                    nifs[i].wpa_retry = mono_ms() + 600000L;
            }
}

static void rfkill_unblock(void)
{
    if (testmode)
        return;
    DIR *d = opendir("/sys/class/rfkill");
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char p[300];
        snprintf(p, sizeof p, "/sys/class/rfkill/%s/soft", e->d_name);
        if (read_int(p, 0) != 0)
            write_text(p, "0");
    }
    closedir(d);
}

static int rfkill_hard(void)
{
    DIR *d = opendir("/sys/class/rfkill");
    if (!d)
        return 0;
    int hard = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char p[300];
        snprintf(p, sizeof p, "/sys/class/rfkill/%s/hard", e->d_name);
        if (read_int(p, 0) == 1)
            hard = 1;
    }
    closedir(d);
    return hard;
}

static int parse_mac(const char *s, uint8_t *mac)
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
        return -1;
    for (int i = 0; i < 6; i++)
        mac[i] = (uint8_t)v[i];
    return 0;
}

static struct nif *find_nif(const char *name)
{
    for (int i = 0; i < nnifs; i++)
        if (!strcmp(nifs[i].name, name))
            return &nifs[i];
    return NULL;
}

static void scan_interfaces(void)
{
    DIR *d = opendir(sysnet);
    if (!d)
        return;
    for (int i = 0; i < nnifs; i++)
        nifs[i].seen = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *nm = e->d_name;
        if (nm[0] == '.' || !strcmp(nm, "lo"))
            continue;
        char p[400], b[64];
        snprintf(p, sizeof p, "%.150s/%.31s/type", sysnet, nm);
        if (read_int(p, 0) != 1)
            continue;   /* only Ethernet-style devices */
        struct nif *n = find_nif(nm);
        if (!n && nnifs < 8) {
            n = &nifs[nnifs++];
            memset(n, 0, sizeof *n);
            snprintf(n->name, sizeof n->name, "%.31s", nm);
            snprintf(p, sizeof p, "%.150s/%.31s/wireless", sysnet, nm);
            char p2[400];
            snprintf(p2, sizeof p2, "%.150s/%.31s/phy80211", sysnet, nm);
            n->wifi = exists(p) || exists(p2);
            snprintf(p, sizeof p, "%.150s/%.31s/address", sysnet, nm);
            read_text(p, b, sizeof b);
            parse_mac(b, n->mac);
            n->metric = n->wifi ? 200 : 100;
            n->st = ST_NOLINK;
            n->born = mono_ms();
            logf_("found %s interface %s %s", n->wifi ? "Wi-Fi" : "network", nm, b);
            dirty = 1;
        }
        if (n)
            n->seen = 1;
    }
    closedir(d);
    for (int i = 0; i < nnifs; i++)
        if (!nifs[i].seen) {
            logf_("interface %s went away", nifs[i].name);
            if (nifs[i].wpa > 0)
                kill(nifs[i].wpa, SIGTERM);
            memmove(&nifs[i], &nifs[i + 1], sizeof nifs[0] * (size_t)(nnifs - i - 1));
            nnifs--;
            i--;
            dirty = 1;
        }
}

static int link_is_up(struct nif *n)
{
    char p[400], oper[40];
    snprintf(p, sizeof p, "%.150s/%.31s/operstate", sysnet, n->name);
    read_text(p, oper, sizeof oper);
    if (n->wifi)
        return !strcmp(oper, "up");     /* set by wpa_supplicant after the WPA handshake succeeded */
    snprintf(p, sizeof p, "%.150s/%.31s/carrier", sysnet, n->name);
    return read_int(p, 0) == 1 && (!strcmp(oper, "up") || !strcmp(oper, "unknown"));
}

static void write_resolv(void)
{
    struct nif *best = NULL;
    for (int i = 0; i < nnifs; i++)
        if (nifs[i].st == ST_UP && (!best || nifs[i].metric < best->metric))
            best = &nifs[i];
    if (testmode)
        return;
    FILE *f = fopen("/etc/resolv.conf", "w");
    if (!f)
        return;
    if (best)
        for (int k = 0; k < best->lease.ndns; k++)
            fprintf(f, "nameserver %s\n", inet_ntoa(*(struct in_addr *)&best->lease.dns[k]));
    if (!best || !best->lease.ndns)
        fputs("nameserver 1.1.1.1\nnameserver 8.8.8.8\n", f);
    fclose(f);
}

static void write_state(void)
{
    char tmp[260];
    snprintf(tmp, sizeof tmp, "%.190s.tmp", state_path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "# name kind state ip gateway dns mac\n");
    if (rfkill_hard())
        fprintf(f, "!rfkill hard\n");
    for (int i = 0; i < nnifs; i++) {
        struct nif *n = &nifs[i];
        char ip[32] = "-", gw[32] = "-", dns[120] = "-", mac[24];
        if (n->st == ST_UP) {
            snprintf(ip, sizeof ip, "%s", inet_ntoa(*(struct in_addr *)&n->lease.ip));
            snprintf(gw, sizeof gw, "%s", n->lease.gw ? inet_ntoa(*(struct in_addr *)&n->lease.gw) : "-");
            dns[0] = 0;
            for (int k = 0; k < n->lease.ndns; k++) {
                if (k) strcat(dns, ",");
                strcat(dns, inet_ntoa(*(struct in_addr *)&n->lease.dns[k]));
            }
            if (!dns[0]) strcpy(dns, "-");
        }
        snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5]);
        fprintf(f, "%s %s %s %s %s %s %s\n", n->name, n->wifi ? "wifi" : "eth", st_name[n->st], ip, gw, dns, mac);
    }
    fclose(f);
    rename(tmp, state_path);
}

static void step_interface(struct nif *n)
{
    long now = mono_ms();
    if (n->wifi) {
        rfkill_unblock();
        wpa_start(n);
    }
    int up = link_is_up(n);
    switch (n->st) {
    case ST_NOLINK:
    case ST_LINK:
        if (!n->born) n->born = now;
        if_flags(n->name, 1);
        if (up && now >= n->retry_at) {
            n->st = ST_DHCP;
            dirty = 1;
            write_state();
            logf_("%s: link is up, asking for an address", n->name);
            struct lease l;
            memset(&l, 0, sizeof l);
            if (dhcp(n->name, n->mac, &l) == 0 && if_configure(n->name, &l, n->metric) == 0) {
                n->lease = l;
                n->st = ST_UP;
                n->renew_at = now + (long)(l.secs > 120 ? l.secs : 120) * 500L;
                logf_("%s: address %s", n->name, inet_ntoa(*(struct in_addr *)&l.ip));
                write_resolv();
                ntp_if_needed();
            } else {
                n->st = ST_FAILED;
                n->retry_at = now + 8000;
                logf_("%s: DHCP failed", n->name);
            }
            dirty = 1;
        } else if (!up && n->st != ST_NOLINK) {
            n->st = ST_NOLINK;
            dirty = 1;
        } else if (up && n->st == ST_NOLINK) {
            n->st = ST_LINK;
            dirty = 1;
        }
        break;
    case ST_FAILED:
        if (now >= n->retry_at) {
            n->st = up ? ST_LINK : ST_NOLINK;
            dirty = 1;
        }
        break;
    case ST_UP:
        if (!up) {
            if_deconfigure(n->name);
            memset(&n->lease, 0, sizeof n->lease);
            n->st = ST_NOLINK;
            write_resolv();
            dirty = 1;
        } else if (now >= n->renew_at) {
            struct lease l;
            memset(&l, 0, sizeof l);
            if (dhcp(n->name, n->mac, &l) == 0) {
                if (l.ip != n->lease.ip || l.gw != n->lease.gw) {
                    if_deconfigure(n->name);
                    if_configure(n->name, &l, n->metric);
                }
                n->lease = l;
                write_resolv();
                dirty = 1;
            }
            n->renew_at = now + (long)(n->lease.secs > 120 ? n->lease.secs : 120) * (n->lease.secs ? 500L : 60000L);
            if (now + 1000 > n->renew_at)
                n->renew_at = now + 60000;
        }
        break;
    }
}

/* ------------------------------------------------------------------ firmware and drivers */
/* Wi-Fi firmware lives on the data partition (/data/firmware). The drivers are built into the kernel and
   probe before that partition is mounted, so firmware loading fails at first: point the kernel at
   /data/firmware and ask it to probe the unclaimed devices again. */
static int count_phys(void)
{
    DIR *d = opendir("/sys/class/ieee80211");
    int n = 0;
    struct dirent *e;
    if (!d)
        return 0;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n;
}

/* force: also take away and hand back Wi-Fi cards whose driver is bound but never produced a radio (the driver
   gave up because the firmware was not there yet and stays bound until its own timeout) */
static void reprobe_devices(int force)
{
    if (testmode)
        return;
    int phys = count_phys();
    DIR *d = opendir("/sys/bus/pci/devices");
    struct dirent *e;
    int n = 0;
    if (d) {
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.')
                continue;
            char p[300], cls[40], drv[200] = "";
            snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/class", e->d_name);
            read_text(p, cls, sizeof cls);
            if (strncmp(cls, "0x02", 4) != 0)   /* network controllers only */
                continue;
            snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/driver", e->d_name);
            ssize_t r = readlink(p, drv, sizeof drv - 1);
            if (r > 0) {
                drv[r] = 0;
                if (!force || phys > 0 || strncmp(cls, "0x0280", 6) != 0)
                    continue;
                const char *sl = strrchr(drv, '/');
                logf_("%s: driver %s is bound but there is no Wi-Fi radio: unbinding to try again", e->d_name, sl ? sl + 1 : drv);
                snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/driver/unbind", e->d_name);
                write_text(p, e->d_name);
            }
            write_text("/sys/bus/pci/drivers_probe", e->d_name);
            n++;
        }
        closedir(d);
    }
    d = opendir("/sys/bus/usb/devices");
    if (d) {
        while ((e = readdir(d))) {
            if (!strchr(e->d_name, ':'))
                continue;   /* interfaces look like 1-2:1.0 */
            char p[300];
            snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/driver", e->d_name);
            if (exists(p))
                continue;
            write_text("/sys/bus/usb/drivers_probe", e->d_name);
            n++;
        }
        closedir(d);
    }
    logf_("asked the kernel to probe %d device(s) again (%d Wi-Fi radio(s) known)", n, phys);
}

/* what network hardware there is, for the log */
static void log_hardware(void)
{
    DIR *d = opendir("/sys/bus/pci/devices");
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char p[300], cls[40], ven[24], dev[24], drv[200] = "none";
        snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/class", e->d_name);
        read_text(p, cls, sizeof cls);
        if (strncmp(cls, "0x02", 4) != 0)
            continue;
        snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/vendor", e->d_name);
        read_text(p, ven, sizeof ven);
        snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/device", e->d_name);
        read_text(p, dev, sizeof dev);
        snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/driver", e->d_name);
        char l[200];
        ssize_t r = readlink(p, l, sizeof l - 1);
        if (r > 0) {
            l[r] = 0;
            const char *sl = strrchr(l, '/');
            snprintf(drv, sizeof drv, "%.150s", sl ? sl + 1 : l);
        }
        logf_("network card %s id %s:%s class %s driver %s", e->d_name, ven, dev, cls, drv);
    }
    closedir(d);
}

static void setup_firmware(void)
{
    if (testmode)
        return;
    if (exists("/data/firmware")) {
        if (write_text("/sys/module/firmware_class/parameters/path", "/data/firmware") == 0)
            logf_("firmware folder: /data/firmware");
        else
            logf_("cannot set the firmware folder: %s", strerror(errno));
    } else {
        logf_("no /data/firmware folder: Wi-Fi adapters that need firmware will not work");
    }
    log_hardware();
    reprobe_devices(0);
}

/* ------------------------------------------------------------------ main */
static volatile sig_atomic_t quit;
static void on_term(int s) { (void)s; quit = 1; }

static int daemon_main(void)
{
    mkdir("/run", 0755);
    mkdir(run_dir, 0755);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGPIPE, SIG_IGN);
    logf_("rnet started");
    lo_up();
    setup_firmware();
    /* more tries while there is no Wi-Fi: drivers can need a while to give up (about 60 s) before a new try works */
    static const long retry_at[] = {10000, 30000, 70000, 130000, 250000};
    int nretry = 0;
    long t_start = mono_ms(), last_state = 0;
    while (!quit) {
        scan_interfaces();
        int have_wifi = 0;
        for (int i = 0; i < nnifs; i++) {
            if (nifs[i].wifi) have_wifi = 1;
            step_interface(&nifs[i]);
        }
        if (!testmode)
            wpa_reap();
        if (!have_wifi && nretry < 5 && mono_ms() - t_start > retry_at[nretry]) {
            nretry++;
            reprobe_devices(1);
        }
        long now = mono_ms();
        if (dirty || now - last_state > 5000) {
            write_state();
            dirty = 0;
            last_state = now;
        }
        usleep(testmode ? 200000 : 1000000);
        if (testmode && getenv("RNET_ONESHOT")) {
            static int rounds;
            if (++rounds > atoi(getenv("RNET_ONESHOT")))
                break;
        }
    }
    for (int i = 0; i < nnifs; i++)
        if (nifs[i].wpa > 0)
            kill(nifs[i].wpa, SIGTERM);
    return 0;
}

int main(int argc, char **argv)
{
    testmode = getenv("RNET_TEST") != NULL;
    if (testmode) {
        if (getenv("RNET_RUN")) run_dir = getenv("RNET_RUN");
        if (getenv("RNET_SYSNET")) sysnet = getenv("RNET_SYSNET");
    }
    snprintf(state_path, sizeof state_path, "%.150s/state", run_dir);
    snprintf(log_path, sizeof log_path, "%.150s/log", run_dir);
    if (argc >= 2 && !strcmp(argv[1], "daemon"))
        return daemon_main();
    if (argc >= 2 && !strcmp(argv[1], "status")) {
        FILE *f = fopen(state_path, "r");
        if (!f) {
            puts("rnet is not running (no state file)");
            return 1;
        }
        char l[300];
        while (fgets(l, sizeof l, f))
            fputs(l, stdout);
        fclose(f);
        return 0;
    }
    fprintf(stderr, "usage: rnet daemon | rnet status\n");
    return 1;
}
