// imgdec.h - picture decoders written from scratch for the rybikOS browser: PNG, JPEG (baseline + progressive), GIF (first frame), BMP.
// Included by rgui.c (and by the standalone decoder test). Every decoder gets bytes and returns a malloc'ed array of
// 0xAARRGGBB pixels, or NULL if the data is broken or too big. The decoders never read outside the buffer they are given.
#ifndef IMGDEC_H
#define IMGDEC_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ID_MAXPIX (40L * 1000 * 1000)   /* refuse pictures with more pixels than this */

static int id_size_ok(long w, long h)
{
    return w > 0 && h > 0 && w <= 30000 && h <= 30000 && w * h <= ID_MAXPIX;
}

/* ================================================================== inflate (RFC 1950/1951) */
struct id_inf {
    const uint8_t *p, *e;
    uint32_t bitbuf;
    int bitcnt;
    int err;
    uint8_t *out;
    size_t outcap, outlen;
};

struct id_huff { uint16_t count[16]; uint16_t sym[320]; };

static int id_getbits(struct id_inf *s, int n)
{
    while (s->bitcnt < n) {
        if (s->p >= s->e) { s->err = 1; return 0; }
        s->bitbuf |= (uint32_t)*s->p++ << s->bitcnt;
        s->bitcnt += 8;
    }
    int v = (int)(s->bitbuf & ((1u << n) - 1));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return v;
}

static void id_huff_build(struct id_huff *h, const uint8_t *len, int n)
{
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = (uint16_t)(offs[i] + h->count[i]);
    for (int i = 0; i < n; i++)
        if (len[i]) h->sym[offs[len[i]]++] = (uint16_t)i;
}

