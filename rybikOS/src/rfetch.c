// rfetch - the rybikOS network client, written from scratch.
//   rfetch URL        download a page over HTTP/HTTPS (sets up the network first if needed)
//   rfetch --up       just bring the network up (DHCP) and exit
//
// Output goes to stdout as a tiny protocol the browser reads:
//   @msg text         progress message
//   @status 200       HTTP status           @url ...   final URL after redirects
//   @type text/html   content type          @len N     content length when known
//   @end              the page body follows immediately
//   @error text       something went wrong (exit status 1, no body)
//
// The network itself (Ethernet, Wi-Fi, DHCP) is brought up by the rnet daemon; rfetch reads its state file.
// DNS is our own resolver (UDP). HTTPS uses mbedTLS with the system CA bundle.
//
// Testing knobs: RFETCH_NONET=1 (don't touch interfaces), RFETCH_STATE=file, --ca FILE, --resolve host=ip
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/version.h"
#include "mbedtls/x509_crt.h"
#if MBEDTLS_VERSION_MAJOR >= 3
#include "psa/crypto.h"
#endif

#include "urlutil.h"

#define MAX_BODY (8L * 1024 * 1024)

static const char *state_file = "/run/rnet/state";
static const char *ca_file = "/etc/ssl/certs/ca-certificates.crt";
static uint32_t dns_servers[6];
static int ndns;
static char fake_host[256], fake_ip[64];

/* ------------------------------------------------------------------ output */
static void emit(const char *fmt, ...)
{
    char buf[1200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof buf - 2)
        n = sizeof buf - 2;
    buf[n++] = '\n';
    for (int off = 0; off < n;) {
        ssize_t w = write(1, buf + off, n - off);
        if (w <= 0)
            return;
        off += (int)w;
    }
}
#define MSG(...) do { char m_[1100]; snprintf(m_, sizeof m_, __VA_ARGS__); emit("@msg %s", m_); } while (0)
static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...)
{
    char m[1000];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    emit("@error %s", m);
    exit(1);
}

static void write_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            exit(2);   // the reader went away
        }
        c += w;
        n -= (size_t)w;
    }
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* ------------------------------------------------------------------ DNS */
/* /run/rnet/state is written by the rnet daemon: "name kind state ip gateway dns mac" per interface */
static int net_is_up;
static void load_state(void)
{
    ndns = 0;
    net_is_up = 0;
    FILE *f = fopen(state_file, "r");
    if (!f)
        return;
    char l[300];
    while (fgets(l, sizeof l, f)) {
        char name[40], kind[16], st[16], ip[40], gw[40], dns[160], mac[40];
        if (l[0] == '#' || sscanf(l, "%39s %15s %15s %39s %39s %159s %39s", name, kind, st, ip, gw, dns, mac) < 6)
            continue;
        if (strcmp(st, "up") != 0)
            continue;
        net_is_up = 1;
        char *save = NULL;
        for (char *tok = strtok_r(dns, ",", &save); tok && ndns < 4; tok = strtok_r(NULL, ",", &save)) {
            struct in_addr a;
            if (inet_pton(AF_INET, tok, &a) == 1)
                dns_servers[ndns++] = a.s_addr;
        }
        break;
    }
    fclose(f);
}

static void load_resolv_conf(void)
{
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f)
        return;
    char l[256];
    while (fgets(l, sizeof l, f) && ndns < 4) {
        struct in_addr a;
        if (!strncmp(l, "nameserver", 10) && inet_pton(AF_INET, strtok(l + 10, " \t\n"), &a) == 1)
            dns_servers[ndns++] = a.s_addr;
    }
    fclose(f);
}

