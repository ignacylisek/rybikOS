// gui_media.h - pictures, video and audio for the browser. Included from gui_browser.h.
//  Pictures: fetched by rfetch (several at a time), decoded by imgdec.h in a child process (so a big photo never freezes the
//            desktop and a broken file cannot crash it), cached for the page.
//  Video/audio: one player at a time: the rplay program (which runs ffmpeg and plays the sound) sends frames through a pipe.
#include "imgdec.h"
#include <sys/wait.h>

#define MAX_BIMG 300
#define MAX_BVID 400
#define BS_VID 62000                    /* hot-region ids: BS_VID + video * 8 + action (must stay below 65536) */
#define IMG_BUDGET (200L * 1000 * 1000)  /* bytes of decoded pictures kept for a page */
#define MEDIA_PARALLEL_FETCH 4
#define MEDIA_PARALLEL_DECODE 2

static void do_layout(int width);
static int first_visible(int y);
static void br_media_tick_update(void);

/* ================================================================== drawing a picture */
/* Draws px (sw x sh, 0xAARRGGBB) into the rectangle dx,dy,dw,dh of the current buffer, clipped. Smooth when enlarging. */
static void blit_img(int dx, int dy, int dw, int dh, const uint32_t *px, int sw, int sh)
{
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0)
        return;
    int x0 = imax(dx, clx0), y0 = imax(dy, cly0), x1 = imin(dx + dw, clx1), y1 = imin(dy + dh, cly1);
    if (x1 <= x0 || y1 <= y0)
        return;
#ifdef RGUI_TEST
    if (tc_on && (x1 - x0) * (y1 - y0) >= 600)
        tc_cover(x0, y0, x1, y1);
#endif
    int up = dw > sw || dh > sh;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = gx + (size_t)y * W;
        if (!up) {
            const uint32_t *srow = px + (size_t)((long)(y - dy) * sh / dh) * sw;
            for (int x = x0; x < x1; x++) {
                uint32_t p = srow[(long)(x - dx) * sw / dw];
                uint32_t a = p >> 24;
                if (a == 255) d[x] = p & 0xFFFFFF;
                else if (a) d[x] = mix(d[x], p & 0xFFFFFF, (int)(a + (a >> 7)));
            }
        } else {
            /* bilinear, 8 bit fractions */
            long fy = ((long)(2 * (y - dy) + 1) * sh * 128) / dh - 128;
            int sy0 = (int)(fy >> 8), ay = (int)(fy & 255), sy1 = sy0 + 1;
            if (sy0 < 0) sy0 = 0;
            if (sy1 < 0) sy1 = 0;
            if (sy0 >= sh) sy0 = sh - 1;
            if (sy1 >= sh) sy1 = sh - 1;
            const uint32_t *r0 = px + (size_t)sy0 * sw, *r1 = px + (size_t)sy1 * sw;
            for (int x = x0; x < x1; x++) {
                long fx = ((long)(2 * (x - dx) + 1) * sw * 128) / dw - 128;
                int sx0 = (int)(fx >> 8), ax = (int)(fx & 255), sx1 = sx0 + 1;
                if (sx0 < 0) sx0 = 0;
                if (sx1 < 0) sx1 = 0;
                if (sx0 >= sw) sx0 = sw - 1;
                if (sx1 >= sw) sx1 = sw - 1;
                uint32_t p00 = r0[sx0], p01 = r0[sx1], p10 = r1[sx0], p11 = r1[sx1];
                uint32_t out = 0;
                for (int sh_ = 0; sh_ <= 24; sh_ += 8) {
                    int a = (int)(p00 >> sh_ & 255), b = (int)(p01 >> sh_ & 255), c = (int)(p10 >> sh_ & 255), e = (int)(p11 >> sh_ & 255);
                    int top = a * (256 - ax) + b * ax, bot = c * (256 - ax) + e * ax;
                    out |= (uint32_t)((top * (256 - ay) + bot * ay) >> 16) << sh_;
                }
                uint32_t a = out >> 24;
                if (a >= 250) d[x] = out & 0xFFFFFF;
                else if (a) d[x] = mix(d[x], out & 0xFFFFFF, (int)(a + (a >> 7)));
            }
        }
    }
}

/* A video picture already has the size of its box (the player scales it): copy the rows, no per-pixel maths. */
static void blit_frame(int dx, int dy, int dw, int dh, const uint32_t *px, int sw, int sh)
{
    if (sw != dw || sh != dh) {
        blit_img(dx, dy, dw, dh, px, sw, sh);
        return;
    }
    int x0 = imax(dx, clx0), y0 = imax(dy, cly0), x1 = imin(dx + dw, clx1), y1 = imin(dy + dh, cly1);
    if (x1 <= x0 || y1 <= y0)
        return;
#ifdef RGUI_TEST
    if (tc_on && (x1 - x0) * (y1 - y0) >= 600)
        tc_cover(x0, y0, x1, y1);
#endif
    for (int y = y0; y < y1; y++) {
        const uint32_t *src = px + (size_t)(y - dy) * sw + (x0 - dx);
        uint32_t *d = gx + (size_t)y * W + x0;
        for (int x = 0; x < x1 - x0; x++)
            d[x] = src[x] & 0xFFFFFF;
    }
}