static int id_huff_decode(struct id_inf *s, const struct id_huff *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= id_getbits(s, 1);
        if (s->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int id_inflate_codes(struct id_inf *s, const struct id_huff *lc, const struct id_huff *dc)
{
    static const uint16_t lbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const uint16_t lext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const uint16_t dbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const uint16_t dext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    for (;;) {
        int sym = id_huff_decode(s, lc);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (s->outlen >= s->outcap) return 1;      /* enough output: stop quietly */
            s->out[s->outlen++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            int len = lbase[sym] + id_getbits(s, lext[sym]);
            int ds = id_huff_decode(s, dc);
            if (ds < 0 || ds >= 30) return -1;
            size_t dist = (size_t)dbase[ds] + (size_t)id_getbits(s, dext[ds]);
            if (s->err || dist > s->outlen) return -1;
            if (s->outlen + (size_t)len > s->outcap) {
                len = (int)(s->outcap - s->outlen);
                for (int i = 0; i < len; i++) { s->out[s->outlen] = s->out[s->outlen - dist]; s->outlen++; }
                return 1;
            }
            for (int i = 0; i < len; i++) { s->out[s->outlen] = s->out[s->outlen - dist]; s->outlen++; }
        }
    }
}

/* zlib stream -> out (at most outcap bytes). Returns the number of bytes produced, or -1. */
static long id_zlib(const uint8_t *src, size_t n, uint8_t *out, size_t outcap)
{
    if (n < 2) return -1;
    struct id_inf s;
    memset(&s, 0, sizeof s);
    s.p = src + 2; s.e = src + n;
    s.out = out; s.outcap = outcap;
    static struct id_huff fl, fd;
    int last;
    do {
        last = id_getbits(&s, 1);
        int type = id_getbits(&s, 2);
        if (s.err) return s.outlen ? (long)s.outlen : -1;
        if (type == 0) {
            s.bitbuf = 0; s.bitcnt = 0;
            if (s.e - s.p < 4) return -1;
            unsigned len = s.p[0] | (unsigned)s.p[1] << 8;
            s.p += 4;
            if ((size_t)(s.e - s.p) < len) return -1;
            if (s.outlen + len > outcap) len = (unsigned)(outcap - s.outlen);
            memcpy(out + s.outlen, s.p, len);
            s.outlen += len;
            s.p += len;
            if (s.outlen >= outcap) break;
        } else if (type == 1 || type == 2) {
            uint8_t lens[320];
            struct id_huff dl, dd;
            const struct id_huff *lc, *dc;
            if (type == 1) {
                int i = 0;
                for (; i < 144; i++) lens[i] = 8;
                for (; i < 256; i++) lens[i] = 9;
                for (; i < 280; i++) lens[i] = 7;
                for (; i < 288; i++) lens[i] = 8;
                id_huff_build(&fl, lens, 288);
                for (i = 0; i < 30; i++) lens[i] = 5;
                id_huff_build(&fd, lens, 30);
                lc = &fl; dc = &fd;
            } else {
                static const uint8_t order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
                int nlen = id_getbits(&s, 5) + 257, ndist = id_getbits(&s, 5) + 1, ncode = id_getbits(&s, 4) + 4;
                if (s.err || nlen > 286 || ndist > 30) return -1;
                int i;
                for (i = 0; i < 19; i++) lens[i] = 0;
                for (i = 0; i < ncode; i++) lens[order[i]] = (uint8_t)id_getbits(&s, 3);
                struct id_huff cl;
                id_huff_build(&cl, lens, 19);
                uint8_t all[320];
                int idx = 0;
                while (idx < nlen + ndist) {
                    int sym = id_huff_decode(&s, &cl);
                    if (sym < 0) return -1;
                    if (sym < 16) all[idx++] = (uint8_t)sym;
                    else {
                        int rep, val = 0;
                        if (sym == 16) { if (idx == 0) return -1; val = all[idx - 1]; rep = 3 + id_getbits(&s, 2); }
                        else if (sym == 17) rep = 3 + id_getbits(&s, 3);
                        else rep = 11 + id_getbits(&s, 7);
                        if (idx + rep > nlen + ndist) return -1;
                        while (rep--) all[idx++] = (uint8_t)val;
                    }
                }
                id_huff_build(&dl, all, nlen);
                id_huff_build(&dd, all + nlen, ndist);
                lc = &dl; dc = &dd;
            }
            int r = id_inflate_codes(&s, lc, dc);
            if (r < 0) return s.outlen ? (long)s.outlen : -1;
            if (r == 1) break;
        } else
            return -1;
    } while (!last);
    return (long)s.outlen;
}

/* ================================================================== PNG */
static uint32_t id_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int id_paeth(int a, int b, int c)
{
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

/* undo the row filters of one (sub)image stored at data; returns 0 on success */
static int id_png_unfilter(uint8_t *data, int w, int h, int bits, int channels, size_t *used)
{
    size_t stride = ((size_t)w * (size_t)bits * (size_t)channels + 7) / 8;
    int bpp = bits * channels / 8;
    if (bpp < 1) bpp = 1;
    uint8_t *prev = NULL, *cur = data;
    for (int y = 0; y < h; y++) {
        int f = cur[0];
        uint8_t *r = cur + 1;
        if (f > 4) return -1;
        for (size_t i = 0; i < stride; i++) {
            int a = i >= (size_t)bpp ? r[i - bpp] : 0;
            int b = prev ? prev[i] : 0;
            int c = (prev && i >= (size_t)bpp) ? prev[i - bpp] : 0;
            int x = r[i];
            switch (f) {
            case 1: x += a; break;
            case 2: x += b; break;
            case 3: x += (a + b) / 2; break;
            case 4: x += id_paeth(a, b, c); break;
            }
            r[i] = (uint8_t)x;
        }
        prev = r;
        cur += stride + 1;
    }
    *used = (size_t)(cur - data);
    return 0;
}

static uint32_t *id_png(const uint8_t *d, size_t n, int *ow, int *oh)
{
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (n < 33 || memcmp(d, sig, 8) != 0) return NULL;
    uint32_t w = 0, h = 0;
    int bits = 0, ctype = 0, interlace = 0;
    uint8_t pal[256][4];
    int npal = 0, have_trns_rgb = 0;
    uint16_t trns_rgb[3] = {0, 0, 0};
    for (int i = 0; i < 256; i++) { pal[i][0] = pal[i][1] = pal[i][2] = 0; pal[i][3] = 255; }
    uint8_t *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;
    size_t pos = 8;
    int got_ihdr = 0;
    while (pos + 12 <= n) {
        uint32_t len = id_be32(d + pos);
        const uint8_t *type = d + pos + 4, *body = d + pos + 8;
        if (len > n - pos - 12) len = (uint32_t)(n - pos - 12);   /* truncated file: use what is there */
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            w = id_be32(body); h = id_be32(body + 4);
            bits = body[8]; ctype = body[9]; interlace = body[12];
            got_ihdr = 1;
        } else if (!memcmp(type, "PLTE", 4)) {
            npal = (int)(len / 3) > 256 ? 256 : (int)(len / 3);
            for (int i = 0; i < npal; i++) { pal[i][0] = body[3 * i]; pal[i][1] = body[3 * i + 1]; pal[i][2] = body[3 * i + 2]; }
        } else if (!memcmp(type, "tRNS", 4)) {
            if (ctype == 3) { for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = body[i]; }
            else if (ctype == 0 && len >= 2) { trns_rgb[0] = (uint16_t)(body[0] << 8 | body[1]); have_trns_rgb = 1; }
            else if (ctype == 2 && len >= 6) { for (int k = 0; k < 3; k++) trns_rgb[k] = (uint16_t)(body[2 * k] << 8 | body[2 * k + 1]); have_trns_rgb = 1; }
        } else if (!memcmp(type, "IDAT", 4) && len) {
            if (idat_len + len > idat_cap) {
                size_t nc = (idat_len + len) * 2 + 4096;
                uint8_t *t = realloc(idat, nc);
                if (!t) { free(idat); return NULL; }
                idat = t; idat_cap = nc;
            }
            memcpy(idat + idat_len, body, len);
            idat_len += len;
        } else if (!memcmp(type, "IEND", 4))
            break;
        pos += 12 + (size_t)len;
    }
    if (!got_ihdr || !id_size_ok(w, h) || !idat) { free(idat); return NULL; }
    int channels = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 3 ? 1 : ctype == 4 ? 2 : ctype == 6 ? 4 : 0;
    if (!channels || (bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16)
        || (ctype == 3 && bits == 16) || ((ctype == 2 || ctype == 4 || ctype == 6) && bits < 8) || interlace > 1) {
        free(idat);
        return NULL;
    }
    /* size of the unfiltered data */
    static const int ax[7] = {0, 4, 0, 2, 0, 1, 0}, ay[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int sx[7] = {8, 8, 4, 4, 2, 2, 1}, sy[7] = {8, 8, 8, 4, 4, 2, 2};
    size_t need = 0;
    if (!interlace)
        need = (size_t)h * ((((size_t)w * bits * channels) + 7) / 8 + 1);
    else
        for (int p = 0; p < 7; p++) {
            int pw = ((int)w - ax[p] + sx[p] - 1) / sx[p], ph = ((int)h - ay[p] + sy[p] - 1) / sy[p];
            if (pw > 0 && ph > 0) need += (size_t)ph * ((((size_t)pw * bits * channels) + 7) / 8 + 1);
        }
    uint8_t *raw = malloc(need + 1);
    uint32_t *px = malloc((size_t)w * h * 4);
    if (!raw || !px) { free(idat); free(raw); free(px); return NULL; }
    long got = id_zlib(idat, idat_len, raw, need);
    free(idat);
    if (got < (long)need) memset(raw + (got < 0 ? 0 : got), 0, need - (size_t)(got < 0 ? 0 : got));   /* damaged: keep the rest black */
    if (got <= 0) { free(raw); free(px); return NULL; }

    int passes = interlace ? 7 : 1;
    uint8_t *cur = raw;
    for (int p = 0; p < passes; p++) {
        int pw = interlace ? ((int)w - ax[p] + sx[p] - 1) / sx[p] : (int)w;
        int ph = interlace ? ((int)h - ay[p] + sy[p] - 1) / sy[p] : (int)h;
        if (pw <= 0 || ph <= 0) continue;
        size_t used = 0;
        if (id_png_unfilter(cur, pw, ph, bits, channels, &used) != 0) { free(raw); free(px); return NULL; }
        size_t stride = (((size_t)pw * bits * channels) + 7) / 8;
        for (int y = 0; y < ph; y++) {
            const uint8_t *r = cur + (size_t)y * (stride + 1) + 1;
            for (int x = 0; x < pw; x++) {
                int r8 = 0, g8 = 0, b8 = 0, a8 = 255;
                if (ctype == 3 || ctype == 0) {
                    int v;
                    if (bits == 8) v = r[x];
                    else if (bits == 16) v = r[2 * x];
                    else {
                        int per = 8 / bits, sh = 8 - bits * (x % per + 1);
                        v = (r[x / per] >> sh) & ((1 << bits) - 1);
                    }
                    if (ctype == 3) {
                        r8 = pal[v][0]; g8 = pal[v][1]; b8 = pal[v][2]; a8 = pal[v][3];
                    } else {
                        int raw16 = bits == 16 ? (r[2 * x] << 8 | r[2 * x + 1]) : v;
                        if (bits < 8) v = v * 255 / ((1 << bits) - 1);
                        r8 = g8 = b8 = v;
                        if (have_trns_rgb && raw16 == trns_rgb[0]) a8 = 0;
                    }
                } else {
                    int step = bits == 16 ? 2 : 1;
                    const uint8_t *q = r + (size_t)x * channels * step;
                    if (ctype == 2 || ctype == 6) {
                        r8 = q[0]; g8 = q[step]; b8 = q[2 * step];
                        if (ctype == 6) a8 = q[3 * step];
                        else if (have_trns_rgb) {
                            int rr = bits == 16 ? (q[0] << 8 | q[1]) : q[0], gg = bits == 16 ? (q[2] << 8 | q[3]) : q[1], bb = bits == 16 ? (q[4] << 8 | q[5]) : q[2];
                            if (rr == trns_rgb[0] && gg == trns_rgb[1] && bb == trns_rgb[2]) a8 = 0;
                        }
                    } else {
                        r8 = g8 = b8 = q[0];
                        a8 = q[step];
                    }
                }
                int dx = interlace ? ax[p] + x * sx[p] : x, dy = interlace ? ay[p] + y * sy[p] : y;
                px[(size_t)dy * w + dx] = (uint32_t)a8 << 24 | (uint32_t)r8 << 16 | (uint32_t)g8 << 8 | (uint32_t)b8;
            }
        }
        cur += used;
    }
    free(raw);
    *ow = (int)w; *oh = (int)h;
    return px;
}

/* ================================================================== JPEG */
struct id_jhuff {
    uint8_t bits[17], vals[256];
    int32_t maxcode[18], valptr[17], mincode[17];
    uint16_t look[512];       /* 9-bit lookahead: (length << 8) | symbol, 0 if longer */
    int present;
};

struct id_jcomp {
    int id, h, v, tq, td, ta;
    int bw, bh;               /* size in blocks, padded to whole MCUs */
    int cw, ch;               /* real size in blocks (for non-interleaved scans) */
    int16_t *coef;
    int pred;
    uint8_t *pix;             /* decoded samples, bw*8 x bh*8 */
};

struct id_jpeg {
    const uint8_t *p, *e;
    int w, h, ncomp, prog, restart_interval;
    int hmax, vmax, mcux, mcuy;
    uint16_t qt[4][64];
    struct id_jhuff dc[4], ac[4];
    struct id_jcomp comp[4];
    int adobe, adobe_transform;
    /* bit reader */
    uint32_t bitbuf;
    int bitcnt;
    int marker;               /* a marker was hit while reading entropy data */
    int eobrun;
    int fail;
};

static const uint8_t id_zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

static void id_jhuff_build(struct id_jhuff *t)
{
    int code = 0, k = 0;
    memset(t->look, 0, sizeof t->look);
    for (int l = 1; l <= 16; l++) {
        t->valptr[l] = k;
        t->mincode[l] = code;
        for (int i = 0; i < t->bits[l]; i++, k++, code++) {
            if (l <= 9) {
                int shift = 9 - l, base = code << shift;
                for (int j = 0; j < (1 << shift); j++)
                    if (base + j < 512) t->look[base + j] = (uint16_t)(l << 8 | t->vals[k]);
            }
        }
        t->maxcode[l] = t->bits[l] ? code - 1 : -1;
        code <<= 1;
    }
    t->maxcode[17] = 0x7fffffff;
    t->present = 1;
}

static void id_jfill(struct id_jpeg *j)
{
    while (j->bitcnt <= 24) {
        int b = 0;
        if (!j->marker && j->p < j->e) {
            b = *j->p++;
            if (b == 0xFF) {
                int b2 = j->p < j->e ? *j->p : 0xD9;
                if (b2 == 0) j->p++;
                else { j->marker = 1; j->p--; b = 0; }       /* leave the marker for the scan loop */
            }
        } else
            j->marker = 1;
        j->bitbuf |= (uint32_t)b << (24 - j->bitcnt);
        j->bitcnt += 8;
    }
}

static int id_jbits(struct id_jpeg *j, int n)
{
    if (n == 0) return 0;
    if (j->bitcnt < n) id_jfill(j);
    int v = (int)(j->bitbuf >> (32 - n));
    j->bitbuf <<= n;
    j->bitcnt -= n;
    return v;
}

static int id_jdecode(struct id_jpeg *j, const struct id_jhuff *t)
{
    if (j->bitcnt < 16) id_jfill(j);
    int look = t->look[j->bitbuf >> 23];
    if (look) {
        int l = look >> 8;
        j->bitbuf <<= l;
        j->bitcnt -= l;
        return look & 255;
    }
    int code = (int)(j->bitbuf >> 23);       /* first 9 bits */
    int l = 9;
    j->bitbuf <<= 9; j->bitcnt -= 9;
    for (;;) {
        l++;
        if (l > 16) { j->fail = 1; return 0; }
        code = (code << 1) | (int)(j->bitbuf >> 31);
        j->bitbuf <<= 1; j->bitcnt--;
        if (t->bits[l] && code <= t->maxcode[l] && code >= t->mincode[l])
            return t->vals[t->valptr[l] + code - t->mincode[l]];
    }
}

static int id_jextend(int v, int n) { return n && v < (1 << (n - 1)) ? v - (1 << n) + 1 : v; }

static void id_jreset_bits(struct id_jpeg *j) { j->bitbuf = 0; j->bitcnt = 0; j->marker = 0; }

/* decode one block of a baseline scan, or the DC/AC parts of a progressive scan */
static void id_jblock_baseline(struct id_jpeg *j, struct id_jcomp *c, int16_t *blk)
{
    int t = id_jdecode(j, &j->dc[c->td]);
    int diff = t ? id_jextend(id_jbits(j, t & 15), t & 15) : 0;
    c->pred += diff;
    blk[0] = (int16_t)c->pred;
    for (int k = 1; k < 64;) {
        int rs = id_jdecode(j, &j->ac[c->ta]);
        int s = rs & 15, r = rs >> 4;
        if (s == 0) {
            if (r < 15) break;
            k += 16;
            continue;
        }
        k += r;
        if (k > 63) { j->fail = 1; return; }
        blk[id_zigzag[k++]] = (int16_t)id_jextend(id_jbits(j, s), s);
    }
}

static void id_jblock_dc_first(struct id_jpeg *j, struct id_jcomp *c, int16_t *blk, int al)
{
    int t = id_jdecode(j, &j->dc[c->td]);
    int diff = t ? id_jextend(id_jbits(j, t & 15), t & 15) : 0;
    c->pred += diff;
    blk[0] = (int16_t)(c->pred * (1 << al));
}

static void id_jblock_dc_refine(struct id_jpeg *j, int16_t *blk, int al)
{
    if (id_jbits(j, 1)) blk[0] |= (int16_t)(1 << al);
}

static void id_jblock_ac_first(struct id_jpeg *j, struct id_jcomp *c, int16_t *blk, int ss, int se, int al)
{
    if (j->eobrun > 0) { j->eobrun--; return; }
    for (int k = ss; k <= se;) {
        int rs = id_jdecode(j, &j->ac[c->ta]);
        int s = rs & 15, r = rs >> 4;
        if (s == 0) {
            if (r < 15) {
                j->eobrun = (1 << r) - 1;
                if (r) j->eobrun += id_jbits(j, r);
                break;
            }
            k += 16;
            continue;
        }
        k += r;
        if (k > 63) { j->fail = 1; return; }
        blk[id_zigzag[k++]] = (int16_t)(id_jextend(id_jbits(j, s), s) * (1 << al));
    }
}

static void id_jblock_ac_refine(struct id_jpeg *j, struct id_jcomp *c, int16_t *blk, int ss, int se, int al)
{
    int p1 = 1 << al, m1 = -1 * (1 << al);
    int k = ss;
    if (j->eobrun <= 0) {
        for (; k <= se; k++) {
            int rs = id_jdecode(j, &j->ac[c->ta]);
            int s = rs & 15, r = rs >> 4, val = 0;
            if (s == 0) {
                if (r < 15) {
                    j->eobrun = (1 << r);
                    if (r) j->eobrun += id_jbits(j, r);
                    break;
                }
            } else {
                val = id_jbits(j, 1) ? p1 : m1;
            }
            while (k <= se) {
                int16_t *cf = &blk[id_zigzag[k]];
                if (*cf != 0) {
                    if (id_jbits(j, 1) && (*cf & p1) == 0) *cf = (int16_t)(*cf >= 0 ? *cf + p1 : *cf + m1);
                } else {
                    if (r == 0) { if (val) *cf = (int16_t)val; break; }
                    r--;
                }
                k++;
            }
            if (j->fail) return;
        }
    }
    if (j->eobrun > 0) {
        for (; k <= se; k++) {
            int16_t *cf = &blk[id_zigzag[k]];
            if (*cf != 0 && id_jbits(j, 1) && (*cf & p1) == 0) *cf = (int16_t)(*cf >= 0 ? *cf + p1 : *cf + m1);
        }
        j->eobrun--;
    }
}

static int id_jscan(struct id_jpeg *j, int ncs, int *cs, int ss, int se, int ah, int al)
{
    id_jreset_bits(j);
    j->eobrun = 0;
    for (int i = 0; i < ncs; i++) j->comp[cs[i]].pred = 0;
    int total, mcus_x;
    if (ncs == 1) {
        struct id_jcomp *c = &j->comp[cs[0]];
        mcus_x = c->cw;
        total = c->cw * c->ch;
    } else {
        mcus_x = j->mcux;
        total = j->mcux * j->mcuy;
    }
    int rst_left = j->restart_interval;
    for (int m = 0; m < total; m++) {
        if (j->restart_interval && rst_left == 0) {
            /* find the RSTn marker, skipping any leftover bits */
            id_jreset_bits(j);
            while (j->p + 1 < j->e && !(j->p[0] == 0xFF && j->p[1] >= 0xD0 && j->p[1] <= 0xD7)) {
                if (j->p[0] == 0xFF && j->p[1] != 0 && j->p[1] != 0xFF) return 0;   /* a different marker: the scan ended early */
                j->p++;
            }
            if (j->p + 1 >= j->e) return 0;
            j->p += 2;
            for (int i = 0; i < ncs; i++) j->comp[cs[i]].pred = 0;
            j->eobrun = 0;
            rst_left = j->restart_interval;
        }
        rst_left--;
        if (ncs == 1) {
            struct id_jcomp *c = &j->comp[cs[0]];
            int bx = m % mcus_x, by = m / mcus_x;
            int16_t *blk = c->coef + ((size_t)by * c->bw + bx) * 64;
            if (!j->prog) id_jblock_baseline(j, c, blk);
            else if (ss == 0) { if (ah == 0) id_jblock_dc_first(j, c, blk, al); else id_jblock_dc_refine(j, blk, al); }
            else { if (ah == 0) id_jblock_ac_first(j, c, blk, ss, se, al); else id_jblock_ac_refine(j, c, blk, ss, se, al); }
        } else {
            int mx = m % mcus_x, my = m / mcus_x;
            for (int i = 0; i < ncs; i++) {
                struct id_jcomp *c = &j->comp[cs[i]];
                for (int v = 0; v < c->v; v++)
                    for (int h = 0; h < c->h; h++) {
                        int16_t *blk = c->coef + ((size_t)(my * c->v + v) * c->bw + (mx * c->h + h)) * 64;
                        if (!j->prog) id_jblock_baseline(j, c, blk);
                        else if (ah == 0) id_jblock_dc_first(j, c, blk, al);
                        else id_jblock_dc_refine(j, blk, al);
                    }
            }
        }
        if (j->fail) return -1;
        if (j->marker && j->bitcnt <= 0 && m + 1 < total && !j->restart_interval) {
            /* ran out of data: leave the rest of the picture as it is */
            return 0;
        }
    }
    return 0;
}

#define ID_F2F(x) ((int)((x) * 4096 + 0.5))
#define ID_FSH(x) ((x) * 4096)
#define ID_IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7) \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3; \
    p2 = s2; p3 = s6; \
    p1 = (p2 + p3) * ID_F2F(0.5411961f); \
    t2 = p1 + p3 * ID_F2F(-1.847759065f); \
    t3 = p1 + p2 * ID_F2F(0.765366865f); \
    p2 = s0; p3 = s4; \
    t0 = ID_FSH(p2 + p3); t1 = ID_FSH(p2 - p3); \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2; \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1; \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2; \
    p5 = (p3 + p4) * ID_F2F(1.175875602f); \
    t0 = t0 * ID_F2F(0.298631336f); t1 = t1 * ID_F2F(2.053119869f); \
    t2 = t2 * ID_F2F(3.072711026f); t3 = t3 * ID_F2F(1.501321110f); \
    p1 = p5 + p1 * ID_F2F(-0.899976223f); p2 = p5 + p2 * ID_F2F(-2.562915447f); \
    p3 = p3 * ID_F2F(-1.961570560f); p4 = p4 * ID_F2F(-0.390180644f); \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static uint8_t id_clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

static void id_jidct(uint8_t *out, int stride, const int16_t *coef, const uint16_t *q)
{
    int val[64], d[64];
    for (int i = 0; i < 64; i++) {
        int c = coef[i] * q[i];
        d[i] = c < -2048 ? -2048 : c > 2048 ? 2048 : c;     /* real data never gets near this; broken data must not overflow */
    }
    int *v = val;
    for (int i = 0; i < 8; i++, v++) {
        const int *dd = d + i;
        if (!dd[8] && !dd[16] && !dd[24] && !dd[32] && !dd[40] && !dd[48] && !dd[56]) {
            int dc = dd[0] * 4;
            v[0] = v[8] = v[16] = v[24] = v[32] = v[40] = v[48] = v[56] = dc;
        } else {
            ID_IDCT_1D(dd[0], dd[8], dd[16], dd[24], dd[32], dd[40], dd[48], dd[56])
            x0 += 512; x1 += 512; x2 += 512; x3 += 512;
            v[0] = (x0 + t3) >> 10; v[56] = (x0 - t3) >> 10;
            v[8] = (x1 + t2) >> 10; v[48] = (x1 - t2) >> 10;
            v[16] = (x2 + t1) >> 10; v[40] = (x2 - t1) >> 10;
            v[24] = (x3 + t0) >> 10; v[32] = (x3 - t0) >> 10;
        }
    }
    v = val;
    for (int i = 0; i < 8; i++, v += 8, out += stride) {
        ID_IDCT_1D(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7])
        x0 += 65536 + (128 << 17); x1 += 65536 + (128 << 17); x2 += 65536 + (128 << 17); x3 += 65536 + (128 << 17);
        out[0] = id_clamp8((x0 + t3) >> 17); out[7] = id_clamp8((x0 - t3) >> 17);
        out[1] = id_clamp8((x1 + t2) >> 17); out[6] = id_clamp8((x1 - t2) >> 17);
        out[2] = id_clamp8((x2 + t1) >> 17); out[5] = id_clamp8((x2 - t1) >> 17);
        out[3] = id_clamp8((x3 + t0) >> 17); out[4] = id_clamp8((x3 - t0) >> 17);
    }
}

static uint32_t *id_jpeg(const uint8_t *d, size_t n, int *ow, int *oh)
{
    struct id_jpeg *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    uint32_t *res = NULL;
    j->p = d; j->e = d + n;
    int have_sof = 0, scans = 0;
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) goto done;
    j->p += 2;
    for (;;) {
        /* next marker */
        while (j->p < j->e && *j->p != 0xFF) j->p++;
        while (j->p < j->e && *j->p == 0xFF) j->p++;
        if (j->p >= j->e) break;
        int m = *j->p++;
        if (m == 0xD9) break;
        if (m == 0 || m == 1 || (m >= 0xD0 && m <= 0xD8)) continue;
        if (j->e - j->p < 2) break;
        int len = j->p[0] << 8 | j->p[1];
        if (len < 2 || (size_t)(j->e - j->p) < (size_t)len) break;
        const uint8_t *seg = j->p + 2;
        int sl = len - 2;
        j->p += len;
        if (m == 0xDB) {                                  /* quantization tables */
            while (sl >= 1) {
                int pq = seg[0] >> 4, tq = seg[0] & 15;
                seg++; sl--;
                if (tq > 3) goto done;
                for (int i = 0; i < 64; i++) {
                    if (pq) { if (sl < 2) goto done; j->qt[tq][id_zigzag[i]] = (uint16_t)(seg[0] << 8 | seg[1]); seg += 2; sl -= 2; }
                    else { if (sl < 1) goto done; j->qt[tq][id_zigzag[i]] = seg[0]; seg++; sl--; }
                }
            }
        } else if (m == 0xC4) {                           /* Huffman tables */
            while (sl >= 17) {
                int tc = seg[0] >> 4, th = seg[0] & 15;
                if (th > 3 || tc > 1) goto done;
                struct id_jhuff *t = tc ? &j->ac[th] : &j->dc[th];
                memset(t, 0, sizeof *t);
                int total = 0;
                for (int i = 1; i <= 16; i++) { t->bits[i] = seg[i]; total += seg[i]; }
                seg += 17; sl -= 17;
                if (total > 256 || sl < total) goto done;
                memcpy(t->vals, seg, (size_t)total);
                seg += total; sl -= total;
                id_jhuff_build(t);
            }
        } else if (m == 0xC0 || m == 0xC1 || m == 0xC2) { /* start of frame */
            if (have_sof || sl < 6 || seg[0] != 8) goto done;
            j->prog = (m == 0xC2);
            j->h = seg[1] << 8 | seg[2]; j->w = seg[3] << 8 | seg[4];
            j->ncomp = seg[5];
            if (!id_size_ok(j->w, j->h) || (j->ncomp != 1 && j->ncomp != 3 && j->ncomp != 4) || sl < 6 + 3 * j->ncomp) goto done;
            for (int i = 0; i < j->ncomp; i++) {
                struct id_jcomp *c = &j->comp[i];
                c->id = seg[6 + 3 * i]; c->h = seg[7 + 3 * i] >> 4; c->v = seg[7 + 3 * i] & 15; c->tq = seg[8 + 3 * i] & 3;
                if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4) goto done;
                if (c->h > j->hmax) j->hmax = c->h;
                if (c->v > j->vmax) j->vmax = c->v;
            }
            j->mcux = (j->w + 8 * j->hmax - 1) / (8 * j->hmax);
            j->mcuy = (j->h + 8 * j->vmax - 1) / (8 * j->vmax);
            for (int i = 0; i < j->ncomp; i++) {
                struct id_jcomp *c = &j->comp[i];
                c->bw = j->mcux * c->h; c->bh = j->mcuy * c->v;
                int cwpx = (j->w * c->h + j->hmax - 1) / j->hmax, chpx = (j->h * c->v + j->vmax - 1) / j->vmax;
                c->cw = (cwpx + 7) / 8; c->ch = (chpx + 7) / 8;
                size_t cnt = (size_t)c->bw * c->bh * 64;
                c->coef = calloc(cnt, sizeof(int16_t));
                if (!c->coef) goto done;
            }
            have_sof = 1;
        } else if (m == 0xC3 || (m >= 0xC5 && m <= 0xCF && m != 0xC8 && m != 0xCC)) {
            goto done;                                    /* lossless / arithmetic coding: not supported */
        } else if (m == 0xDD) {
            if (sl >= 2) j->restart_interval = seg[0] << 8 | seg[1];
        } else if (m == 0xEE && sl >= 12 && !memcmp(seg, "Adobe", 5)) {
            j->adobe = 1; j->adobe_transform = seg[11];
        } else if (m == 0xDA) {                           /* start of scan */
            if (!have_sof || sl < 1) goto done;
            int ncs = seg[0];
            if (ncs < 1 || ncs > 4 || sl < 1 + 2 * ncs + 3) goto done;
            int cs[4];
            for (int i = 0; i < ncs; i++) {
                int cid = seg[1 + 2 * i], k;
                for (k = 0; k < j->ncomp; k++) if (j->comp[k].id == cid) break;
                if (k == j->ncomp) goto done;
                cs[i] = k;
                j->comp[k].td = seg[2 + 2 * i] >> 4 & 3;
                j->comp[k].ta = seg[2 + 2 * i] & 3;
            }
            int ss = seg[1 + 2 * ncs], se = seg[2 + 2 * ncs], ah = seg[3 + 2 * ncs] >> 4, al = seg[3 + 2 * ncs] & 15;
            if (!j->prog) { ss = 0; se = 63; ah = al = 0; }
            if (ss > 63 || se > 63 || ss > se || al > 13) goto done;
            if (j->prog && ss == 0 && se != 0) goto done;
            if (j->prog && ss > 0 && ncs != 1) goto done;
            /* j->p is right after the scan header: entropy-coded data follows */
            if (id_jscan(j, ncs, cs, ss, se, ah, al) < 0) { if (scans == 0) goto done; }
            scans++;
            /* skip to the next marker */
            id_jreset_bits(j);
        }
    }
    if (!have_sof || !scans) goto done;
    {
        /* IDCT of every block */
        for (int i = 0; i < j->ncomp; i++) {
            struct id_jcomp *c = &j->comp[i];
            size_t stride = (size_t)c->bw * 8;
            c->pix = malloc(stride * (size_t)c->bh * 8);
            if (!c->pix) goto done;
            for (int by = 0; by < c->bh; by++)
                for (int bx = 0; bx < c->bw; bx++)
                    id_jidct(c->pix + (size_t)by * 8 * stride + (size_t)bx * 8, (int)stride, c->coef + ((size_t)by * c->bw + bx) * 64, j->qt[c->tq]);
        }
        uint32_t *px = malloc((size_t)j->w * j->h * 4);
        if (!px) goto done;
        /* colour conversion, with simple bilinear upsampling of subsampled components */
        for (int y = 0; y < j->h; y++) {
            for (int x = 0; x < j->w; x++) {
                int s[4] = {0, 0, 0, 0};
                for (int i = 0; i < j->ncomp; i++) {
                    struct id_jcomp *c = &j->comp[i];
                    size_t stride = (size_t)c->bw * 8;
                    if (c->h == j->hmax && c->v == j->vmax) {
                        s[i] = c->pix[(size_t)y * stride + (size_t)x];
                    } else {
                        /* position in the component, in 1/16 sample units, centred */
                        int fx = ((2 * x + 1) * c->h * 16) / (2 * j->hmax) - 8, fy = ((2 * y + 1) * c->v * 16) / (2 * j->vmax) - 8;
                        int cwpx = (j->w * c->h + j->hmax - 1) / j->hmax, chpx = (j->h * c->v + j->vmax - 1) / j->vmax;
                        int x0 = fx >> 4, y0 = fy >> 4, ax = fx & 15, ay = fy & 15;
                        int x1 = x0 + 1, y1 = y0 + 1;
                        if (x0 < 0) x0 = 0;
                        if (y0 < 0) y0 = 0;
                        if (x1 < 0) x1 = 0;
                        if (y1 < 0) y1 = 0;
                        if (x0 >= cwpx) x0 = cwpx - 1;
                        if (x1 >= cwpx) x1 = cwpx - 1;
                        if (y0 >= chpx) y0 = chpx - 1;
                        if (y1 >= chpx) y1 = chpx - 1;
                        int a = c->pix[(size_t)y0 * stride + (size_t)x0], b = c->pix[(size_t)y0 * stride + (size_t)x1];
                        int cc = c->pix[(size_t)y1 * stride + (size_t)x0], dd = c->pix[(size_t)y1 * stride + (size_t)x1];
                        s[i] = ((a * (16 - ax) + b * ax) * (16 - ay) + (cc * (16 - ax) + dd * ax) * ay + 128) >> 8;
                    }
                }
                int r, g, b;
                if (j->ncomp == 1) {
                    r = g = b = s[0];
                } else {
                    int ycc = (j->ncomp == 3) ? !(j->adobe && j->adobe_transform == 0) : (j->adobe && j->adobe_transform == 2);
                    if (ycc) {
                        int yy = s[0], cb = s[1] - 128, cr = s[2] - 128;
                        r = id_clamp8(yy + ((91881 * cr) >> 16));
                        g = id_clamp8(yy - ((22554 * cb + 46802 * cr) >> 16));
                        b = id_clamp8(yy + ((116130 * cb) >> 16));
                    } else {
                        r = s[0]; g = s[1]; b = s[2];
                    }
                    if (j->ncomp == 4) {                    /* Adobe CMYK: stored inverted */
                        int k = s[3];
                        if (ycc) { r = 255 - r; g = 255 - g; b = 255 - b; }
                        r = r * k / 255; g = g * k / 255; b = b * k / 255;
                    }
                }
                px[(size_t)y * j->w + x] = 0xFF000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
            }
        }
        *ow = j->w; *oh = j->h;
        res = px;
    }
done:
    for (int i = 0; i < 4; i++) { free(j->comp[i].coef); free(j->comp[i].pix); }
    free(j);
    return res;
}