static int dns_query(uint32_t server_be, const char *name, uint32_t *out)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    sa.sin_addr.s_addr = server_be;
    uint8_t q[600];
    int n = 0;
    uint16_t id = (uint16_t)(now_ms() ^ getpid() ^ rand());
    q[n++] = id >> 8; q[n++] = (uint8_t)id; q[n++] = 1; q[n++] = 0;   // recursion desired
    q[n++] = 0; q[n++] = 1; memset(q + n, 0, 6); n += 6;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        if (len <= 0 || len > 63 || n + len + 6 > (int)sizeof q) {
            close(s);
            return -1;
        }
        q[n++] = (uint8_t)len;
        memcpy(q + n, p, len);
        n += len;
        p += len + (dot ? 1 : 0);
    }
    q[n++] = 0; q[n++] = 0; q[n++] = 1; q[n++] = 0; q[n++] = 1;   // type A, class IN
    if (sendto(s, q, n, 0, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(s);
        return -1;
    }
    long end = now_ms() + 2000;
    for (;;) {
        long left = end - now_ms();
        struct pollfd pf = {s, POLLIN, 0};
        if (left <= 0 || poll(&pf, 1, (int)left) <= 0) {
            close(s);
            return -1;
        }
        uint8_t r[1500];
        ssize_t rn = recv(s, r, sizeof r, 0);
        if (rn < 12 || (r[0] << 8 | r[1]) != id || !(r[2] & 0x80))
            continue;
        close(s);
        if ((r[3] & 15) != 0)
            return -1;
        int qd = r[4] << 8 | r[5], an = r[6] << 8 | r[7];
        int i = 12;
        for (int k = 0; k < qd; k++) {
            while (i < rn && r[i]) i += (r[i] & 0xc0) == 0xc0 ? 2 : r[i] + 1;
            if (i < rn && (r[i] & 0xc0) == 0xc0) i += 2; else i++;
            i += 4;
        }
        for (int k = 0; k < an && i < rn; k++) {
            while (i < rn && r[i] && (r[i] & 0xc0) != 0xc0) i += r[i] + 1;
            i += (i < rn && (r[i] & 0xc0) == 0xc0) ? 2 : 1;
            if (i + 10 > rn) break;
            int type = r[i] << 8 | r[i + 1], rdlen = r[i + 8] << 8 | r[i + 9];
            i += 10;
            if (type == 1 && rdlen == 4 && i + 4 <= rn) {
                memcpy(out, r + i, 4);
                return 0;
            }
            i += rdlen;
        }
        return -1;
    }
}

static int resolve(const char *host, uint32_t *ip_be)
{
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) == 1) {
        *ip_be = a.s_addr;
        return 0;
    }
    if (fake_host[0] && !strcmp(host, fake_host) && inet_pton(AF_INET, fake_ip, &a) == 1) {
        *ip_be = a.s_addr;
        return 0;
    }
    if (!strcmp(host, "localhost")) {
        *ip_be = htonl(INADDR_LOOPBACK);
        return 0;
    }
    FILE *f = fopen("/etc/hosts", "r");
    if (f) {
        char l[300];
        while (fgets(l, sizeof l, f)) {
            char *save, *addr = strtok_r(l, " \t\n", &save);
            if (!addr || addr[0] == '#' || inet_pton(AF_INET, addr, &a) != 1)
                continue;
            char *nm;
            while ((nm = strtok_r(NULL, " \t\n", &save)))
                if (!strcasecmp(nm, host)) {
                    fclose(f);
                    *ip_be = a.s_addr;
                    return 0;
                }
        }
        fclose(f);
    }
    uint32_t list[8];
    int n = 0;
    for (int i = 0; i < ndns && n < 6; i++)
        list[n++] = dns_servers[i];
    struct in_addr fb;
    inet_pton(AF_INET, "1.1.1.1", &fb); list[n++] = fb.s_addr;
    inet_pton(AF_INET, "8.8.8.8", &fb); list[n++] = fb.s_addr;
    for (int round = 0; round < 2; round++)
        for (int i = 0; i < n; i++)
            if (dns_query(list[i], host, ip_be) == 0)
                return 0;
    return -1;
}

/* ------------------------------------------------------------------ network state */
/* The rnet daemon (started at boot) brings up Ethernet and Wi-Fi; here we only check that it did. */
static void ensure_net(void)
{
    load_state();
    if (getenv("RFETCH_NONET")) {
        load_resolv_conf();
        return;
    }
    if (!net_is_up)
        die("Not connected to a network. Open Network in the start menu to join Wi-Fi, or plug in an Ethernet cable "
            "(a phone with USB tethering works too).");
}