/* ================================================================== pictures: fetch, decode, keep */
enum { BI_NEW, BI_FETCH, BI_DECODE, BI_READY, BI_FAIL };

struct bimg {
    char url[2100];
    int state;
    int w, h;
    uint32_t *px;
    /* fetch */
    pid_t fpid;
    int ffd;
    char *rx;
    size_t rxlen, rxcap, rxscan, rxbody;
    int hdr_done, status;
    char type[100], err[160];
    /* decode */
    pid_t dpid;
    int dfd;
    uint8_t hdr[8];
    size_t hgot;
    uint8_t *dbuf;
    size_t dgot, dneed;
    uint32_t dw, dh;
};
static struct bimg *bimgs;
static int nbimgs;
static long img_bytes;
static int bimg_hold;                  /* 1 while the page's own bytes are about to be supplied: do not fetch yet */
static int relayout_pending;

static int bimg_find(const char *url)
{
    for (int i = 0; i < nbimgs; i++)
        if (!strcmp(bimgs[i].url, url))
            return i;
    return -1;
}

static void bimg_kill_fetch(struct bimg *b)
{
    if (b->ffd > 0) { ext_del(b->ffd); close(b->ffd); b->ffd = 0; }
    if (b->fpid > 0) { kill(-b->fpid, SIGKILL); kill(b->fpid, SIGKILL); waitpid(b->fpid, NULL, 0); b->fpid = 0; }
    free(b->rx);
    b->rx = NULL;
    b->rxlen = b->rxcap = 0;
}

static void bimg_kill_decode(struct bimg *b)
{
    if (b->dfd > 0) { ext_del(b->dfd); close(b->dfd); b->dfd = 0; }
    if (b->dpid > 0) { kill(b->dpid, SIGKILL); waitpid(b->dpid, NULL, 0); b->dpid = 0; }
    free(b->dbuf);
    b->dbuf = NULL;
}

static void bimgs_free(void)
{
    for (int i = 0; i < nbimgs; i++) {
        bimg_kill_fetch(&bimgs[i]);
        bimg_kill_decode(&bimgs[i]);
        free(bimgs[i].px);
    }
    free(bimgs);
    bimgs = NULL;
    nbimgs = 0;
    img_bytes = 0;
    relayout_pending = 0;
}

static int bimg_add(const char *url)
{
    int i = bimg_find(url);
    if (i >= 0)
        return i;
    if (nbimgs >= MAX_BIMG)
        return -1;
    struct bimg *n = realloc(bimgs, (size_t)(nbimgs + 1) * sizeof *bimgs);
    if (!n)
        return -1;
    bimgs = n;
    memset(&bimgs[nbimgs], 0, sizeof *bimgs);
    snprintf(bimgs[nbimgs].url, sizeof bimgs[nbimgs].url, "%s", url);
    return nbimgs++;
}

/* max side of a decoded picture: no point keeping more pixels than the window can show */
static int bimg_maxside(void) { return imax(480, imin(W, blayout_w > 0 ? blayout_w : 800)); }

static void bimg_failed(struct bimg *b, const char *why)
{
    bimg_kill_fetch(b);
    bimg_kill_decode(b);
    b->state = BI_FAIL;
    snprintf(b->err, sizeof b->err, "%s", why);
    if (getenv("RGUI_MEDIA_DEBUG")) fprintf(stderr, "bimg fail: %s (%.100s)\n", why, b->url);
    relayout_pending = 1;
    damage_win(APP_BROWSER);
    br_media_tick_update();
}

static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static void bimg_pump(void);
static void bimg_decode_cb(int fd);