/* ================================================================== GIF (first picture) */
static uint32_t *id_gif(const uint8_t *d, size_t n, int *ow, int *oh)
{
    if (n < 13 || (memcmp(d, "GIF87a", 6) && memcmp(d, "GIF89a", 6))) return NULL;
    int sw = d[6] | d[7] << 8, sh = d[8] | d[9] << 8;
    if (!id_size_ok(sw, sh)) return NULL;
    int flags = d[10], bgi = d[11];
    size_t pos = 13;
    uint32_t gpal[256];
    int gn = 0;
    if (flags & 0x80) {
        gn = 2 << (flags & 7);
        if (pos + (size_t)gn * 3 > n) return NULL;
        for (int i = 0; i < gn; i++) gpal[i] = 0xFF000000u | (uint32_t)d[pos + 3 * i] << 16 | (uint32_t)d[pos + 3 * i + 1] << 8 | d[pos + 3 * i + 2];
        pos += (size_t)gn * 3;
    }
    (void)bgi;
    int transp = -1;
    uint32_t *px = calloc((size_t)sw * sh, 4);
    if (!px) return NULL;
    while (pos < n) {
        int b = d[pos++];
        if (b == 0x21) {                                  /* extension */
            if (pos >= n) break;
            int label = d[pos++];
            if (label == 0xF9 && pos + 5 < n && d[pos] >= 4) { if (d[pos + 1] & 1) transp = d[pos + 4]; }
            while (pos < n && d[pos]) pos += (size_t)d[pos] + 1;
            pos++;
        } else if (b == 0x2C) {                           /* image */
            if (pos + 9 > n) break;
            int ix = d[pos] | d[pos + 1] << 8, iy = d[pos + 2] | d[pos + 3] << 8, iw = d[pos + 4] | d[pos + 5] << 8, ih = d[pos + 6] | d[pos + 7] << 8;
            int lf = d[pos + 8];
            pos += 9;
            uint32_t lpal[256];
            const uint32_t *pal = gpal;
            int pn = gn;
            if (lf & 0x80) {
                pn = 2 << (lf & 7);
                if (pos + (size_t)pn * 3 > n) break;
                for (int i = 0; i < pn; i++) lpal[i] = 0xFF000000u | (uint32_t)d[pos + 3 * i] << 16 | (uint32_t)d[pos + 3 * i + 1] << 8 | d[pos + 3 * i + 2];
                pos += (size_t)pn * 3;
                pal = lpal;
            }
            if (pos >= n || iw <= 0 || ih <= 0 || !id_size_ok(iw, ih)) break;
            int minc = d[pos++];
            if (minc < 1 || minc > 11) break;
            uint8_t *idx = malloc((size_t)iw * ih);
            if (!idx) break;
            memset(idx, 0, (size_t)iw * ih);
            /* LZW */
            int clear = 1 << minc, eoi = clear + 1, next = eoi + 1, csz = minc + 1;
            static uint16_t prefix[4096];
            static uint8_t suffix[4096], stack[4097];
            uint32_t acc = 0;
            int nb = 0, prev = -1;
            size_t out = 0, total = (size_t)iw * ih;
            int done = 0;
            while (pos < n && !done) {
                int blen = d[pos++];
                if (!blen) break;
                for (int bi = 0; bi < blen && pos < n && !done; bi++) {
                    acc |= (uint32_t)d[pos++] << nb;
                    nb += 8;
                    while (nb >= csz) {
                        int code = (int)(acc & ((1u << csz) - 1));
                        acc >>= csz; nb -= csz;
                        if (code == clear) { next = eoi + 1; csz = minc + 1; prev = -1; continue; }
                        if (code == eoi) { done = 1; break; }
                        int sp = 0, cur = code;
                        if (prev < 0) {
                            if (code >= clear) { done = 1; break; }
                            if (out < total) idx[out++] = (uint8_t)code;
                            prev = code;
                            continue;
                        }
                        if (code >= next) {
                            if (code > next) { done = 1; break; }
                            stack[sp++] = 0;      /* patched below */
                            cur = prev;
                        }
                        while (cur >= clear) {
                            if (sp >= 4096) { done = 1; break; }
                            stack[sp++] = suffix[cur];
                            cur = prefix[cur];
                        }
                        if (done) break;
                        stack[sp++] = (uint8_t)cur;
                        int first = cur;
                        if (code >= next) stack[0] = (uint8_t)first;
                        while (sp > 0 && out < total) idx[out++] = stack[--sp];
                        if (next < 4096) {
                            prefix[next] = (uint16_t)prev;
                            suffix[next] = (uint8_t)first;
                            next++;
                            if (next == (1 << csz) && csz < 12) csz++;
                        }
                        prev = code;
                    }
                }
            }
            while (pos < n && d[pos]) pos += (size_t)d[pos] + 1;
            pos++;
            int interlaced = (lf & 0x40) != 0;
            int row = 0, pass = 0;
            for (int y = 0; y < ih; y++) {
                int dy = y;
                if (interlaced) {
                    dy = row;
                    static const int start[4] = {0, 4, 2, 1}, step[4] = {8, 8, 4, 2};
                    row += step[pass];
                    while (row >= ih && pass < 3) { pass++; row = start[pass]; }
                }
                int py = iy + dy;
                if (py < 0 || py >= sh) continue;
                for (int x = 0; x < iw; x++) {
                    int px_ = ix + x;
                    if (px_ < 0 || px_ >= sw) continue;
                    int ci = idx[(size_t)y * iw + x];
                    if (ci == transp || ci >= pn) continue;
                    px[(size_t)py * sw + px_] = pal[ci];
                }
            }
            free(idx);
            *ow = sw; *oh = sh;
            return px;                                    /* first picture only */
        } else if (b == 0x3B) break;
        else break;
    }
    free(px);
    return NULL;
}