/* ------------------------------------------------------------------ connections (plain or TLS) */
struct conn {
    int fd, tls;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
};

static int tls_send_cb(void *ctx, const unsigned char *buf, size_t len)
{
    int fd = *(int *)ctx;
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    if (n < 0)
        return errno == EINTR ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
    return (int)n;
}
static int tls_recv_cb(void *ctx, unsigned char *buf, size_t len)
{
    int fd = *(int *)ctx;
    ssize_t n = recv(fd, buf, len, 0);
    if (n < 0)
        return errno == EINTR ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
    return (int)n;   // 0 = closed
}

static int tcp_connect(uint32_t ip_be, int port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
    fcntl(s, F_SETFL, O_NONBLOCK);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = ip_be;
    int r = connect(s, (struct sockaddr *)&sa, sizeof sa);
    if (r < 0 && errno != EINPROGRESS) {
        close(s);
        return -1;
    }
    struct pollfd pf = {s, POLLOUT, 0};
    if (r < 0 && poll(&pf, 1, 10000) <= 0) {
        close(s);
        errno = ETIMEDOUT;
        return -1;
    }
    int err = 0;
    socklen_t el = sizeof err;
    getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
    if (err) {
        close(s);
        errno = err;
        return -1;
    }
    fcntl(s, F_SETFL, 0);
    struct timeval tv = {20, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return s;
}

static void conn_close(struct conn *c)
{
    if (c->tls) {
        mbedtls_ssl_close_notify(&c->ssl);
        mbedtls_ssl_free(&c->ssl);
        mbedtls_ssl_config_free(&c->conf);
        mbedtls_x509_crt_free(&c->ca);
        mbedtls_ctr_drbg_free(&c->drbg);
        mbedtls_entropy_free(&c->entropy);
    }
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}

static int tls_start(struct conn *c, const char *host)
{
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_x509_crt_init(&c->ca);
    mbedtls_entropy_init(&c->entropy);
    mbedtls_ctr_drbg_init(&c->drbg);
    c->tls = 1;
#if MBEDTLS_VERSION_MAJOR >= 3
    psa_crypto_init();
#endif
    if (mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->entropy, (const unsigned char *)"rfetch", 6) != 0)
        die("Secure connection: no random numbers available");
    int r = mbedtls_x509_crt_parse_file(&c->ca, ca_file);
    if (r < 0 || c->ca.version == 0)
        die("Secure connection: cannot read the certificate list (%s)", ca_file);
    if (mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        die("Secure connection: setup failed");
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&c->conf, &c->ca, NULL);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);
    if (mbedtls_ssl_setup(&c->ssl, &c->conf) != 0 || mbedtls_ssl_set_hostname(&c->ssl, host) != 0)
        die("Secure connection: setup failed");
    mbedtls_ssl_set_bio(&c->ssl, &c->fd, tls_send_cb, tls_recv_cb, NULL);
    while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        char eb[200], vb[300] = "";
        mbedtls_strerror(r, eb, sizeof eb);
        if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
            uint32_t fl = mbedtls_ssl_get_verify_result(&c->ssl);
            mbedtls_x509_crt_verify_info(vb, sizeof vb, "", fl);
            for (char *p = vb; *p; p++)
                if (*p == '\n')
                    *p = ' ';
            die("The website's security certificate is not trusted: %s (if the date is wrong, check the clock)", vb);
        }
        die("Secure connection to %s failed: %s", host, eb);
    }
    return 0;
}

static ssize_t conn_read(struct conn *c, void *buf, size_t n)
{
    if (!c->tls) {
        for (;;) {
            ssize_t r = recv(c->fd, buf, n, 0);
            if (r < 0 && errno == EINTR)
                continue;
            return r;
        }
    }
    for (;;) {
        int r = mbedtls_ssl_read(&c->ssl, buf, n);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            return 0;
        if (r < 0)
            return (r == MBEDTLS_ERR_NET_RECV_FAILED && (errno == EAGAIN || errno == EWOULDBLOCK)) ? -1 : 0;
        return r;
    }
}