/* The decoder child: decodes data, shrinks it, writes "w h pixels" to the pipe. Never returns. */
static void bimg_decoder_child(int wfd, const uint8_t *data, size_t n, int maxside)
{
    int w = 0, h = 0;
    uint32_t *px = id_decode(data, n, &w, &h);
    if (!px) {
        /* a format we cannot decode ourselves (WebP, AVIF...): ask ffmpeg to turn it into a PNG */
        const char *ff = "/bin/ffmpeg";
        if (getenv("RPLAY_FFMPEG")) ff = getenv("RPLAY_FFMPEG");
        char tmp[64], scale[120];
        snprintf(tmp, sizeof tmp, "/tmp/rimg-%d.bin", (int)getpid());
        snprintf(scale, sizeof scale, "scale='min(iw,%d)':-2,format=rgba", maxside);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0 && access(ff, X_OK) == 0) {
            size_t off = 0;
            while (off < n) { ssize_t k = write(fd, data + off, n - off); if (k <= 0) break; off += (size_t)k; }
            close(fd);
            int pp[2];
            if (off == n && pipe(pp) == 0) {
                pid_t c = fork();
                if (c == 0) {
                    int dn = open("/dev/null", O_RDWR);
                    dup2(dn, 0); dup2(dn, 2);
                    dup2(pp[1], 1);
                    close(pp[0]); close(pp[1]);
                    execl(ff, "ffmpeg", "-nostdin", "-v", "error", "-i", tmp, "-frames:v", "1", "-vf", scale, "-c:v", "png", "-f", "image2pipe", "pipe:1", (char *)NULL);
                    _exit(127);
                }
                close(pp[1]);
                size_t cap = 1 << 20, len = 0;
                uint8_t *buf = malloc(cap);
                while (buf) {
                    if (len == cap) {
                        if (cap > (64u << 20)) break;
                        cap *= 2;
                        uint8_t *nb = realloc(buf, cap);
                        if (!nb) { free(buf); buf = NULL; break; }
                        buf = nb;
                    }
                    ssize_t k = read(pp[0], buf + len, cap - len);
                    if (k <= 0) break;
                    len += (size_t)k;
                }
                close(pp[0]);
                waitpid(c, NULL, 0);
                if (buf && len > 8) px = id_png(buf, len, &w, &h);
                free(buf);
            }
        } else if (fd >= 0)
            close(fd);
        unlink(tmp);
    }
    if (!px)
        _exit(3);
    if (w > maxside || h > maxside) {
        int nw = w, nh = h;
        if (w >= h) { nw = maxside; nh = (int)((long)h * maxside / w); }
        else { nh = maxside; nw = (int)((long)w * maxside / h); }
        uint32_t *s = id_scale(px, w, h, nw, nh);
        if (!s) _exit(4);
        free(px);
        px = s; w = nw; h = nh;
    }
    uint32_t hdr[2] = {(uint32_t)w, (uint32_t)h};
    const uint8_t *p = (const uint8_t *)hdr;
    size_t left = 8;
    while (left) { ssize_t k = write(wfd, p, left); if (k <= 0) _exit(5); p += k; left -= (size_t)k; }
    p = (const uint8_t *)px;
    left = (size_t)w * h * 4;
    while (left) { ssize_t k = write(wfd, p, left); if (k <= 0) _exit(5); p += k; left -= (size_t)k; }
    _exit(0);
}

/* Starts decoding data (n bytes). The parent keeps no copy: the child gets one through fork(). */
static void bimg_start_decode(struct bimg *b, const uint8_t *data, size_t n)
{
    int po[2];
    if (n == 0 || pipe(po) < 0) { bimg_failed(b, "no data"); return; }
    int maxside = bimg_maxside();
    pid_t pid = fork();
    if (pid < 0) { close(po[0]); close(po[1]); bimg_failed(b, "fork failed"); return; }
    if (pid == 0) {
        close(po[0]);
        for (int fd = 3; fd < 256; fd++)
            if (fd != po[1]) close(fd);
        alarm(60);
        bimg_decoder_child(po[1], data, n, maxside);
    }
    close(po[1]);
    fcntl(po[0], F_SETFL, O_NONBLOCK);
    fcntl(po[0], F_SETFD, FD_CLOEXEC);
    b->dpid = pid;
    b->dfd = po[0];
    b->state = BI_DECODE;
    b->hgot = 0;
    b->dgot = b->dneed = 0;
    ext_add(b->dfd, bimg_decode_cb);
}

static struct bimg *bimg_by_fd(int fd, int decode)
{
    for (int i = 0; i < nbimgs; i++)
        if ((decode ? bimgs[i].dfd : bimgs[i].ffd) == fd)
            return &bimgs[i];
    return NULL;
}

static void bimg_decode_cb(int fd)
{
    struct bimg *b = bimg_by_fd(fd, 1);
    if (!b)
        return;
    for (;;) {
        if (b->hgot < 8) {
            ssize_t r = read(fd, b->hdr + b->hgot, 8 - b->hgot);
            if (r > 0) { b->hgot += (size_t)r; if (b->hgot < 8) continue; }
            else if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
            else { bimg_failed(b, "could not decode this picture"); bimg_pump(); return; }
            memcpy(&b->dw, b->hdr, 4);
            memcpy(&b->dh, b->hdr + 4, 4);
            if (!id_size_ok(b->dw, b->dh) || img_bytes + (long)b->dw * b->dh * 4 > IMG_BUDGET) {
                bimg_failed(b, "picture too big");
                bimg_pump();
                return;
            }
            b->dneed = (size_t)b->dw * b->dh * 4;
            b->dbuf = malloc(b->dneed);
            if (!b->dbuf) { bimg_failed(b, "out of memory"); bimg_pump(); return; }
            b->dgot = 0;
        }
        ssize_t r = read(fd, b->dbuf + b->dgot, b->dneed - b->dgot);
        if (r > 0) {
            b->dgot += (size_t)r;
            if (b->dgot < b->dneed) continue;
            /* complete */
            b->px = (uint32_t *)b->dbuf;
            b->dbuf = NULL;
            b->w = (int)b->dw;
            b->h = (int)b->dh;
            img_bytes += (long)b->dneed;
            ext_del(b->dfd);
            close(b->dfd);
            b->dfd = 0;
            if (b->dpid > 0) { waitpid(b->dpid, NULL, 0); b->dpid = 0; }
            b->state = BI_READY;
            relayout_pending = 1;
            damage_win(APP_BROWSER);
            br_media_tick_update();
            bimg_pump();
            return;
        }
        if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
        bimg_failed(b, "could not decode this picture");
        bimg_pump();
        return;
    }
}