/* ================================================================== BMP */
static uint32_t *id_bmp(const uint8_t *d, size_t n, int *ow, int *oh)
{
    if (n < 26 || d[0] != 'B' || d[1] != 'M') return NULL;
    uint32_t off = d[10] | d[11] << 8 | d[12] << 16 | (uint32_t)d[13] << 24;
    uint32_t hs = d[14] | d[15] << 8 | d[16] << 16 | (uint32_t)d[17] << 24;
    int w, h, bpp, comp = 0;
    uint32_t ncol = 0;
    if (hs == 12) {
        w = d[18] | d[19] << 8; h = d[20] | d[21] << 8; bpp = d[24] | d[25] << 8;
    } else if (hs >= 40 && n >= 14 + (size_t)hs) {
        w = (int32_t)(d[18] | d[19] << 8 | d[20] << 16 | (uint32_t)d[21] << 24);
        h = (int32_t)(d[22] | d[23] << 8 | d[24] << 16 | (uint32_t)d[25] << 24);
        bpp = d[28] | d[29] << 8;
        comp = (int)(d[30] | d[31] << 8 | d[32] << 16 | (uint32_t)d[33] << 24);
        ncol = d[46] | d[47] << 8 | d[48] << 16 | (uint32_t)d[49] << 24;
    } else
        return NULL;
    int topdown = h < 0;
    if (topdown) h = -h;
    if (!id_size_ok(w, h) || (comp != 0 && comp != 3)) return NULL;
    uint32_t pal[256];
    memset(pal, 0, sizeof pal);
    if (bpp <= 8) {
        int cnt = ncol ? (int)ncol : 1 << bpp;
        if (cnt > 256) cnt = 256;
        size_t pp = 14 + (size_t)hs, esz = hs == 12 ? 3 : 4;
        for (int i = 0; i < cnt && pp + esz <= n; i++, pp += esz) pal[i] = 0xFF000000u | (uint32_t)d[pp + 2] << 16 | (uint32_t)d[pp + 1] << 8 | d[pp];
    } else if (bpp != 16 && bpp != 24 && bpp != 32)
        return NULL;
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    if (bpp == 16) { rm = 0x7C00; gm = 0x03E0; bm = 0x001F; }
    if (comp == 3 && hs >= 40 && n >= 14 + 40 + 12) {
        rm = d[54] | d[55] << 8 | d[56] << 16 | (uint32_t)d[57] << 24;
        gm = d[58] | d[59] << 8 | d[60] << 16 | (uint32_t)d[61] << 24;
        bm = d[62] | d[63] << 8 | d[64] << 16 | (uint32_t)d[65] << 24;
        if (hs >= 56 && n >= 70) am = d[66] | d[67] << 8 | d[68] << 16 | (uint32_t)d[69] << 24;
    }
    size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
    if (off >= n || (n - off) / stride < (size_t)h) {
        if (off >= n) return NULL;
    }
    uint32_t *px = malloc((size_t)w * h * 4);
    if (!px) return NULL;
    for (int y = 0; y < h; y++) {
        size_t rowoff = (size_t)off + (size_t)y * stride;
        int dy = topdown ? y : h - 1 - y;
        for (int x = 0; x < w; x++) {
            uint32_t v = 0xFF000000u;
            if (rowoff + stride <= n || rowoff + ((size_t)x * bpp) / 8 + (bpp >= 8 ? bpp / 8 : 1) <= n) {
                const uint8_t *r = d + rowoff;
                if (bpp == 24) {
                    if (rowoff + (size_t)x * 3 + 3 <= n) v = 0xFF000000u | (uint32_t)r[3 * x + 2] << 16 | (uint32_t)r[3 * x + 1] << 8 | r[3 * x];
                } else if (bpp == 32) {
                    if (rowoff + (size_t)x * 4 + 4 <= n) {
                        uint32_t p = r[4 * x] | r[4 * x + 1] << 8 | r[4 * x + 2] << 16 | (uint32_t)r[4 * x + 3] << 24;
                        if (comp == 3 && rm) {
                            int rs = __builtin_ctz(rm), gs = __builtin_ctz(gm ? gm : 1), bs = __builtin_ctz(bm ? bm : 1);
                            uint32_t a = am ? ((p & am) >> __builtin_ctz(am)) : 255;
                            v = (a & 255) << 24 | ((p & rm) >> rs & 255) << 16 | ((p & gm) >> gs & 255) << 8 | ((p & bm) >> bs & 255);
                        } else
                            v = 0xFF000000u | (p & 0xFFFFFF);      /* the 4th byte is normally unused in BMP: opaque */
                    }
                } else if (bpp == 16) {
                    if (rowoff + (size_t)x * 2 + 2 <= n) {
                        uint32_t p = r[2 * x] | r[2 * x + 1] << 8;
                        int rb = __builtin_popcount(rm), gb = __builtin_popcount(gm), bb = __builtin_popcount(bm);
                        int rr = rb ? (int)((p & rm) >> __builtin_ctz(rm)) * 255 / ((1 << rb) - 1) : 0;
                        int gg = gb ? (int)((p & gm) >> __builtin_ctz(gm)) * 255 / ((1 << gb) - 1) : 0;
                        int bbv = bb ? (int)((p & bm) >> __builtin_ctz(bm)) * 255 / ((1 << bb) - 1) : 0;
                        v = 0xFF000000u | (uint32_t)rr << 16 | (uint32_t)gg << 8 | (uint32_t)bbv;
                    }
                } else {
                    size_t bo = ((size_t)x * bpp) / 8;
                    if (rowoff + bo < n) {
                        int per = 8 / bpp, sh = 8 - bpp * (x % per + 1);
                        v = pal[(r[bo] >> sh) & ((1 << bpp) - 1)];
                    }
                }
            }
            px[(size_t)dy * w + x] = v;
        }
    }
    *ow = w; *oh = h;
    return px;
}