static int conn_write_all(struct conn *c, const char *p, size_t n)
{
    while (n) {
        ssize_t w;
        if (c->tls) {
            int r = mbedtls_ssl_write(&c->ssl, (const unsigned char *)p, n);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;
            w = r;
        } else {
            w = send(c->fd, p, n, MSG_NOSIGNAL);
            if (w < 0 && errno == EINTR)
                continue;
        }
        if (w <= 0)
            return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* ------------------------------------------------------------------ HTTP */
struct bodyrd {
    struct conn *c;
    unsigned char rb[32768];   // must hold everything that can arrive together with the headers (hdr is 32 KB)
    int rpos, rlen, chunked, have_len, done;
    long remain;
};

static int br_fill(struct bodyrd *b)
{
    if (b->rpos < b->rlen)
        return 1;
    ssize_t n = conn_read(b->c, b->rb, sizeof b->rb);
    if (n <= 0)
        return 0;
    b->rpos = 0;
    b->rlen = (int)n;
    return 1;
}
static int br_getc(struct bodyrd *b) { return br_fill(b) ? b->rb[b->rpos++] : -1; }

static ssize_t body_read(struct bodyrd *b, unsigned char *out, size_t max)
{
    if (b->done)
        return 0;
    if (b->chunked) {
        if (b->remain == 0) {
            char line[40];
            for (;;) {   // skip the CRLF after the previous chunk, then read the size
                int i = 0, c;
                while ((c = br_getc(b)) >= 0 && c != '\n')
                    if (i < 39 && c != '\r')
                        line[i++] = (char)c;
                if (c < 0) { b->done = 1; return 0; }
                line[i] = 0;
                if (i == 0)
                    continue;
                b->remain = strtol(line, NULL, 16);
                break;
            }
            if (b->remain <= 0) { b->done = 1; return 0; }
        }
    } else if (b->have_len && b->remain <= 0) {
        b->done = 1;
        return 0;
    }
    if (!br_fill(b)) { b->done = 1; return 0; }
    size_t n = (size_t)(b->rlen - b->rpos);
    if (n > max) n = max;
    if ((b->chunked || b->have_len) && (long)n > b->remain) n = (size_t)b->remain;
    memcpy(out, b->rb + b->rpos, n);
    b->rpos += (int)n;
    if (b->chunked || b->have_len)
        b->remain -= (long)n;
    return (ssize_t)n;
}

static int header_value(const char *hdrs, const char *name, char *out, size_t outn)
{
    size_t nl = strlen(name);
    for (const char *p = hdrs; *p;) {
        const char *e = strstr(p, "\r\n");
        size_t ll = e ? (size_t)(e - p) : strlen(p);
        if (ll > nl && !strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t')
                v++;
            size_t vl = (size_t)(p + ll - v);
            if (vl >= outn) vl = outn - 1;
            memcpy(out, v, vl);
            out[vl] = 0;
            return 1;
        }
        if (!e) break;
        p = e + 2;
    }
    return 0;
}

static void fetch(const char *start_url)
{
    char url[2200];
    snprintf(url, sizeof url, "%s", start_url);
    for (int hop = 0; hop < 9; hop++) {
        struct url u;
        if (url_parse(url, &u) != 0)
            die("Cannot open \"%s\": only http:// and https:// addresses work.", url);
        MSG("Looking up %s ...", u.host);
        uint32_t ip;
        if (resolve(u.host, &ip) != 0)
            die("Could not find \"%s\". Check the address (and that the network works).", u.host);
        MSG("Connecting to %s ...", u.host);
        struct conn c;
        memset(&c, 0, sizeof c);
        c.fd = tcp_connect(ip, u.port);
        if (c.fd < 0)
            die("Could not connect to %s: %s", u.host, strerror(errno));
        if (!strcmp(u.scheme, "https")) {
            MSG("Secure handshake with %s ...", u.host);
            tls_start(&c, u.host);
        }
        char req[3400];
        int defport = !strcmp(u.scheme, "https") ? 443 : 80;
        char hostport[300];
        if (u.port == defport)
            snprintf(hostport, sizeof hostport, "%s", u.host);
        else
            snprintf(hostport, sizeof hostport, "%s:%d", u.host, u.port);
        int rn = snprintf(req, sizeof req,
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Mozilla/5.0 (X11; Linux x86_64) rybikOS-browser/2.0\r\n"
                          "Accept: text/html,text/plain;q=0.9,*/*;q=0.5\r\nAccept-Language: en\r\n"
                          "Accept-Encoding: identity\r\nConnection: close\r\n\r\n",
                          u.path, hostport);
        if (conn_write_all(&c, req, rn) != 0)
            die("Could not send the request to %s", u.host);
        MSG("Waiting for %s ...", u.host);

        static char hdr[32768];
        int hl = 0, hend = -1;
        while (hend < 0 && hl < (int)sizeof hdr - 1) {
            ssize_t n = conn_read(&c, hdr + hl, sizeof hdr - 1 - hl);
            if (n <= 0)
                die("%s closed the connection without answering", u.host);
            hl += (int)n;
            hdr[hl] = 0;
            char *e = strstr(hdr, "\r\n\r\n");
            if (e)
                hend = (int)(e - hdr);
        }
        if (hend < 0)
            die("The answer from %s was not understood", u.host);
        hdr[hend] = 0;
        int status = 0;
        if (sscanf(hdr, "HTTP/%*d.%*d %d", &status) != 1)
            die("The answer from %s was not understood", u.host);
        char loc[2100] = "", type[200] = "", clen[40] = "", te[60] = "", enc[60] = "";
        const char *hv = strstr(hdr, "\r\n");
        hv = hv ? hv + 2 : "";
        header_value(hv, "Location", loc, sizeof loc);
        header_value(hv, "Content-Type", type, sizeof type);
        header_value(hv, "Content-Length", clen, sizeof clen);
        header_value(hv, "Transfer-Encoding", te, sizeof te);
        header_value(hv, "Content-Encoding", enc, sizeof enc);
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && loc[0]) {
            char next[2200];
            url_join(url, loc, next, sizeof next);
            snprintf(url, sizeof url, "%s", next);
            conn_close(&c);
            MSG("Redirected to %s", url);
            continue;
        }
        if (enc[0] && strcasecmp(enc, "identity"))
            die("The server sent compressed data (%s), which is not supported.", enc);
        emit("@status %d", status);
        emit("@url %s", url);
        if (type[0])
            emit("@type %s", type);
        if (clen[0])
            emit("@len %s", clen);
        emit("@end");

        struct bodyrd b;
        memset(&b, 0, sizeof b);
        b.c = &c;
        // bytes that arrived together with the headers
        int left = hl - (hend + 4);
        if (left > 0 && left <= (int)sizeof b.rb) {   // always true: hdr is not bigger than rb
            memcpy(b.rb, hdr + hend + 4, left);
            b.rlen = left;
        }
        if (!strncasecmp(te, "chunked", 7))
            b.chunked = 1;
        else if (clen[0]) {
            b.have_len = 1;
            b.remain = atol(clen);
        }
        long total = 0;
        unsigned char out[16384];
        ssize_t n;
        while (total < MAX_BODY && (n = body_read(&b, out, sizeof out)) > 0) {
            write_all(1, out, (size_t)n);
            total += n;
        }
        conn_close(&c);
        return;
    }
    die("Too many redirects");
}

int main(int argc, char **argv)
{
    const char *target = NULL;
    int up_only = 0;
    if (getenv("RFETCH_STATE"))
        state_file = getenv("RFETCH_STATE");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--up"))
            up_only = 1;
        else if (!strcmp(argv[i], "--ca") && i + 1 < argc)
            ca_file = argv[++i];
        else if (!strcmp(argv[i], "--resolve") && i + 1 < argc) {
            char *eq = strchr(argv[++i], '=');
            if (eq) {
                *eq = 0;
                snprintf(fake_host, sizeof fake_host, "%s", argv[i]);
                snprintf(fake_ip, sizeof fake_ip, "%s", eq + 1);
            }
        } else
            target = argv[i];
    }
    srand((unsigned)(now_ms() ^ getpid()));
    ensure_net();
    if (up_only) {
        emit("@msg Network is ready");
        return 0;
    }
    if (!target)
        die("usage: rfetch URL");
    fetch(target);
    return 0;
}