static void bimg_parse_headers(struct bimg *b)
{
    while (!b->hdr_done && b->rxscan < b->rxlen) {
        char *nlp = memchr(b->rx + b->rxscan, '\n', b->rxlen - b->rxscan);
        if (!nlp)
            return;
        *nlp = 0;
        char *l = b->rx + b->rxscan;
        b->rxscan = (size_t)(nlp - b->rx) + 1;
        if (!strncmp(l, "@end", 4)) { b->hdr_done = 1; b->rxbody = b->rxscan; }
        else if (!strncmp(l, "@status ", 8)) b->status = atoi(l + 8);
        else if (!strncmp(l, "@type ", 6)) snprintf(b->type, sizeof b->type, "%.99s", l + 6);
        else if (!strncmp(l, "@error ", 7)) snprintf(b->err, sizeof b->err, "%.159s", l + 7);
    }
}

static void bimg_fetch_done(struct bimg *b)
{
    int st = 0;
    if (b->fpid > 0) { waitpid(b->fpid, &st, 0); b->fpid = 0; }
    if (b->ffd > 0) { ext_del(b->ffd); close(b->ffd); b->ffd = 0; }
    if (b->err[0] || !b->hdr_done || b->status >= 400) {
        bimg_failed(b, b->err[0] ? b->err : "could not load the picture");
        bimg_pump();
        return;
    }
    uint8_t *body = (uint8_t *)b->rx + b->rxbody;
    size_t bl = b->rxlen - b->rxbody;
    bimg_start_decode(b, body, bl);
    free(b->rx);
    b->rx = NULL;
    b->rxlen = b->rxcap = 0;
}

#define BR_IMG_MAXBODY (14L * 1024 * 1024)