/* ================================================================== dispatch and scaling */
static uint32_t *id_decode(const uint8_t *d, size_t n, int *w, int *h)
{
    if (n >= 8 && d[0] == 137 && d[1] == 'P') return id_png(d, n, w, h);
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8) return id_jpeg(d, n, w, h);
    if (n >= 6 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F') return id_gif(d, n, w, h);
    if (n >= 2 && d[0] == 'B' && d[1] == 'M') return id_bmp(d, n, w, h);
    return NULL;
}

/* area-averaging resize (good for shrinking), bilinear when enlarging. Returns a new array. */
static uint32_t *id_scale(const uint32_t *src, int sw, int sh, int dw, int dh)
{
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    uint32_t *dst = malloc((size_t)dw * dh * 4);
    if (!dst) return NULL;
    if (dw == sw && dh == sh) { memcpy(dst, src, (size_t)dw * dh * 4); return dst; }
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((long)y * sh / dh), y1 = (int)((long)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((long)x * sw / dw), x1 = (int)((long)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            unsigned a = 0, r = 0, g = 0, b = 0, cnt = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    uint32_t p = src[(size_t)yy * sw + xx];
                    unsigned pa = p >> 24;
                    a += pa; r += (p >> 16 & 255) * pa; g += (p >> 8 & 255) * pa; b += (p & 255) * pa;
                    cnt++;
                }
            if (!a) dst[(size_t)y * dw + x] = 0;
            else dst[(size_t)y * dw + x] = (a / cnt) << 24 | (r / a) << 16 | (g / a) << 8 | (b / a);
        }
    }
    return dst;
}
#endif