static void bimg_fetch_cb(int fd)
{
    struct bimg *b = bimg_by_fd(fd, 0);
    if (!b)
        return;
    char tmp[16384];
    ssize_t r = read(fd, tmp, sizeof tmp);
    if (r > 0) {
        if (b->rxlen + (size_t)r + 1 > b->rxcap) {
            size_t nc = b->rxcap ? b->rxcap * 2 : 65536;
            while (nc < b->rxlen + (size_t)r + 1) nc *= 2;
            char *nb = realloc(b->rx, nc);
            if (!nb || (long)nc > BR_IMG_MAXBODY * 2) { bimg_failed(b, "picture too big"); bimg_pump(); return; }
            b->rx = nb;
            b->rxcap = nc;
        }
        memcpy(b->rx + b->rxlen, tmp, (size_t)r);
        b->rxlen += (size_t)r;
        bimg_parse_headers(b);
        if (b->hdr_done && (long)(b->rxlen - b->rxbody) > BR_IMG_MAXBODY) { bimg_failed(b, "picture too big"); bimg_pump(); }
        return;
    }
    if (r < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    bimg_fetch_done(b);
    bimg_pump();
}

static void bimg_start_fetch(struct bimg *b)
{
    const char *bin = "/bin/rfetch";
#ifdef RGUI_TEST
    if (getenv("RGUI_RFETCH")) bin = getenv("RGUI_RFETCH");
#endif
    if (!strncmp(b->url, "data:", 5)) {
        /* data:image/png;base64,.... */
        const char *comma = strchr(b->url, ',');
        if (!comma) { bimg_failed(b, "bad data URL"); return; }
        int is64 = memchr(b->url, ';', (size_t)(comma - b->url)) && strstr(b->url, ";base64") && strstr(b->url, ";base64") < comma;
        size_t n = strlen(comma + 1);
        uint8_t *out = malloc(n + 1);
        if (!out) { bimg_failed(b, "out of memory"); return; }
        size_t o = 0;
        if (is64) {
            int acc = 0, bits = 0;
            for (const char *c = comma + 1; *c; c++) {
                int v = b64_val((unsigned char)*c);
                if (v < 0) continue;
                acc = (acc << 6) | v;
                bits += 6;
                if (bits >= 8) { bits -= 8; out[o++] = (uint8_t)(acc >> bits); acc &= (1 << bits) - 1; }
            }
        } else {
            for (const char *c = comma + 1; *c; c++) {
                if (*c == '%' && isxdigit((unsigned char)c[1]) && isxdigit((unsigned char)c[2])) { char hx[3] = {c[1], c[2], 0}; out[o++] = (uint8_t)strtol(hx, NULL, 16); c += 2; }
                else out[o++] = (uint8_t)*c;
            }
        }
        bimg_start_decode(b, out, o);
        free(out);
        return;
    }
    if (!strncmp(b->url, "file://", 7)) {
        /* a picture from the local disk: read it here, the decoder child does the rest */
        struct stat st;
        int lfd = open(b->url + 7, O_RDONLY);
        if (lfd < 0 || fstat(lfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > BR_IMG_MAXBODY) {
            if (lfd >= 0) close(lfd);
            bimg_failed(b, "cannot read the file");
            return;
        }
        uint8_t *buf = malloc((size_t)st.st_size + 1);
        ssize_t got = buf ? read(lfd, buf, (size_t)st.st_size) : -1;
        close(lfd);
        if (got <= 0) { free(buf); bimg_failed(b, "cannot read the file"); return; }
        bimg_start_decode(b, buf, (size_t)got);
        free(buf);
        return;
    }
    if (strncasecmp(b->url, "http://", 7) && strncasecmp(b->url, "https://", 8) && strncmp(b->url, "file:", 5)) { bimg_failed(b, "unsupported address"); return; }
    int po[2];
    if (access(bin, X_OK) != 0 || pipe(po) < 0) { bimg_failed(b, "the network helper is missing"); return; }
    pid_t pid = fork();
    if (pid < 0) { close(po[0]); close(po[1]); bimg_failed(b, "fork failed"); return; }
    if (pid == 0) {
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 2); }
        dup2(po[1], 1);
        for (int fd = 3; fd < 256; fd++) close(fd);
        execl(bin, "rfetch", b->url, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(po[1]);
    fcntl(po[0], F_SETFL, O_NONBLOCK);
    fcntl(po[0], F_SETFD, FD_CLOEXEC);
    b->fpid = pid;
    b->ffd = po[0];
    b->state = BI_FETCH;
    ext_add(b->ffd, bimg_fetch_cb);
}

/* start as many waiting pictures as the limits allow */
static void bimg_pump(void)
{
    if (bimg_hold)
        return;
    int fetching = 0, decoding = 0;
    for (int i = 0; i < nbimgs; i++) {
        if (bimgs[i].state == BI_FETCH) fetching++;
        if (bimgs[i].state == BI_DECODE) decoding++;
    }
    for (int i = 0; i < nbimgs && fetching < MEDIA_PARALLEL_FETCH && decoding < MEDIA_PARALLEL_DECODE; i++)
        if (bimgs[i].state == BI_NEW) {
            bimg_start_fetch(&bimgs[i]);
            if (bimgs[i].state == BI_FETCH) fetching++;
            else if (bimgs[i].state == BI_DECODE) decoding++;
        }
}

/* the page itself was a picture and its bytes are already here */
static void bimg_supply(const char *url, const uint8_t *data, size_t n)
{
    int i = bimg_find(url);
    if (i >= 0 && bimgs[i].state == BI_NEW)
        bimg_start_decode(&bimgs[i], data, n);
}

/* ================================================================== video and audio */
enum { VS_IDLE, VS_LOADING, VS_PLAYING, VS_PAUSED, VS_ENDED, VS_ERROR };

struct bvid {
    char url[2100];
    int poster;            /* index into bimgs or -1 */
    int aw, ah;            /* size from the page, 0 = not given */
    int audio;             /* <audio>, or a media file that has no picture */
    int wide, autoplay, loop;
    int state;
    long pos_ms, dur_ms;
    int vol;               /* percent */
    int has_video, has_audio, audio_dev;
    char err[200];
    int dx, dy, dw, dh;    /* where the picture is on screen (set by the last draw) */
    int cx, cy, cw;        /* the control bar */
    int bx, bw;            /* the progress bar (for seeking) */
};
static struct bvid *bvids;
static int nbvids;
static int cur_vid = -1;               /* the video the player belongs to */
static pid_t pl_pid;
static int pl_fd = -1, pl_wfd = -1;
static uint8_t pl_hdr[16];
static size_t pl_hgot;
static uint8_t *pl_pay;
static size_t pl_paycap, pl_paygot, pl_paylen;
static uint32_t pl_type, pl_a, pl_b;
static uint32_t *vframe;               /* the latest picture of the current video */
static int vfw, vfh;
static int pl_w, pl_h;                 /* size the player was started with */
static long pl_start_ms;

static int bvid_add(const char *url, int audio)
{
    if (nbvids >= MAX_BVID)
        return -1;
    struct bvid *n = realloc(bvids, (size_t)(nbvids + 1) * sizeof *bvids);
    if (!n)
        return -1;
    bvids = n;
    memset(&bvids[nbvids], 0, sizeof *bvids);
    struct bvid *v = &bvids[nbvids];
    snprintf(v->url, sizeof v->url, "%s", url);
    v->poster = -1;
    v->audio = audio;
    v->vol = 100;
    return nbvids++;
}

static void player_stop(void)
{
    if (pl_fd >= 0) { ext_del(pl_fd); close(pl_fd); pl_fd = -1; }
    if (pl_wfd >= 0) { close(pl_wfd); pl_wfd = -1; }
    if (pl_pid > 0) {
        kill(pl_pid, SIGTERM);
        for (int i = 0; i < 20; i++) {
            if (waitpid(pl_pid, NULL, WNOHANG) == pl_pid) { pl_pid = 0; break; }
            usleep(5000);
        }
        if (pl_pid > 0) { kill(pl_pid, SIGKILL); kill(-pl_pid, SIGKILL); waitpid(pl_pid, NULL, 0); pl_pid = 0; }
    }
    pl_hgot = 0;
    pl_paygot = pl_paylen = 0;
}

static void media_free(void)
{
    player_stop();
    free(bvids);
    bvids = NULL;
    nbvids = 0;
    cur_vid = -1;
    free(vframe);
    vframe = NULL;
    vfw = vfh = 0;
    free(pl_pay);
    pl_pay = NULL;
    pl_paycap = 0;
}

static void player_cb(int fd);

/* the picture area size of a video item, in screen pixels (also used for the layout) */
static void vid_area(const struct bvid *v, int avail, int *w, int *h)
{
    if (v->audio) { *w = 0; *h = 0; return; }
    int vw = v->aw > 0 ? v->aw * S : 480 * S;
    int vh = v->ah > 0 ? v->ah * S : (v->aw > 0 ? v->aw * S * 9 / 16 : 270 * S);
    if (v->aw > 0 && v->ah <= 0) vh = vw * 9 / 16;
    if (v->wide) { vw = avail; vh = avail * 9 / 16; }
    if (vw > avail) { vh = (int)((long)vh * avail / vw); vw = avail; }
    *w = imax(vw, 160);
    *h = imax(vh, 90);
}

static int vid_cur_area(int idx, int *w, int *h)
{
    /* area from the last layout/draw */
    struct bvid *v = &bvids[idx];
    if (v->dw > 0 && v->dh > 0) { *w = v->dw; *h = v->dh; return 1; }
    int avail = imax(200, blayout_w > 0 ? blayout_w - 40 : 600);
    vid_area(v, avail, w, h);
    return 1;
}

static void vid_start(int idx, long from_ms)
{
    if (idx < 0 || idx >= nbvids)
        return;
    struct bvid *v = &bvids[idx];
    player_stop();
    if (cur_vid >= 0 && cur_vid != idx && cur_vid < nbvids && bvids[cur_vid].state != VS_ERROR)
        bvids[cur_vid].state = VS_IDLE;
    cur_vid = idx;
    int w = 0, h = 0;
    if (!v->audio) {
        vid_cur_area(idx, &w, &h);
        w &= ~1;
        h &= ~1;
        pl_w = w;
        pl_h = h;
    }
    const char *bin = "/bin/rplay";
#ifdef RGUI_TEST
    if (getenv("RGUI_RPLAY")) bin = getenv("RGUI_RPLAY");
#endif
    int po[2], pi[2];
    if (access(bin, X_OK) != 0) {
        v->state = VS_ERROR;
        snprintf(v->err, sizeof v->err, "The media player (rplay) is not part of this build.");
        damage_win(APP_BROWSER);
        return;
    }
    if (pipe(po) < 0 || pipe(pi) < 0) { v->state = VS_ERROR; snprintf(v->err, sizeof v->err, "pipe failed"); return; }
    char ss[32], ws[16], hs[16], vol[16];
    snprintf(ss, sizeof ss, "%.3f", from_ms / 1000.0);
    snprintf(ws, sizeof ws, "%d", w);
    snprintf(hs, sizeof hs, "%d", h);
    snprintf(vol, sizeof vol, "%d", v->vol);
    pid_t pid = fork();
    if (pid < 0) { close(po[0]); close(po[1]); close(pi[0]); close(pi[1]); v->state = VS_ERROR; snprintf(v->err, sizeof v->err, "fork failed"); return; }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(pi[0], 0);
        dup2(po[1], 1);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) dup2(dn, 2);
        for (int fd = 3; fd < 256; fd++) close(fd);
        if (v->audio)
            execl(bin, "rplay", "-ss", ss, "--vol", vol, "--novideo", v->url, (char *)NULL);
        else
            execl(bin, "rplay", "-ss", ss, "-w", ws, "-h", hs, "--vol", vol, v->url, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(po[1]);
    close(pi[0]);
    fcntl(po[0], F_SETFL, O_NONBLOCK);
    fcntl(po[0], F_SETFD, FD_CLOEXEC);
    fcntl(pi[1], F_SETFD, FD_CLOEXEC);
    fcntl(po[0], F_SETPIPE_SZ, 1 << 20);
    pl_pid = pid;
    pl_fd = po[0];
    pl_wfd = pi[1];
    pl_hgot = 0;
    pl_paygot = pl_paylen = 0;
    pl_start_ms = from_ms;
    v->state = VS_LOADING;
    v->pos_ms = from_ms;
    v->err[0] = 0;
    ext_add(pl_fd, player_cb);
    br_media_tick_update();
    damage_win(APP_BROWSER);
}

static void vid_pause(int idx)
{
    if (idx != cur_vid || idx < 0)
        return;
    struct bvid *v = &bvids[idx];
    if (v->state == VS_PLAYING || v->state == VS_LOADING) {
        player_stop();
        v->state = VS_PAUSED;
        damage_win(APP_BROWSER);
    }
}

static void vid_toggle(int idx)
{
    if (idx < 0 || idx >= nbvids)
        return;
    struct bvid *v = &bvids[idx];
    if (idx == cur_vid && (v->state == VS_PLAYING || v->state == VS_LOADING))
        vid_pause(idx);
    else if (idx == cur_vid && v->state == VS_PAUSED)
        vid_start(idx, v->pos_ms);
    else
        vid_start(idx, (idx == cur_vid && v->state == VS_ENDED) ? 0 : 0);
}

static void vid_seek(int idx, long ms)
{
    if (idx < 0 || idx >= nbvids)
        return;
    struct bvid *v = &bvids[idx];
    if (ms < 0) ms = 0;
    if (v->dur_ms > 0 && ms > v->dur_ms - 500) ms = v->dur_ms - 500;
    if (idx == cur_vid && (v->state == VS_PLAYING || v->state == VS_LOADING))
        vid_start(idx, ms);
    else {
        v->pos_ms = ms;
        cur_vid = idx;
        if (v->state != VS_ERROR) v->state = VS_PAUSED;
    }
    damage_win(APP_BROWSER);
}

static void vid_volume(int idx, int delta)
{
    if (idx < 0 || idx >= nbvids)
        return;
    struct bvid *v = &bvids[idx];
    v->vol = clampi(v->vol + delta, 0, 100);
    if (idx == cur_vid && pl_wfd >= 0) {
        char cmd[32];
        int n = snprintf(cmd, sizeof cmd, "vol %d\n", v->vol);
        if (write(pl_wfd, cmd, (size_t)n) < 0) { /* the player is gone: nothing to tell */ }
    }
    damage_win(APP_BROWSER);
}

static void player_message(void)
{
    if (cur_vid < 0 || cur_vid >= nbvids)
        return;
    struct bvid *v = &bvids[cur_vid];
    switch (pl_type) {
    case 1:   /* info */
        v->dur_ms = pl_a;
        v->has_video = pl_b & 1 ? 1 : 0;
        v->has_audio = pl_b & 2 ? 1 : 0;
        v->audio_dev = pl_b & 4 ? 1 : 0;
        if (!v->has_video && !v->audio) { v->audio = 1; relayout_pending = 1; }
        break;
    case 2:   /* frame */
        if (pl_paylen == (size_t)pl_w * pl_h * 4) {
            if (!vframe || vfw != pl_w || vfh != pl_h) {
                free(vframe);
                vframe = malloc(pl_paylen);
                vfw = pl_w;
                vfh = pl_h;
            }
            if (vframe) memcpy(vframe, pl_pay, pl_paylen);
            v->state = VS_PLAYING;
            v->pos_ms = (long)pl_a;
            if (v->dw > 0) damage(v->dx, v->dy, v->dw, v->dh);
            damage_win(APP_BROWSER);
        }
        break;
    case 3:   /* position */
        v->pos_ms = (long)pl_a;
        if (v->state == VS_LOADING) v->state = VS_PLAYING;
        if (v->cw > 0) damage(v->cx, v->cy, v->cw, BTNH);
        break;
    case 4:   /* end */
        v->state = VS_ENDED;
        v->pos_ms = v->dur_ms;
        player_stop();
        if (v->loop) vid_start(cur_vid, 0);
        damage_win(APP_BROWSER);
        break;
    case 5:   /* error */
        v->state = VS_ERROR;
        snprintf(v->err, sizeof v->err, "%.*s", (int)imin((int)pl_paylen, 190), (char *)pl_pay);
        player_stop();
        damage_win(APP_BROWSER);
        break;
    case 6:
        if (pl_paylen > 0) { snprintf(v->err, sizeof v->err, "%.*s", (int)imin((int)pl_paylen, 190), (char *)pl_pay); if (v->state == VS_PLAYING) v->state = VS_LOADING; }
        else { v->err[0] = 0; if (v->state == VS_LOADING && v->pos_ms > pl_start_ms) v->state = VS_PLAYING; }
        damage_win(APP_BROWSER);
        break;
    }
}

static void player_cb(int fd)
{
    for (int rounds = 0; rounds < 64; rounds++) {
        if (pl_hgot < 16) {
            ssize_t r = read(fd, pl_hdr + pl_hgot, 16 - pl_hgot);
            if (r > 0) { pl_hgot += (size_t)r; if (pl_hgot < 16) continue; }
            else if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
            else {
                /* the player stopped without saying goodbye */
                if (cur_vid >= 0 && cur_vid < nbvids && (bvids[cur_vid].state == VS_PLAYING || bvids[cur_vid].state == VS_LOADING)) {
                    bvids[cur_vid].state = VS_ERROR;
                    if (!bvids[cur_vid].err[0]) snprintf(bvids[cur_vid].err, sizeof bvids[cur_vid].err, "The player stopped.");
                }
                player_stop();
                damage_win(APP_BROWSER);
                return;
            }
            uint32_t magic;
            memcpy(&magic, pl_hdr, 4);
            memcpy(&pl_type, pl_hdr + 4, 4);
            memcpy(&pl_a, pl_hdr + 8, 4);
            memcpy(&pl_b, pl_hdr + 12, 4);
            if (magic != 0x314C5052u) { player_stop(); return; }
            pl_paylen = (pl_type == 2 || pl_type == 5 || pl_type == 6) ? pl_b : 0;
            if (pl_paylen > (64u << 20)) { player_stop(); return; }
            if (pl_paylen > pl_paycap) {
                uint8_t *np = realloc(pl_pay, pl_paylen + 1);
                if (!np) { player_stop(); return; }
                pl_pay = np;
                pl_paycap = pl_paylen;
            }
            pl_paygot = 0;
        }
        if (pl_paygot < pl_paylen) {
            ssize_t r = read(fd, pl_pay + pl_paygot, pl_paylen - pl_paygot);
            if (r > 0) { pl_paygot += (size_t)r; if (pl_paygot < pl_paylen) continue; }
            else if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
            else { player_stop(); return; }
        }
        if (pl_pay) pl_pay[pl_paylen] = 0;
        size_t keep = pl_hgot;
        (void)keep;
        pl_hgot = 0;
        pl_paygot = 0;
        player_message();
        if (pl_fd < 0)
            return;
    }
}

/* ================================================================== helpers shared with the browser */
static void fmt_time(long ms, char *out, size_t n)
{
    long s = ms / 1000;
    if (s >= 3600) snprintf(out, n, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, n, "%ld:%02ld", s / 60, s % 60);
}

/* size of an image item: attributes first, else the real size, never wider than avail */
static void img_item_size(const struct bitem *it, int avail, int *w, int *h)
{
    struct bimg *b = (it->s >= 0 && it->s < nbimgs) ? &bimgs[it->s] : NULL;
    int nw = it->aw, nh = it->ah;
    int rw = b && b->state == BI_READY ? b->w : 0, rh = b && b->state == BI_READY ? b->h : 0;
    int tiny = (nw > 0 && nw <= 3 && nh > 0 && nh <= 3) || (rw > 0 && rw <= 3 && rh > 0 && rh <= 3);
    if (tiny) { *w = *h = 0; return; }
    int ww, hh;
    if (nw > 0 && nh > 0) { ww = nw * S; hh = nh * S; }
    else if (rw > 0) {
        ww = rw; hh = rh;
        if (nw > 0) { ww = nw * S; hh = (int)((long)rh * ww / rw); }
        else if (nh > 0) { hh = nh * S; ww = (int)((long)rw * hh / rh); }
        else if (rw * S <= avail) { ww = rw * S; hh = rh * S; }     /* page pixels are drawn S times as big, like the text */
    } else if (b && b->state == BI_FAIL) {
        ww = hh = 0;                       /* failed: only the alt text label is shown (set by the caller) */
    } else {
        ww = nw > 0 ? nw * S : 64 * S;
        hh = nh > 0 ? nh * S : 48 * S;
    }
    if (ww > avail && ww > 0) { hh = (int)((long)hh * avail / ww); ww = avail; }
    *w = ww;
    *h = hh;
}

static int media_active(void)
{
    if (relayout_pending || pl_fd >= 0)
        return 1;
    for (int i = 0; i < nbimgs; i++)
        if (bimgs[i].state == BI_NEW || bimgs[i].state == BI_FETCH || bimgs[i].state == BI_DECODE)
            return 1;
    for (int i = 0; i < nbvids; i++)
        if (bvids[i].autoplay)
            return 1;
    return 0;
}
