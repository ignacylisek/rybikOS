// rgui - the rybikOS desktop, written from scratch.
// Draws straight to the Linux framebuffer (/dev/fb0), reads keyboard, mouse and touchpad from
// /dev/input/event*.
//
// Speed: the screen is only redrawn where something changed ("damage rectangles") and only that
// part is copied to the framebuffer. Mouse movement just repaints a 12x17 patch.
//
// Apps live in gui_*.h and plug in through `struct app`: Notes, Code (Python), Files,
// Calculator, Minesweeper, Snake, System info, About.
//
// Exit codes (the menu reads them): 0 back to text menu, 2 no framebuffer, 10 reboot,
// 11 power off, 12 open the text shell.
//
// Build with -DRGUI_TEST for a headless test build driven by a script (see test section).
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>

#include "fontaa.h"
#include "icons.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"   /* app tables leave the optional hooks empty */

#define EX_MENU 0
#define EX_NOFB 2
#define EX_REBOOT 10
#define EX_POWEROFF 11
#define EX_SHELL 12

#define RGB(r, g, b) ((uint32_t)(((r) << 16) | ((g) << 8) | (b)))

/* ------------------------------------------------------------------ colors */
#define C_TASKBAR RGB(20, 22, 30)
#define C_TASK_LINE RGB(64, 72, 100)
#define C_BTN RGB(58, 64, 84)
#define C_BTN_HOV RGB(78, 86, 112)
#define C_BTN_DIS RGB(40, 43, 54)
#define C_WIN_BORDER RGB(70, 80, 112)
#define C_TITLE_OFF RGB(52, 56, 72)
#define C_BODY RGB(32, 35, 46)
#define C_TEXT_BG RGB(18, 20, 27)
#define C_TEXT RGB(226, 231, 242)
#define C_DIM RGB(150, 158, 180)
#define C_GOOD RGB(110, 210, 140)
#define C_WARN RGB(240, 180, 80)
#define C_BAD RGB(240, 100, 100)
#define C_CLOSE RGB(190, 60, 60)
#define C_CLOSE_HOV RGB(225, 80, 80)
#define C_MENU RGB(28, 31, 42)

/* colors that the theme setting changes */
static uint32_t C_BG_TOP = RGB(22, 40, 72), C_BG_BOT = RGB(8, 14, 28), C_LOGO = RGB(34, 56, 94), C_BTN_HI = RGB(52, 102, 190), C_TITLE_ON = RGB(52, 102, 190), C_SEL = RGB(52, 102, 190);

/* ------------------------------------------------------------------ state */
static uint32_t *scene, *frame, *layer;   // scene: desktop+windows; frame: scene+cursor; layer: window animation
static int W, H, S = 1;                   // screen size and UI scale
static int CW, CH, TB, TH, BTNH, BD;      // char width/height, taskbar, titlebar, button height, border
static int running = 1, exit_code = EX_MENU;
static int persistent;
static char home[256] = "/data/home";
static int blink = 1;                     // text caret phase (shared by the editors)
static int anim_on = 1;

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

#ifdef RGUI_TEST
static long vnow;   // virtual clock so tests are deterministic
static long now_ms(void) { return vnow; }
#else
static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}
#endif
#ifdef RGUI_TEST
#define wall_time() ((time_t)(1700000000 + vnow / 1000))   /* deterministic clock for tests */
#else
#define wall_time() time(NULL)
#endif

static long real_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

/* easing curves, t and result are 0..1000 */
static int ease_out(int t)
{
    long u = 1000 - clampi(t, 0, 1000);
    return (int)(1000 - u * u * u / 1000000);
}

/* ------------------------------------------------------------------ damage rectangles */
static int dm_x0, dm_y0, dm_x1, dm_y1;   // bounding box of what must be redrawn (empty when x1<=x0)

static void damage(int x, int y, int w, int h)
{
    int x1 = imin(x + w, W), y1 = imin(y + h, H);
    x = imax(x, 0);
    y = imax(y, 0);
    if (x1 <= x || y1 <= y)
        return;
    if (dm_x1 <= dm_x0) {
        dm_x0 = x; dm_y0 = y; dm_x1 = x1; dm_y1 = y1;
    } else {
        dm_x0 = imin(dm_x0, x); dm_y0 = imin(dm_y0, y);
        dm_x1 = imax(dm_x1, x1); dm_y1 = imax(dm_y1, y1);
    }
}
static void damage_all(void) { damage(0, 0, W, H); }

/* ------------------------------------------------------------------ drawing */
static uint32_t *gx;                         // buffer being drawn to (scene or layer)
static int ra_x0, ra_y0, ra_x1, ra_y1;       // render area: nothing outside is touched
static int clx0, cly0, clx1, cly1;           // current clip (always inside the render area)

static void set_clip(int x, int y, int w, int h)
{
    clx0 = imax(imax(x, 0), ra_x0);
    cly0 = imax(imax(y, 0), ra_y0);
    clx1 = imin(imin(x + w, W), ra_x1);
    cly1 = imin(imin(y + h, H), ra_y1);
}
static void clip_reset(void) { set_clip(0, 0, W, H); }

#ifdef RGUI_TEST
/* Text overlap checker (script command "textcheck"): while tc_on, every text() is recorded and compared with
   the text drawn before it. Big fills hide older text (a window on top of something), small ones do not. */
static int tc_on, tc_issues;
static char tc_label[80];
struct tcbox { int x0, y0, x1, y1; char s[40]; };
static struct tcbox tcb[8000];
static int ntcb;
static char tc_seen[600][200];
static int ntc_seen;
static void tc_report(const char *kind, const char *a, const char *b)
{
    char key[200];
    snprintf(key, sizeof key, "%s|%.40s|%.40s", kind, a, b ? b : "");
    for (int i = 0; i < ntc_seen; i++)
        if (!strcmp(tc_seen[i], key))
            return;
    if (ntc_seen < 600)
        snprintf(tc_seen[ntc_seen++], sizeof tc_seen[0], "%s", key);
    tc_issues++;
    if (b)
        fprintf(stderr, "TEXTCHECK [%s] %s: \"%.40s\" vs \"%.40s\"\n", tc_label, kind, a, b);
    else
        fprintf(stderr, "TEXTCHECK [%s] %s: \"%.60s\"\n", tc_label, kind, a);
}
static void tc_cover(int x0, int y0, int x1, int y1)
{
    int j = 0;
    for (int i = 0; i < ntcb; i++)
        if (!(tcb[i].x0 < x1 && tcb[i].x1 > x0 && tcb[i].y0 < y1 && tcb[i].y1 > y0))
            tcb[j++] = tcb[i];
    ntcb = j;
}
#endif

static void fill(int x, int y, int w, int h, uint32_t c)
{
    int x0 = imax(x, clx0), y0 = imax(y, cly0), x1 = imin(x + w, clx1), y1 = imin(y + h, cly1);
#ifdef RGUI_TEST
    if (tc_on && (x1 - x0) * (y1 - y0) >= 600)
        tc_cover(x0, y0, x1, y1);
#endif
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *p = gx + (size_t)yy * W;
        for (int xx = x0; xx < x1; xx++)
            p[xx] = c;
    }
}

static void outline(int x, int y, int w, int h, uint32_t c, int t)
{
    fill(x, y, w, t, c);
    fill(x, y + h - t, w, t, c);
    fill(x, y, t, h, c);
    fill(x + w - t, y, t, h, c);
}

static uint32_t mix(uint32_t a, uint32_t b, int alpha)   // alpha 0..256 of b
{
    int inv = 256 - alpha;
    uint32_t rb = (((a & 0xff00ffu) * inv + (b & 0xff00ffu) * alpha) >> 8) & 0xff00ffu;
    uint32_t g = (((a & 0x00ff00u) * inv + (b & 0x00ff00u) * alpha) >> 8) & 0x00ff00u;
    return rb | g;
}

static void shade(int x, int y, int w, int h, int amount)   // darken by amount/256
{
    int x0 = imax(x, clx0), y0 = imax(y, cly0), x1 = imin(x + w, clx1), y1 = imin(y + h, cly1);
    uint32_t k = 256 - clampi(amount, 0, 256);
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *p = gx + (size_t)yy * W;
        for (int xx = x0; xx < x1; xx++) {
            uint32_t c = p[xx];
            p[xx] = ((((c & 0xff00ffu) * k) >> 8) & 0xff00ffu) | ((((c & 0x00ff00u) * k) >> 8) & 0x00ff00u);
        }
    }
}

static uint32_t lerp(uint32_t a, uint32_t b, int t, int max)
{
    int ar = a >> 16 & 255, ag = a >> 8 & 255, ab = a & 255;
    int br = b >> 16 & 255, bg = b >> 8 & 255, bb = b & 255;
    return RGB(ar + (br - ar) * t / max, ag + (bg - ag) * t / max, ab + (bb - ab) * t / max);
}

static int isqrt_i(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v)
        r++;
    return r;
}

/* rounded rectangle with a vertical gradient and smooth (antialiased) corners */
static void fill_round(int x, int y, int w, int h, int r, uint32_t top, uint32_t bot)
{
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    for (int i = 0; i < h; i++) {
        uint32_t col = lerp(top, bot, i, h > 1 ? h - 1 : 1);
        int dy = i < r ? r - 1 - i : i >= h - r ? i - (h - r) : -1;   /* rows from the corner centre row, -1 = straight */
        if (dy < 0 || r == 0) {
            fill(x, y + i, w, 1, col);
            continue;
        }
        fill(x + r, y + i, w - 2 * r, 1, col);
        for (int k = 0; k < r; k++) {
            float ddx = (float)(r - 1 - k) + 0.5f, ddy = (float)dy + 0.5f;
            float cov = (float)r + 0.5f - sqrtf(ddx * ddx + ddy * ddy);
            if (cov <= 0) continue;
            int px_l = x + k, px_r = x + w - 1 - k;
            if (cov >= 1) {
                fill(px_l, y + i, 1, 1, col);
                fill(px_r, y + i, 1, 1, col);
            } else {
                int al = (int)(cov * 256);
                for (int side = 0; side < 2; side++) {
                    int px = side ? px_r : px_l;
                    if (px < clx0 || px >= clx1 || y + i < cly0 || y + i >= cly1) continue;
                    uint32_t *d = gx + (size_t)(y + i) * W + px;
                    *d = mix(*d, col, al);
                }
            }
        }
    }
}

static void fill_circle(int cx, int cy, int r, uint32_t c)
{
    for (int y = -r; y <= r; y++) {
        int dx = isqrt_i(r * r - y * y);
        fill(cx - dx, cy + y, 2 * dx + 1, 1, c);
    }
}

/* glyph lookup: code point -> index in the font tables (the last glyph is the fallback box) */
static int glyph_of(unsigned cp)
{
    if (cp >= 32 && cp <= 126)
        return (int)cp - 32;
    int lo = 0, hi = FAA_N - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (faa_cp[mid] == cp)
            return mid;
        if (faa_cp[mid] < cp) lo = mid + 1; else hi = mid - 1;
    }
    return FAA_N;
}

/* next character of a UTF-8 string (bytes that are not valid UTF-8 come out as the fallback box) */
static unsigned utf8_next(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    unsigned c = *p++;
    if (c < 0x80) { *pp = p; return c; }
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (n == 0 || c >= 0xF8) { *pp = p; return 0xFFFFF; }
    unsigned cp = c & (0x3F >> n);
    for (int i = 0; i < n; i++) {
        if ((*p & 0xC0) != 0x80) { *pp = p; return 0xFFFFF; }
        cp = cp << 6 | (*p++ & 0x3F);
    }
    *pp = p;
    return cp;
}

/* one glyph: alpha masks are blended with the text color (smooth edges) */
static void draw_glyph(int x, int y, int gi, uint32_t c, int sc)
{
    int cw = 8 * sc, chh = 16 * sc;
    if (x >= clx1 || y >= cly1 || x + cw <= clx0 || y + chh <= cly0)
        return;
    int mk = sc == 1 ? 1 : sc == 2 ? 2 : sc == 4 ? 4 : sc == 3 ? 4 : sc > 4 ? 4 : 2;
    const unsigned char *g;
    if (mk == 4 && gi < FAA_ASCII) g = faa4[gi];
    else if (mk == 4 && gi == FAA_N) g = faa4[FAA_ASCII];
    else { if (mk == 4) mk = 2; g = mk == 1 ? faa1[gi] : faa2[gi]; }
    int mw = 8 * mk, mh = 16 * mk;
    int x0 = imax(x, clx0), x1 = imin(x + cw, clx1), y0 = imax(y, cly0), y1 = imin(y + chh, cly1);
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *p = gx + (size_t)yy * W;
        if (mk == sc) {
            const unsigned char *row = g + (size_t)(yy - y) * mw;
            for (int xx = x0; xx < x1; xx++) {
                unsigned a = row[xx - x];
                if (a)
                    p[xx] = a > 250 ? c : mix(p[xx], c, (int)(a + (a >> 7)));
            }
        } else {
            /* other scales: bilinear from the nearest master size */
            long fy = ((long)(2 * (yy - y) + 1) * mh * 128) / chh - 128;
            int sy0 = (int)(fy >> 8), ay = (int)(fy & 255), sy1 = sy0 + 1;
            sy0 = clampi(sy0, 0, mh - 1); sy1 = clampi(sy1, 0, mh - 1);
            const unsigned char *r0 = g + (size_t)sy0 * mw, *r1 = g + (size_t)sy1 * mw;
            for (int xx = x0; xx < x1; xx++) {
                long fx = ((long)(2 * (xx - x) + 1) * mw * 128) / cw - 128;
                int sx0 = (int)(fx >> 8), ax = (int)(fx & 255), sx1 = sx0 + 1;
                sx0 = clampi(sx0, 0, mw - 1); sx1 = clampi(sx1, 0, mw - 1);
                int top = r0[sx0] * (256 - ax) + r0[sx1] * ax, bot = r1[sx0] * (256 - ax) + r1[sx1] * ax;
                unsigned a = (unsigned)((top * (256 - ay) + bot * ay) >> 16);
                if (a)
                    p[xx] = a > 250 ? c : mix(p[xx], c, (int)(a + (a >> 7)));
            }
        }
    }
}

static void draw_char(int x, int y, unsigned char ch, uint32_t c, int sc) { draw_glyph(x, y, glyph_of(ch), c, sc); }

#ifdef RGUI_TEST
static void tc_text(int x, int y, const char *s, int sc)
{
    int n = (int)strlen(s), a = 0, b = n;
    while (a < b && s[a] == ' ') a++;
    while (b > a && s[b - 1] == ' ') b--;
    if (a >= b)
        return;
    struct tcbox t;
    t.x0 = x + a * 8 * sc; t.x1 = x + b * 8 * sc; t.y0 = y; t.y1 = y + 16 * sc;
    snprintf(t.s, sizeof t.s, "%.*s", b - a < 39 ? b - a : 39, s + a);
    if (t.x1 <= clx0 || t.x0 >= clx1 || t.y1 <= cly0 || t.y0 >= cly1)
        return;   /* not visible at all */
    if (t.x0 < clx0 || t.x1 > clx1)
        tc_report("cut off sideways", t.s, NULL);
    struct tcbox v = t;
    v.x0 = imax(v.x0, clx0); v.x1 = imin(v.x1, clx1); v.y0 = imax(v.y0, cly0); v.y1 = imin(v.y1, cly1);
    for (int i = 0; i < ntcb; i++)
        if (tcb[i].x0 < v.x1 && tcb[i].x1 > v.x0 && tcb[i].y0 < v.y1 && tcb[i].y1 > v.y0)
            tc_report("OVERLAP", tcb[i].s, t.s);
    if (ntcb < 8000)
        tcb[ntcb++] = v;
}
#endif

static int text_sc(int x, int y, const char *s, uint32_t c, int sc)
{
#ifdef RGUI_TEST
    if (tc_on)
        tc_text(x, y, s, sc);
#endif
    if (y >= cly1 || y + 16 * sc <= cly0)
        return x + (int)strlen(s) * 8 * sc;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned cp = utf8_next(&p);
        if (x < clx1 && x + 8 * sc > clx0)
            draw_glyph(x, y, glyph_of(cp), c, sc);
        x += 8 * sc;
    }
    return x;
}
static int text(int x, int y, const char *s, uint32_t c) { return text_sc(x, y, s, c, S); }

/* like text_sc() but if s is wider than maxw pixels only its end is shown, after a "~" (for text being typed) */
static int text_tail(int x, int y, int maxw, const char *s, uint32_t c, int sc)
{
    int room = maxw / (8 * sc), n = (int)strlen(s);
    if (room < 2)
        return x;
    if (n <= room)
        return text_sc(x, y, s, c, sc);
    char buf[512];
    int keep = imin(room - 1, (int)sizeof buf - 2);
    buf[0] = '~';
    memcpy(buf + 1, s + n - keep, (size_t)keep);
    buf[keep + 1] = 0;
    return text_sc(x, y, buf, c, sc);
}

/* like text() but never wider than maxw pixels: a too long string ends in "~" */
static int text_fit(int x, int y, int maxw, const char *s, uint32_t c)
{
    int room = maxw / (8 * S);
    int n = (int)strlen(s);
    if (room < 1)
        return x;
    if (n <= room)
        return text(x, y, s, c);
    char buf[512];
    if (room >= (int)sizeof buf)
        room = (int)sizeof buf - 1;
    memcpy(buf, s, (size_t)room - 1);
    buf[room - 1] = '~';
    buf[room] = 0;
    return text(x, y, buf, c);
}

/* ------------------------------------------------------------------ hot regions (clickable) */
enum { HOT_WINBODY, HOT_TITLE, HOT_CLOSE, HOT_MAX, HOT_TASKBTN, HOT_START, HOT_MENUITEM, HOT_ICON, HOT_APP };
#define HF_NOHOVER 1
struct hot { int x, y, w, h, id, arg, flags; const char *tip; };
#define MAXHOTS 2048
static struct hot hots[MAXHOTS];
static int nhots, hots_on = 1;
static struct hot hov;   // hot region under the mouse (id -1 = none), used for hover highlights
static int cur_app;      // app whose window is being drawn
static void tip_hide(void);
static void draw_tip(void);
static void app_tile(int a, int *ic, uint32_t *c1, uint32_t *c2);
static void draw_icon(int a, int x, int y, int sz);
static int app_banner(int a, int cx, int cy, int cw, const char *title, const char *sub);

static const char *next_tip;   /* tooltip text for the next hot region that is added (set by the button helpers) */
static void add_hot(int x, int y, int w, int h, int id, int arg, int flags)
{
    if (hots_on && nhots < MAXHOTS)
        hots[nhots++] = (struct hot){x, y, w, h, id, arg, flags, next_tip};
    next_tip = NULL;
}
static int hit(int x, int y, struct hot *out)
{
    for (int i = nhots - 1; i >= 0; i--)
        if (x >= hots[i].x && x < hots[i].x + hots[i].w && y >= hots[i].y && y < hots[i].y + hots[i].h) {
            *out = hots[i];
            return 1;
        }
    return 0;
}
static int is_hover(int x, int y, int w, int h)
{
    return hov.id >= 0 && hov.x == x && hov.y == y && hov.w == w && hov.h == h;
}

/* helpers for apps: hot regions that report back as app_click(sub, ...) */
static void ahot(int x, int y, int w, int h, int sub) { add_hot(x, y, w, h, HOT_APP, (cur_app << 16) | sub, 0); }
static void ahot_nh(int x, int y, int w, int h, int sub) { add_hot(x, y, w, h, HOT_APP, (cur_app << 16) | sub, HF_NOHOVER); }

static void abutton(int x, int y, int w, const char *label, int sub, int enabled)
{
    int hv = enabled && is_hover(x, y, w, BTNH);
    fill_round(x, y, w, BTNH, 3 * S, !enabled ? C_BTN_DIS : hv ? RGB(96, 106, 138) : RGB(70, 77, 100), !enabled ? C_BTN_DIS : hv ? C_BTN_HOV : C_BTN);
    int tw = (int)strlen(label) * CW;
#ifdef RGUI_TEST
    if (tc_on && tw > w - 2 * S)
        tc_report("label wider than its button", label, NULL);
#endif
    text(x + (w - tw) / 2, y + (BTNH - CH) / 2, label, enabled ? C_TEXT : C_DIM);
    if (enabled)
        ahot(x, y, w, BTNH, sub);
}

/* ------------------------------------------------------------------ icons and icon toolbars */
/* Draws icon ic (a 64x64 alpha mask) into a size x size square, area-averaged so it stays smooth at any size. */
static void icon_blit(int x, int y, int size, int ic, uint32_t col)
{
    if (ic < 0 || ic >= IC_COUNT || size < 4)
        return;
    if (x >= clx1 || y >= cly1 || x + size <= clx0 || y + size <= cly0)
        return;
    const unsigned char *m = icon_data[ic];
    int x0 = imax(x, clx0), x1 = imin(x + size, clx1), y0 = imax(y, cly0), y1 = imin(y + size, cly1);
    for (int yy = y0; yy < y1; yy++) {
        int sy0 = (yy - y) * 64 / size, sy1 = imax(sy0 + 1, (yy - y + 1) * 64 / size);
        uint32_t *p = gx + (size_t)yy * W;
        for (int xx = x0; xx < x1; xx++) {
            int sx0 = (xx - x) * 64 / size, sx1 = imax(sx0 + 1, (xx - x + 1) * 64 / size);
            unsigned sum = 0;
            for (int sy = sy0; sy < sy1; sy++)
                for (int sx = sx0; sx < sx1; sx++)
                    sum += m[sy * 64 + sx];
            unsigned a = sum / (unsigned)((sx1 - sx0) * (sy1 - sy0));
            if (a)
                p[xx] = a > 250 ? col : mix(p[xx], col, (int)(a + (a >> 7)));
        }
    }
}

/* a small square button with an icon; hovering it for a moment shows `tip`. on = drawn as switched on. */
static void ibutton(int x, int y, int ic, const char *tip, int sub, int enabled, int on)
{
    int w = BTNH;
    int hv = enabled && is_hover(x, y, w, BTNH);
    uint32_t top = !enabled ? C_BTN_DIS : on ? C_BTN_HI : hv ? RGB(96, 106, 138) : RGB(70, 77, 100);
    uint32_t bot = !enabled ? C_BTN_DIS : on ? C_TITLE_ON : hv ? C_BTN_HOV : C_BTN;
    fill_round(x, y, w, BTNH, 3 * S, top, bot);
    int isz = BTNH - 8 * S;
    icon_blit(x + (w - isz) / 2, y + (BTNH - isz) / 2, isz, ic, enabled ? C_TEXT : RGB(100, 106, 126));
    if (enabled) {
        next_tip = tip;
        ahot(x, y, w, BTNH, sub);
    }
}

static int tbx, tby;   /* the toolbar being laid out: the next icon goes here */
static void tb_begin(int x, int y) { tbx = x; tby = y; }
static void tb_icon(int ic, const char *tip, int sub, int enabled, int on)
{
    ibutton(tbx, tby, ic, tip, sub, enabled, on);
    tbx += BTNH + 3 * S;
}
static void tb_sep(void)
{
    fill(tbx + 2 * S, tby + 3 * S, S, BTNH - 6 * S, RGB(64, 72, 100));
    tbx += 7 * S;
}

static void fill_vgrad(int x, int y, int w, int h, uint32_t top, uint32_t bot)
{
    for (int i = 0; i < h; i++)
        fill(x, y + i, w, 1, lerp(top, bot, i, h > 1 ? h - 1 : 1));
}

/* the strip of buttons at the top of an app window */
static void toolbar_bg(int x, int y, int w, int h)
{
    fill_vgrad(x, y, w, h - S, RGB(54, 60, 80), RGB(40, 44, 60));
    fill(x, y + h - S, w, S, RGB(26, 29, 40));
}

/* ------------------------------------------------------------------ keyboard */
static char kmap[2][256];
static unsigned char keystate[KEY_MAX + 1];

static void init_keymap(void)
{
    static const struct { int code; const char *lo, *hi; } rows[] = {
        {2, "1234567890-=", "!@#$%^&*()_+"},
        {16, "qwertyuiop[]", "QWERTYUIOP{}"},
        {30, "asdfghjkl;'`", "ASDFGHJKL:\"~"},
        {44, "zxcvbnm,./", "ZXCVBNM<>?"},
    };
    for (unsigned r = 0; r < sizeof rows / sizeof rows[0]; r++)
        for (int i = 0; rows[r].lo[i]; i++) {
            kmap[0][rows[r].code + i] = rows[r].lo[i];
            kmap[1][rows[r].code + i] = rows[r].hi[i];
        }
    kmap[0][43] = '\\';
    kmap[1][43] = '|';
    kmap[0][57] = kmap[1][57] = ' ';
}

static int shift_down(void) { return keystate[KEY_LEFTSHIFT] || keystate[KEY_RIGHTSHIFT]; }
static int ctrl_down(void) { return keystate[KEY_LEFTCTRL] || keystate[KEY_RIGHTCTRL]; }
static int alt_down(void) { return keystate[KEY_LEFTALT] || keystate[KEY_RIGHTALT]; }
static int caps;

static char key_char(int code)
{
    if (code < 0 || code > 255)
        return 0;
    char lo = kmap[0][code];
    if (!lo)
        return 0;
    int up = shift_down();
    if (lo >= 'a' && lo <= 'z')
        up ^= caps;
    return kmap[up ? 1 : 0][code];
}

/* ------------------------------------------------------------------ apps and windows */
enum { APP_NOTES, APP_CODE, APP_FILES, APP_NET, APP_BROWSER, APP_PAINT, APP_CALC, APP_MINES, APP_SNAKE, APP_CLOCK, APP_SETTINGS, APP_INFO, APP_ABOUT, NAPPS };

struct app {
    const char *name;    // short name on the taskbar and under the desktop icon
    const char *title;   // window title and start menu label
    int gw, gh;          // default window size (at scale 1)
    void (*draw)(int cx, int cy, int cw, int ch, int focused);
    void (*click)(int sub, int x, int y, int btn);   // btn 1 = left, 3 = right
    int (*key)(int code);
    void (*wheel)(int dir);                           // +1 = scroll down
    void (*tick)(long now);
    void (*on_open)(void);
    void (*on_close)(void);
    void (*get_title)(char *out, size_t n);
    int tickms;          // call tick() this often while the window is open (0 = never)
    void (*drag)(int x, int y);   // pointer moved while the left button is held after a click inside this app
    void (*release)(void);        // that button was released
};
static struct app apps[NAPPS];
static long next_tick[NAPPS];

struct win {
    int open, x, y, w, h;
    int max, sx, sy, sw, sh;   // maximized, and where to go back to
    int anim;                  // 0 none, 1 opening, 2 closing
    long t0;
    char title[420];
};
static struct win wins[NAPPS];
static int zorder[NAPPS], nz;
static int menu_open, menu_sel, menu_prog;   // menu_prog 0..1000 = how far the menu has slid up
static int drag_win = -1, drag_dx, drag_dy, drag_app = -1;
static int cur_x, cur_y, pointer_visible;
static long intro_t0;
static int intro_alpha = 256;

#define OPEN_MS 170
#define CLOSE_MS 120
#define MENU_MS 150
#define INTRO_MS 500

static int top_win(void)
{
    for (int i = nz - 1; i >= 0; i--)
        if (wins[zorder[i]].anim != 2)
            return zorder[i];
    return -1;
}

static void damage_win(int a)
{
    struct win *w = &wins[a];
    damage(w->x - 2 * S, w->y - 2 * S, w->w + 8 * S, w->h + 8 * S);
}

static void content_rect(int a, int *x, int *y, int *w, int *h)
{
    struct win *p = &wins[a];
    *x = p->x + BD;
    *y = p->y + BD + TH;
    *w = p->w - 2 * BD;
    *h = p->h - 2 * BD - TH;
}
static void damage_content(int a)
{
    int x, y, w, h;
    content_rect(a, &x, &y, &w, &h);
    damage(x, y, w, h);
}

static void raise_win(int a)
{
    int i;
    for (i = 0; i < nz; i++)
        if (zorder[i] == a)
            break;
    if (i == nz || i == nz - 1)
        return;
    for (; i < nz - 1; i++)
        zorder[i] = zorder[i + 1];
    zorder[nz - 1] = a;
    // the title colors of the old and new top window change
    damage(0, H - TB, W, TB);
    damage_win(a);
    for (int k = nz - 2; k >= 0; k--)
        if (wins[zorder[k]].anim != 2) {
            damage_win(zorder[k]);
            break;
        }
    blink = 1;
}

/* ------------------------------------------------------------------ file descriptors apps want polled */
#define MAX_EXT 32
static struct { int fd; void (*cb)(int); } ext[MAX_EXT];

static void ext_add(int fd, void (*cb)(int)) __attribute__((unused));
static void ext_add(int fd, void (*cb)(int))
{
    for (int i = 0; i < MAX_EXT; i++)
        if (!ext[i].fd) {
            ext[i].fd = fd;
            ext[i].cb = cb;
            return;
        }
}
static void ext_del(int fd) __attribute__((unused));
static void ext_del(int fd)
{
    for (int i = 0; i < MAX_EXT; i++)
        if (ext[i].fd == fd)
            ext[i].fd = 0;
}

/* ------------------------------------------------------------------ shared helpers for the apps */
static void open_window(int a);
static void close_window(int a);
static void files_refresh(void);

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void human_size(long b, char *out, size_t n)
{
    if (b < 1024)
        snprintf(out, n, "%ld B", b);
    else if (b < 1024 * 1024)
        snprintf(out, n, "%ld.%ld KB", b / 1024, (b % 1024) * 10 / 1024);
    else
        snprintf(out, n, "%ld.%ld MB", b / 1048576, (b % 1048576) * 10 / 1048576);
}

static int ends_with(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

/* The built-in font is ASCII only. This maps UTF-8 text to the nearest ASCII: accented letters lose
   their accents (Polish "zażółć" -> "zazolc"), typographic quotes and dashes become plain ones. */
static void utf8_ascii(const char *in, char *out, size_t on)
{
    static const char l1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";   /* U+00C0..U+00FF */
    static const char la[] = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";   /* U+0100..U+017F */
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && o + 4 < on) {
        unsigned cp = *p;
        int n = 1;
        if (cp >= 0xF0 && p[1] && p[2] && p[3]) { cp = ((cp & 7u) << 18) | ((p[1] & 63u) << 12) | ((p[2] & 63u) << 6) | (p[3] & 63u); n = 4; }
        else if (cp >= 0xE0 && p[1] && p[2]) { cp = ((cp & 15u) << 12) | ((p[1] & 63u) << 6) | (p[2] & 63u); n = 3; }
        else if (cp >= 0xC0 && p[1]) { cp = ((cp & 31u) << 6) | (p[1] & 63u); n = 2; }
        p += n;
        const char *rep = NULL;
        char one[2] = {0, 0};
        if (cp < 0x80) { one[0] = (char)cp; rep = one; }
        else if (cp == 0xC6) rep = "AE";
        else if (cp == 0xE6) rep = "ae";
        else if (cp == 0xDF) rep = "ss";
        else if (cp == 0x152) rep = "OE";
        else if (cp == 0x153) rep = "oe";
        else if (cp >= 0xC0 && cp <= 0xFF) { one[0] = l1[cp - 0xC0]; rep = one; }
        else if (cp >= 0x100 && cp <= 0x17F) { one[0] = la[cp - 0x100]; rep = one; }
        else if (cp == 0xA0 || cp == 0x2009 || cp == 0x200A || cp == 0x202F || cp == 0x2002 || cp == 0x2003) rep = " ";
        else if (cp == 0x2018 || cp == 0x2019 || cp == 0x201A || cp == 0x2032) rep = "'";
        else if (cp == 0x201C || cp == 0x201D || cp == 0x201E || cp == 0x2033) rep = "\"";
        else if (cp == 0x2010 || cp == 0x2011 || cp == 0x2012 || cp == 0x2013 || cp == 0x2014 || cp == 0x2212) rep = "-";
        else if (cp == 0x2026) rep = "...";
        else if (cp == 0x2022 || cp == 0x25CF || cp == 0xB7 || cp == 0x2219) rep = "*";
        else if (cp == 0x20AC) rep = "EUR";
        else if (cp == 0xA9) rep = "(c)";
        else if (cp == 0xAB) rep = "<<";
        else if (cp == 0xBB) rep = ">>";
        else if (cp == 0xB0) rep = "o";
        else if (cp == 0x2192) rep = "->";
        else if (cp == 0x2190) rep = "<-";
        else if (cp == 0x200B || cp == 0xFEFF || cp == 0xAD) rep = "";
        else rep = "?";
        for (; *rep && o + 1 < on; rep++)
            out[o++] = *rep;
    }
    out[o] = 0;
}

/* Safety rule: nothing outside the home folder can be changed or deleted from the desktop.
   Paths are resolved with realpath(), so symlinks and ".." cannot be used to escape. */
static int under_home(const char *real)
{
    char hr[PATH_MAX];
    if (!realpath(home, hr))
        return 0;
    size_t n = strlen(hr);
    if (strncmp(real, hr, n) != 0)
        return 0;
    return real[n] == 0 || real[n] == '/' || n == 1;
}

/* true if the folder `dir` is the home folder or inside it */
static int dir_modifiable(const char *dir)
{
    char rp[PATH_MAX];
    return realpath(dir, rp) && under_home(rp);
}

/* true if the entry `path` lives in a folder inside home (so it may be created, changed, deleted) */
static int path_modifiable(const char *path)
{
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", path);
    char *sl = strrchr(parent, '/');
    if (!sl)
        return dir_modifiable(".");
    if (sl == parent)
        sl[1] = 0;
    else
        *sl = 0;
    return dir_modifiable(parent);
}

/* ------------------------------------------------------------------ the apps */
#include "gui_editor.h"    /* text editor + Notes */
#include "gui_code.h"      /* Code (Python) */
#include "gui_tools.h"     /* Calculator, Minesweeper, Snake */
#include "gui_net.h"       /* Network (Wi-Fi) */
#include "gui_browser.h"   /* Web browser */
#include "gui_paint.h"     /* Paint */

/* ------------------------------------------------------------------ Files
   Browses the whole filesystem. Reading is allowed everywhere; deleting, editing and creating files is
   allowed only inside the home folder (see under_home). New folders may be made anywhere. */
struct fent { char name[256]; long size; int dir, special; };
static struct fent *flist;
static int nfiles, fcap, fsel, fscroll, fdel_armed = -1, fhidden, frows = 10;
static char fcwd[PATH_MAX];
static char fmsg[200];
static int fprompt, fpfresh;        /* fprompt: 0 none, 1 new folder, 2 new file, 3 new .py file; fpfresh: first key replaces the suggested name */
static char fpbuf[120];
static int fplen;
static long last_click_ms;
static int last_click_idx = -1;
enum { FS_OPEN = 1, FS_NEW, FS_NEWPY, FS_DEL, FS_REFRESH, FS_UP, FS_HOME, FS_ROOT, FS_HIDDEN, FS_NEWDIR, FS_RENAME, FS_FILE = 100 };
enum { FP_NONE, FP_DIR, FP_FILE, FP_PY, FP_RENAME };

static int cmp_fent(const void *a, const void *b)
{
    const struct fent *x = a, *y = b;
    if (x->dir != y->dir)
        return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

static void fmsg_set(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fmsg_set(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(fmsg, sizeof fmsg, fmt, ap);
    va_end(ap);
}

static int files_here_modifiable(void) { return dir_modifiable(fcwd); }

static void files_refresh(void)
{
    if (!fcwd[0]) {
        char hr[PATH_MAX];
        snprintf(fcwd, sizeof fcwd, "%s", realpath(home, hr) ? hr : home);
    }
    DIR *d = opendir(fcwd);
    if (!d) {
        fmsg_set("Cannot open %s: %s", fcwd, strerror(errno));
        char hr[PATH_MAX];
        snprintf(fcwd, sizeof fcwd, "%s", realpath(home, hr) ? hr : home);
        d = opendir(fcwd);
    }
    nfiles = 0;
    if (strcmp(fcwd, "/") != 0) {
        if (!flist && !(flist = malloc(sizeof *flist * (fcap = 256))))
            return;
        snprintf(flist[0].name, sizeof flist[0].name, "..");
        flist[0].size = 0; flist[0].dir = 1; flist[0].special = 0;
        nfiles = 1;
    }
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && nfiles < 5000) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            if (e->d_name[0] == '.' && !fhidden)
                continue;
            if (nfiles >= fcap) {
                struct fent *n = realloc(flist, sizeof *flist * (size_t)(fcap * 2));
                if (!n)
                    break;
                flist = n;
                fcap *= 2;
            }
            char p[PATH_MAX + 300];
            struct stat st;
            snprintf(p, sizeof p, "%s%s%s", fcwd, strcmp(fcwd, "/") ? "/" : "", e->d_name);
            struct fent *f = &flist[nfiles];
            snprintf(f->name, sizeof f->name, "%s", e->d_name);
            f->size = 0; f->dir = 0; f->special = 0;
            if (stat(p, &st) == 0) {
                f->dir = S_ISDIR(st.st_mode);
                f->special = !S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode);
                f->size = (long)st.st_size;
            }
            nfiles++;
        }
        closedir(d);
    }
    if (nfiles > 1 && flist[0].name[0] == '.' && flist[0].name[1] == '.' && !flist[0].name[2])
        qsort(flist + 1, (size_t)(nfiles - 1), sizeof flist[0], cmp_fent);
    else if (nfiles)
        qsort(flist, (size_t)nfiles, sizeof flist[0], cmp_fent);
    fsel = clampi(fsel, 0, nfiles ? nfiles - 1 : 0);
    fscroll = clampi(fscroll, 0, nfiles ? nfiles - 1 : 0);
    fdel_armed = -1;
    damage_win(APP_FILES);
}

static void files_cd(const char *path)
{
    char rp[PATH_MAX];
    if (!realpath(path, rp)) {
        fmsg_set("Cannot open %s: %s", path, strerror(errno));
        damage_win(APP_FILES);
        return;
    }
    DIR *d = opendir(rp);
    if (!d) {
        fmsg_set("Cannot open %s: %s", rp, strerror(errno));
        damage_win(APP_FILES);
        return;
    }
    closedir(d);
    snprintf(fcwd, sizeof fcwd, "%s", rp);
    fsel = fscroll = 0;
    fmsg[0] = 0;
    files_refresh();
}

static void files_up(void)
{
    if (!strcmp(fcwd, "/"))
        return;
    char par[PATH_MAX], old[256];
    snprintf(par, sizeof par, "%s", fcwd);
    char *sl = strrchr(par, '/');
    snprintf(old, sizeof old, "%s", sl + 1);
    if (sl == par)
        sl[1] = 0;
    else
        *sl = 0;
    files_cd(par);
    for (int i = 0; i < nfiles; i++)      /* select the folder we just left */
        if (!strcmp(flist[i].name, old)) { fsel = i; break; }
}

static void entry_path(int i, char *out, size_t n)
{
    snprintf(out, n, "%s%s%s", fcwd, strcmp(fcwd, "/") ? "/" : "", flist[i].name);
}

static void files_open_selected(void)
{
    if (fsel < 0 || fsel >= nfiles)
        return;
    struct fent *f = &flist[fsel];
    if (f->dir) {
        if (!strcmp(f->name, "..")) {
            files_up();
        } else {
            char p[PATH_MAX + 300];
            entry_path(fsel, p, sizeof p);
            files_cd(p);
        }
        return;
    }
    if (f->special) {
        fmsg_set("%s is a device or special file and cannot be opened", f->name);
        damage_win(APP_FILES);
        return;
    }
    char p[PATH_MAX + 300];
    entry_path(fsel, p, sizeof p);
    fmsg[0] = 0;
    if (ends_with(p, ".py"))
        code_open_file(p);
    else if (ends_with(p, ".bmp") || ends_with(p, ".BMP"))
        paint_open_from_files(p);
    else
        notes_open_file(p);
}

static int name_ok(const char *n)
{
    return n[0] && strcmp(n, ".") && strcmp(n, "..") && !strchr(n, '/') && strlen(n) < 200;
}

static void files_prompt_start(int kind)
{
    if ((kind == FP_FILE || kind == FP_PY) && !files_here_modifiable()) {
        fmsg_set("New files can only be made in your home folder. (Use Home, or make a folder first.)");
        damage_win(APP_FILES);
        return;
    }
    char name[64], p[PATH_MAX + 300];
    struct stat st;
    for (int n = 1; n < 1000; n++) {
        if (kind == FP_DIR) snprintf(name, sizeof name, "folder-%d", n);
        else if (kind == FP_PY) snprintf(name, sizeof name, "script-%d.py", n);
        else snprintf(name, sizeof name, "note-%d.txt", n);
        snprintf(p, sizeof p, "%s%s%s", fcwd, strcmp(fcwd, "/") ? "/" : "", name);
        if (lstat(p, &st) != 0)
            break;
    }
    snprintf(fpbuf, sizeof fpbuf, "%s", name);
    fplen = (int)strlen(fpbuf);
    fprompt = kind;
    fpfresh = 1;
    fmsg[0] = 0;
    damage_win(APP_FILES);
}

static void files_rename_start(void)
{
    if (fsel < 0 || fsel >= nfiles || !strcmp(flist[fsel].name, ".."))
        return;
    char p[PATH_MAX + 300];
    entry_path(fsel, p, sizeof p);
    if (!path_modifiable(p)) {
        fmsg_set("Protected: only things inside your home folder can be renamed.");
        damage_win(APP_FILES);
        return;
    }
    snprintf(fpbuf, sizeof fpbuf, "%.100s", flist[fsel].name);
    fplen = (int)strlen(fpbuf);
    fprompt = FP_RENAME;
    fpfresh = 0;
    fdel_armed = -1;
    fmsg[0] = 0;
    damage_win(APP_FILES);
}

/* an open editor keeps working on the file after it was renamed (or its folder was) */
static void retarget_path(char *path, size_t n, const char *from, const char *to)
{
    size_t fl = strlen(from);
    if (!strncmp(path, from, fl) && (path[fl] == 0 || path[fl] == '/')) {
        char tmp[PATH_MAX + 300];
        snprintf(tmp, sizeof tmp, "%s%s", to, path + fl);
        snprintf(path, n, "%s", tmp);
    }
}

static void files_rename_done(void)
{
    char name[128];
    snprintf(name, sizeof name, "%s", fpbuf);
    damage_win(APP_FILES);
    if (fsel < 0 || fsel >= nfiles)
        return;
    if (!name_ok(name)) {
        fmsg_set("That name is not allowed (no slashes, not empty).");
        return;
    }
    if (!strcmp(name, flist[fsel].name))
        return;
    char from[PATH_MAX + 300], to[PATH_MAX + 300];
    entry_path(fsel, from, sizeof from);
    snprintf(to, sizeof to, "%s%s%s", fcwd, strcmp(fcwd, "/") ? "/" : "", name);
    struct stat st;
    if (!path_modifiable(from) || !path_modifiable(to)) {
        fmsg_set("Protected: only things inside your home folder can be renamed.");
        return;
    }
    if (lstat(to, &st) == 0) {
        fmsg_set("%s already exists.", name);
        return;
    }
    if (rename(from, to) != 0) {
        fmsg_set("Cannot rename: %s", strerror(errno));
        return;
    }
    retarget_path(note_ed.path, sizeof note_ed.path, from, to);
    retarget_path(code_ed.path, sizeof code_ed.path, from, to);
    fmsg_set("Renamed to %s", name);
    files_refresh();
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(flist[i].name, name)) { fsel = i; break; }
}

static void files_prompt_done(void)
{
    int kind = fprompt;
    if (kind == FP_RENAME) {
        fprompt = FP_NONE;
        files_rename_done();
        return;
    }
    fprompt = FP_NONE;
    char name[128];
    snprintf(name, sizeof name, "%s", fpbuf);
    damage_win(APP_FILES);
    if (!name_ok(name)) {
        fmsg_set("That name is not allowed (no slashes, not empty).");
        return;
    }
    if (kind == FP_PY && !ends_with(name, ".py"))
        strncat(name, ".py", sizeof name - strlen(name) - 1);
    char p[PATH_MAX + 300];
    snprintf(p, sizeof p, "%s%s%s", fcwd, strcmp(fcwd, "/") ? "/" : "", name);
    struct stat st;
    if (lstat(p, &st) == 0) {
        fmsg_set("%s already exists.", name);
        return;
    }
    if (kind == FP_DIR) {
        if (mkdir(p, 0755) != 0)
            fmsg_set("Cannot make the folder: %s", strerror(errno));
        else
            fmsg_set("Made folder %s", name);
        files_refresh();
        for (int i = 0; i < nfiles; i++)
            if (!strcmp(flist[i].name, name)) { fsel = i; break; }
    } else if (kind == FP_PY) {
        code_new_file(p);
        files_refresh();
    } else {
        notes_open_file(p);
        snprintf(note_ed.status, sizeof note_ed.status, "New note (Ctrl+S to save)");
    }
}

static int rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)sb; (void)flag; (void)f;
    return remove(p);
}

/* Deletes the selected entry. Only ever inside the home folder: both the folder we are looking at
   and (for folders) the target itself are resolved with realpath() first. */
static void files_delete(void)
{
    if (fsel < 0 || fsel >= nfiles || !strcmp(flist[fsel].name, ".."))
        return;
    char p[PATH_MAX + 300];
    entry_path(fsel, p, sizeof p);
    if (!path_modifiable(p)) {
        fmsg_set("Protected: only things inside your home folder can be deleted.");
        fdel_armed = -1;
        damage_win(APP_FILES);
        return;
    }
    if (fdel_armed != fsel) {
        fdel_armed = fsel;
        fmsg_set(flist[fsel].dir ? "Click Sure? again: this deletes the folder and EVERYTHING in it." : "Click Sure? again to delete %s.", flist[fsel].name);
        damage_win(APP_FILES);
        return;
    }
    struct stat st;
    if (lstat(p, &st) != 0) {
        fmsg_set("Cannot delete: %s", strerror(errno));
    } else if (S_ISDIR(st.st_mode)) {
        char rp[PATH_MAX], hr[PATH_MAX];
        if (!realpath(p, rp) || !realpath(home, hr) || !under_home(rp) || !strcmp(rp, hr)) {
            fmsg_set("Protected: that folder cannot be deleted.");
        } else if (nftw(rp, rm_cb, 32, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) != 0) {
            fmsg_set("Could not delete everything: %s", strerror(errno));
        } else {
            fmsg_set("Deleted folder %s", flist[fsel].name);
        }
    } else if (unlink(p) != 0) {      /* a symlink is removed itself, never what it points to */
        fmsg_set("Cannot delete: %s", strerror(errno));
    } else {
        fmsg_set("Deleted %s", flist[fsel].name);
    }
    int keep = fsel;
    files_refresh();
    fsel = clampi(keep, 0, nfiles ? nfiles - 1 : 0);
}

static int files_key(int code)
{
    if (fprompt) {
        if (code == KEY_ENTER || code == KEY_KPENTER) files_prompt_done();
        else if (code == KEY_ESC) { fprompt = FP_NONE; damage_win(APP_FILES); }
        else if (code == KEY_BACKSPACE) { fpfresh = 0; if (fplen > 0) fpbuf[--fplen] = 0; damage_win(APP_FILES); }
        else if (!ctrl_down() && !alt_down()) {
            char c = key_char(code);
            if (!c)
                return 0;
            if (fpfresh) { fplen = 0; fpbuf[0] = 0; fpfresh = 0; }
            if (fplen < (int)sizeof fpbuf - 2) { fpbuf[fplen++] = c; fpbuf[fplen] = 0; }
            damage_win(APP_FILES);
        } else
            return 0;
        return 1;
    }
    switch (code) {
    case KEY_UP: if (fsel > 0) fsel--; fdel_armed = -1; break;
    case KEY_DOWN: if (fsel < nfiles - 1) fsel++; fdel_armed = -1; break;
    case KEY_PAGEUP: fsel = imax(0, fsel - frows); fdel_armed = -1; break;
    case KEY_PAGEDOWN: fsel = imin(nfiles - 1, fsel + frows); fdel_armed = -1; break;
    case KEY_HOME: fsel = 0; fdel_armed = -1; break;
    case KEY_END: fsel = imax(0, nfiles - 1); fdel_armed = -1; break;
    case KEY_ENTER: case KEY_KPENTER: files_open_selected(); break;
    case KEY_BACKSPACE: files_up(); break;
    case KEY_LEFT: if (alt_down()) files_up(); else return 0; break;
    case KEY_DELETE: files_delete(); break;
    case KEY_F2: files_rename_start(); break;
    case KEY_F5: files_refresh(); break;
    default: return 0;
    }
    damage_win(APP_FILES);
    return 1;
}

static void files_wheel(int dir)
{
    fscroll = clampi(fscroll + dir * 3, 0, nfiles > 0 ? nfiles - 1 : 0);
    damage_win(APP_FILES);
}

static void files_click(int sub, int x, int y, int btn)
{
    (void)x; (void)y;
    if (btn != 1)
        return;
    if (sub >= FS_FILE) {
        long t = now_ms();
        int i = sub - FS_FILE;
        fsel = i;
        fdel_armed = -1;
        if (last_click_idx == i && t - last_click_ms < 450) {
            files_open_selected();
            last_click_idx = -1;
        } else {
            last_click_idx = i;
            last_click_ms = t;
        }
        damage_win(APP_FILES);
        return;
    }
    fprompt = FP_NONE;
    switch (sub) {
    case FS_OPEN: files_open_selected(); break;
    case FS_NEW: files_prompt_start(FP_FILE); break;
    case FS_NEWPY: files_prompt_start(FP_PY); break;
    case FS_NEWDIR: files_prompt_start(FP_DIR); break;
    case FS_DEL: files_delete(); break;
    case FS_RENAME: files_rename_start(); break;
    case FS_REFRESH: fmsg[0] = 0; files_refresh(); break;
    case FS_UP: files_up(); break;
    case FS_HOME: files_cd(home); break;
    case FS_ROOT: files_cd("/"); break;
    case FS_HIDDEN: fhidden = !fhidden; files_refresh(); break;
    }
    damage_win(APP_FILES);
}

static void files_draw(int cx, int cy, int cw, int ch, int focused)
{
    int rowbh = BTNH + 4 * S;
    int sel_ok = nfiles > 0 && strcmp(flist[fsel].name, "..") != 0;
    int can_del = sel_ok && fsel < nfiles && files_here_modifiable();
    toolbar_bg(cx, cy, cw, rowbh);
    tb_begin(cx + 4 * S, cy + 2 * S);
    tb_icon(IC_UP, "Go up one folder (Backspace)", FS_UP, strcmp(fcwd, "/") != 0, 0);
    tb_icon(IC_HOME, "Go to your home folder", FS_HOME, 1, 0);
    tb_icon(IC_DISK, "Go to the top of the disk (the / folder)", FS_ROOT, 1, 0);
    tb_icon(fhidden ? IC_EYE : IC_EYE_OFF, fhidden ? "Hidden files are shown. Click to hide them" : "Show hidden files", FS_HIDDEN, 1, fhidden);
    tb_icon(IC_RELOAD, "Refresh the list (F5)", FS_REFRESH, 1, 0);
    tb_sep();
    tb_icon(IC_FILE_NEW, "New file", FS_NEW, 1, 0);
    tb_icon(IC_FILE_PY, "New Python program", FS_NEWPY, 1, 0);
    tb_icon(IC_FOLDER_NEW, "New folder", FS_NEWDIR, 1, 0);
    tb_sep();
    tb_icon(IC_OPEN, "Open the selected file or folder (Enter)", FS_OPEN, nfiles > 0, 0);
    tb_icon(IC_RENAME, "Rename the selected item (F2)", FS_RENAME, can_del, 0);
    tb_icon(IC_TRASH, fdel_armed == fsel && can_del ? "Click again to really delete it" : "Delete the selected item (only in your home folder)", FS_DEL, can_del, fdel_armed == fsel && can_del);

    /* path bar */
    int py0 = cy + rowbh, pbh = CH + 4 * S;
    fill(cx, py0, cw, pbh, RGB(20, 23, 32));
    int ro = !files_here_modifiable();
    const char *tag = ro ? " [read-only]" : " [yours]";
    int maxc = imax(4, cw / CW - (int)strlen(tag) - 2);
    int pl = (int)strlen(fcwd);
    text(cx + 4 * S, py0 + 2 * S, pl > maxc ? fcwd + pl - maxc : fcwd, C_TEXT);
    text(cx + cw - ((int)strlen(tag) + 1) * CW, py0 + 2 * S, tag, ro ? C_WARN : C_GOOD);

    int ay = py0 + pbh, rowh = CH + 2 * S, ah = ch - rowbh - pbh - (CH + 4 * S);
    int rows = imax(1, ah / rowh);
    frows = rows;
    fill(cx, ay, cw, ah, C_TEXT_BG);
    if (fsel < fscroll) fscroll = fsel;
    if (fsel >= fscroll + rows) fscroll = fsel - rows + 1;
    set_clip(cx, ay, cw, ah);
    for (int r = 0; r < rows && fscroll + r < nfiles; r++) {
        int i = fscroll + r, y = ay + r * rowh;
        struct fent *f = &flist[i];
        if (i == fsel)
            fill(cx, y, cw, rowh, C_SEL);
        else if (is_hover(cx, y, cw, rowh))
            fill(cx, y, cw, rowh, RGB(34, 38, 52));
        char nm[300];
        snprintf(nm, sizeof nm, "%s%s", f->name, f->dir && strcmp(f->name, "..") ? "/" : "");
        int namew = imax(4, cw / CW - 14);
        if ((int)strlen(nm) > namew) { nm[namew - 1] = '~'; nm[namew] = 0; }
        text(cx + 6 * S, y + S, nm, f->dir ? RGB(130, 185, 255) : f->special ? C_WARN : C_TEXT);
        char sz[32];
        if (f->dir) snprintf(sz, sizeof sz, "folder");
        else if (f->special) snprintf(sz, sizeof sz, "special");
        else human_size(f->size, sz, sizeof sz);
        text(cx + cw - (int)(strlen(sz) + 1) * CW, y + S, sz, i == fsel ? C_TEXT : C_DIM);
        ahot(cx, y, cw, rowh, FS_FILE + i);
    }
    if (nfiles == 0 || (nfiles == 1 && !strcmp(flist[0].name, "..")))
        text(cx + 6 * S, ay + rowh + 2 * S, "(empty)", C_DIM);
    set_clip(cx, cy, cw, ch);

    int sy = ay + ah;
    fill(cx, sy, cw, CH + 4 * S, C_BODY);
    char f[400];
    if (fprompt) {
        const char *lab = fprompt == FP_DIR ? "New folder name: " : fprompt == FP_PY ? "New Python file: " :
                          fprompt == FP_RENAME ? "Rename to: " : "New file name: ";
        fill(cx + 2 * S, sy + S, cw - 4 * S, CH + 2 * S, C_TEXT_BG);
        outline(cx + 2 * S, sy + S, cw - 4 * S, CH + 2 * S, C_SEL, S);
        int lx = cx + 4 * S;
        lx = text(lx, sy + 2 * S, lab, C_DIM);
        int tx = text_tail(lx, sy + 2 * S, cx + cw - 8 * S - lx, fpbuf, C_TEXT, S);
        if (blink && focused)
            fill(tx, sy + 2 * S, 2 * S, CH, C_GOOD);
    } else if (fmsg[0]) {
        text_fit(cx + 4 * S, sy + 2 * S, cw - 8 * S, fmsg, C_WARN);
    } else {
        snprintf(f, sizeof f, "%d item%s", nfiles - (nfiles && !strcmp(flist[0].name, "..")), nfiles == 1 ? "" : "s");
        text(cx + 4 * S, sy + 2 * S, f, C_DIM);
    }
}

static void files_on_open(void) { files_refresh(); }

#include "gui_settings.h"  /* Settings (needs the Files state) */
#include "gui_clock.h"     /* World clock (needs the time zone setting) */

/* ------------------------------------------------------------------ System info / About */
static int n_kb, n_mouse, n_touch;

static void info_tick(long now) { (void)now; damage_content(APP_INFO); }

/* a colored header strip at the top of an app: the app's tile, a big title and one line under it. Returns its height. */
static int app_banner(int a, int cx, int cy, int cw, const char *title, const char *sub)
{
    int ic;
    uint32_t c1, c2;
    app_tile(a, &ic, &c1, &c2);
    int h = 3 * CH + 12 * S;
    fill_vgrad(cx, cy, cw, h, lerp(c2, RGB(30, 34, 48), 150, 255), RGB(30, 33, 46));
    {   /* a faint large copy of the symbol on the right, kept inside the strip */
        int sx0 = clx0, sy0 = cly0, sx1 = clx1, sy1 = cly1;
        clx0 = imax(clx0, cx); cly0 = imax(cly0, cy); clx1 = imin(clx1, cx + cw); cly1 = imin(cly1, cy + h);
        int big = h * 2;
        icon_blit(cx + cw - big + big / 5, cy - h / 2, big, ic, lerp(c1, RGB(30, 33, 46), 200, 255));
        clx0 = sx0; cly0 = sy0; clx1 = sx1; cly1 = sy1;
    }
    int tsz = h - 12 * S;
    draw_icon(a, cx + 10 * S, cy + 6 * S, tsz);
    int tx = cx + 10 * S + tsz + 10 * S;
    text_sc(tx, cy + 6 * S, title, RGB(255, 255, 255), 2 * S);
    text(tx, cy + 6 * S + 2 * CH + 2 * S, sub, RGB(200, 208, 228));
    fill(cx, cy + h, cw, S, RGB(20, 22, 32));
    return h + S;
}

static void info_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)ch; (void)focused;
    char line[200];
    struct utsname u;
    struct sysinfo si;
    struct statvfs sv;
    int y = cy + 8 * S, lh = CH + 2 * S, x = cx + 10 * S;
    int lab = 11 * CW;
    y = cy + app_banner(APP_INFO, cx, cy, cw, "System", "About this computer") + 8 * S;
    if (uname(&u) == 0) {
        text(x, y, "Kernel", C_DIM);
        snprintf(line, sizeof line, "Linux %s (%s)", u.release, u.machine);
        text(x + lab, y, line, C_TEXT);
        y += lh;
    }
    text(x, y, "Screen", C_DIM);
    snprintf(line, sizeof line, "%d x %d  (UI scale %dx)", W, H, S);
    text(x + lab, y, line, C_TEXT);
    y += lh;
#ifdef RGUI_TEST
    memset(&si, 0, sizeof si);   // live numbers would make the verify mode flaky
    si.mem_unit = 1;
    si.totalram = si.freeram = 1UL << 30;
    if (1) {
#else
    if (sysinfo(&si) == 0) {
#endif
        unsigned long unit = si.mem_unit ? si.mem_unit : 1;
        text(x, y, "Memory", C_DIM);
        snprintf(line, sizeof line, "%lu MiB free of %lu MiB", si.freeram * unit / 1048576, si.totalram * unit / 1048576);
        text(x + lab, y, line, C_TEXT);
        y += lh;
        text(x, y, "Uptime", C_DIM);
        snprintf(line, sizeof line, "%ldh %ldm %lds", si.uptime / 3600, (si.uptime % 3600) / 60, si.uptime % 60);
        text(x + lab, y, line, C_TEXT);
        y += lh;
    }
#ifdef RGUI_TEST
    if (0) {
#else
    if (statvfs(home, &sv) == 0) {
#endif
        text(x, y, "Storage", C_DIM);
        snprintf(line, sizeof line, "%llu MiB free of %llu MiB",
                 (unsigned long long)sv.f_bavail * sv.f_frsize / 1048576,
                 (unsigned long long)sv.f_blocks * sv.f_frsize / 1048576);
        text(x + lab, y, line, C_TEXT);
        y += lh;
    }
    text(x, y, "Saving", C_DIM);
    text(x + lab, y, persistent ? "ON  (files in /data are kept)" : "OFF (RAM only, lost at shutdown)",
         persistent ? C_GOOD : C_WARN);
    y += lh;
    text(x, y, "Input", C_DIM);
    snprintf(line, sizeof line, "keyboards %d, mice %d, touchpads %d", n_kb, n_mouse, n_touch);
    text(x + lab, y, line, C_TEXT);
    y += lh;
    text(x, y, "Python", C_DIM);
    text(x + lab, y, access(py_path(), X_OK) == 0 ? "installed" : "not in this image", C_TEXT);
}

static void about_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)ch; (void)focused;
    static const char *lines[] = {
        "",
        "",
        "Linux kernel with an init system, menu, shell, desktop,",
        "Wi-Fi, browser, Paint, Python and games written from scratch.",
        "",
        "Keys:",
        "  F1 or Super   open the start menu",
        "  Alt+Tab       switch window     Alt+F4  close window",
        "  F12           back to the text menu",
        "",
        "Notes: Ctrl+S saves. Code: F5 runs your Python program,",
        "Ctrl+C stops it. Everything in /data/home is kept.",
        "Files: browse everything, make folders anywhere, delete",
        "only inside your home folder. Network: pick a Wi-Fi.",
        "Browser: Ctrl+L address, Tab links, Alt+Left back.",
        "Touchpad: tap to click, two fingers scroll, two-finger",
        "tap = right click (Minesweeper flags).",
    };
    int y = cy + app_banner(APP_ABOUT, cx, cy, cw, "rybikOS 3.0", "an operating system written from scratch") + 8 * S;
    for (unsigned i = 2; i < sizeof lines / sizeof lines[0]; i++, y += CH + S)
        text(cx + 10 * S, y, lines[i], i == 5 ? C_DIM : C_TEXT);
}

static void apps_init(void)
{
    apps[APP_NOTES] = app_notes_def;
    apps[APP_CODE] = app_code_def;
    apps[APP_FILES] = (struct app){"Files", "Files", 560, 420, files_draw, files_click, files_key, files_wheel,
                                   NULL, files_on_open, NULL, NULL, 0};
    apps[APP_NET] = app_net_def;
    apps[APP_BROWSER] = app_browser_def;
    apps[APP_PAINT] = app_paint_def;
    apps[APP_CALC] = app_calc_def;
    apps[APP_MINES] = app_mines_def;
    apps[APP_SNAKE] = app_snake_def;
    apps[APP_CLOCK] = app_clock_def;
    apps[APP_SETTINGS] = app_settings_def;
    apps[APP_INFO] = (struct app){"Info", "System info", 520, 330, info_draw, NULL, NULL, NULL, info_tick,
                                  NULL, NULL, NULL, 1000};
    apps[APP_ABOUT] = (struct app){"About", "About rybikOS", 540, 330, about_draw, NULL, NULL, NULL, NULL,
                                   NULL, NULL, NULL, 0};
}

/* ------------------------------------------------------------------ window management */
static void open_window(int a)
{
    struct win *w = &wins[a];
    int prev = top_win();
    if (prev >= 0 && prev != a)
        damage_win(prev);   // its title bar turns inactive
    if (!w->open) {
        w->open = 1;
        zorder[nz++] = a;
        w->anim = anim_on ? 1 : 0;
        w->t0 = now_ms();
        next_tick[a] = 0;
        if (apps[a].on_open)
            apps[a].on_open();
    } else if (w->anim == 2) {   // reopened while it was closing
        w->anim = anim_on ? 1 : 0;
        w->t0 = now_ms();
        if (apps[a].on_open)
            apps[a].on_open();
    }
    raise_win(a);
    damage(0, H - TB, W, TB);
    damage_win(a);
}

static void remove_window(int a)
{
    wins[a].open = 0;
    wins[a].anim = 0;
    int j = 0;
    for (int i = 0; i < nz; i++)
        if (zorder[i] != a)
            zorder[j++] = zorder[i];
    nz = j;
    damage(0, H - TB, W, TB);
    damage_win(a);
    if (top_win() >= 0)
        damage_win(top_win());   // it becomes the active window
}

static void close_window(int a)
{
    struct win *w = &wins[a];
    if (!w->open || w->anim == 2)
        return;
    if (apps[a].on_close)
        apps[a].on_close();
    if (drag_win == a)
        drag_win = -1;
    if (drag_app == a) {
        drag_app = -1;
        if (apps[a].release)
            apps[a].release();
    }
    if (anim_on) {
        w->anim = 2;
        w->t0 = now_ms();
        damage(0, H - TB, W, TB);
        damage_win(a);
        if (top_win() >= 0)
            damage_win(top_win());   // it becomes the active window
    } else {
        remove_window(a);
    }
}

static void toggle_max(int a)
{
    struct win *w = &wins[a];
    damage_win(a);
    if (!w->max) {
        w->sx = w->x; w->sy = w->y; w->sw = w->w; w->sh = w->h;
        w->x = 0; w->y = 0; w->w = W; w->h = H - TB;
        w->max = 1;
    } else {
        w->x = w->sx; w->y = w->sy; w->w = w->sw; w->h = w->sh;
        w->max = 0;
    }
    damage_win(a);
}

static void leave(int code)
{
    for (int a = 0; a < NAPPS; a++)
        if (wins[a].open && apps[a].on_close)
            apps[a].on_close();
    exit_code = code;
    running = 0;
}

/* start menu */
struct mitem { char label[48]; int action; int app; };
enum { MI_APP, MI_SHELL, MI_EXIT, MI_REBOOT, MI_POWER };
static struct mitem mitems[NAPPS + 4];
static int nmenu;

static void init_menu(void)
{
    nmenu = 0;
    for (int a = 0; a < NAPPS; a++) {
        snprintf(mitems[nmenu].label, sizeof mitems[nmenu].label, "%s", apps[a].title);
        mitems[nmenu].action = MI_APP;
        mitems[nmenu++].app = a;
    }
    snprintf(mitems[nmenu].label, 48, "Text shell"); mitems[nmenu++].action = MI_SHELL;
    snprintf(mitems[nmenu].label, 48, "Exit to text menu"); mitems[nmenu++].action = MI_EXIT;
    snprintf(mitems[nmenu].label, 48, "Reboot"); mitems[nmenu++].action = MI_REBOOT;
    snprintf(mitems[nmenu].label, 48, "Power off"); mitems[nmenu++].action = MI_POWER;
}

static void menu_geom(int *x, int *y, int *w, int *h)
{
    int rowh = CH + 8 * S, sep = 6 * S;
    *w = 26 * CW;
    *h = nmenu * rowh + sep + 4 * S;
    *x = 4 * S;
    *y = H - TB - *h;
}

static void set_menu(int open)
{
    if (menu_open == open)
        return;
    menu_open = open;
    menu_sel = 0;
    if (!anim_on)
        menu_prog = open ? 1000 : 0;
    int x, y, w, h;
    menu_geom(&x, &y, &w, &h);
    damage(x - 2 * S, y - 2 * S, w + 4 * S, h + 4 * S);
    damage(0, H - TB, W, TB);   // start button color
}

static void run_menu_item(int i)
{
    set_menu(0);
    switch (mitems[i].action) {
    case MI_APP: open_window(mitems[i].app); break;
    case MI_SHELL: leave(EX_SHELL); break;
    case MI_EXIT: leave(EX_MENU); break;
    case MI_REBOOT: leave(EX_REBOOT); break;
    case MI_POWER: leave(EX_POWEROFF); break;
    }
}

/* ------------------------------------------------------------------ input handling */
static long last_title_ms;
static int last_title_app = -1;

static void app_of_hot(const struct hot *h, int *app, int *sub)
{
    if (h->id == HOT_APP) { *app = h->arg >> 16; *sub = h->arg & 0xffff; }
    else if (h->id == HOT_WINBODY) { *app = h->arg; *sub = -1; }
    else { *app = -1; *sub = -1; }
}

static void on_press(int x, int y, int btn)
{
    struct hot h = {0, 0, 0, 0, 0, 0, 0};
    int found = hit(x, y, &h);
    if (menu_open) {
        if (btn == 1 && found && h.id == HOT_MENUITEM) {
            run_menu_item(h.arg);
            return;
        }
        set_menu(0);   // any other click (including the start button itself) just closes the menu
        return;
    }
    if (!found)
        return;
    blink = 1;
    if (btn != 1) {
        int a, sub;
        app_of_hot(&h, &a, &sub);
        if (a >= 0 && h.id == HOT_APP && wins[a].anim != 2) {
            raise_win(a);
            if (apps[a].click)
                apps[a].click(sub, x, y, btn);
        }
        return;
    }
    switch (h.id) {
    case HOT_WINBODY:
        raise_win(h.arg);
        break;
    case HOT_TITLE: {
        long t = now_ms();
        raise_win(h.arg);
        if (last_title_app == h.arg && t - last_title_ms < 450) {
            toggle_max(h.arg);
            last_title_app = -1;
            break;
        }
        last_title_app = h.arg;
        last_title_ms = t;
        if (!wins[h.arg].max) {
            drag_win = h.arg;
            drag_dx = x - wins[h.arg].x;
            drag_dy = y - wins[h.arg].y;
        }
        break;
    }
    case HOT_CLOSE: close_window(h.arg); break;
    case HOT_MAX: toggle_max(h.arg); break;
    case HOT_TASKBTN: raise_win(h.arg); break;
    case HOT_START: set_menu(1); break;
    case HOT_ICON: open_window(h.arg); break;
    case HOT_APP: {
        int a = h.arg >> 16, sub = h.arg & 0xffff;
        if (wins[a].anim == 2)
            break;
        raise_win(a);
        if (apps[a].click)
            apps[a].click(sub, x, y, 1);
        if (apps[a].drag)
            drag_app = a;
        break;
    }
    }
}

static void on_release(void)
{
    drag_win = -1;
    if (drag_app >= 0) {
        int a = drag_app;
        drag_app = -1;
        if (wins[a].open && apps[a].release)
            apps[a].release();
    }
}

static void move_cursor(int dx, int dy)
{
    cur_x = clampi(cur_x + dx, 0, W - 1);
    cur_y = clampi(cur_y + dy, 0, H - 1);
    if (drag_app >= 0 && wins[drag_app].open && drag_win < 0 && apps[drag_app].drag)
        apps[drag_app].drag(cur_x, cur_y);
    if (drag_win >= 0) {
        struct win *w = &wins[drag_win];
        int nx = clampi(cur_x - drag_dx, -w->w + 6 * S * 8, W - 6 * S * 8);
        int ny = clampi(cur_y - drag_dy, 0, H - TB - TH);
        if (nx != w->x || ny != w->y) {
            damage_win(drag_win);
            w->x = nx;
            w->y = ny;
            damage_win(drag_win);
        }
    }
}

static void on_wheel(int dir)
{
    if (set_revscroll)
        dir = -dir;
    struct hot h;
    if (!hit(cur_x, cur_y, &h))
        return;
    int a, sub;
    app_of_hot(&h, &a, &sub);
    if (a >= 0 && wins[a].anim != 2 && apps[a].wheel)
        apps[a].wheel(dir);
}

static void cycle_focus(void)
{
    int bottom = -1;
    for (int i = 0; i < nz; i++)
        if (wins[zorder[i]].anim != 2) {
            bottom = zorder[i];
            break;
        }
    if (bottom >= 0 && nz > 1)
        raise_win(bottom);
}

static void on_key(int code, int value)
{
    if (code < 0 || code > KEY_MAX)
        return;
    keystate[code] = value ? 1 : 0;
    if (value == 0)
        return;
    if (code == KEY_CAPSLOCK && value == 1) {
        caps ^= 1;
        return;
    }
    if (code == KEY_LEFTMETA || code == KEY_RIGHTMETA || code == KEY_F1) {
        if (value == 1)
            set_menu(!menu_open);
        return;
    }
    if (code == KEY_F12) {
        leave(EX_MENU);
        return;
    }
    if (alt_down() && code == KEY_TAB) {
        cycle_focus();
        return;
    }
    if (alt_down() && code == KEY_F4) {
        if (top_win() >= 0)
            close_window(top_win());
        return;
    }
    if (menu_open) {
        if (code == KEY_ESC)
            set_menu(0);
        else if (code == KEY_UP)
            menu_sel = (menu_sel + nmenu - 1) % nmenu;
        else if (code == KEY_DOWN)
            menu_sel = (menu_sel + 1) % nmenu;
        else if (code == KEY_ENTER || code == KEY_KPENTER)
            run_menu_item(menu_sel);
        int x, y, w, h;
        menu_geom(&x, &y, &w, &h);
        damage(x, y, w, h);
        return;
    }
    int a = top_win();
    if (a >= 0 && apps[a].key) {
        blink = 1;
        apps[a].key(code);
    }
}

static void on_button(int btn, int pressed)
{
    if (pressed) {
        tip_hide();
        on_press(cur_x, cur_y, btn);
    } else if (btn == 1)
        on_release();
}

/* ------------------------------------------------------------------ evdev */
struct dev {
    int fd, kb, mouse, touch, direct, use_mt, buttonpad;
    int minx, maxx, miny, maxy;
    int slot, cx, cy, have_x, have_y, lx, ly, have_last, down, moved;
    int nf, max_nf, scroll_acc, left_as_right;
    long down_ms;
};
static struct dev devs[32] __attribute__((unused));

#define TESTBIT(b, a) (((a)[(b) / 8] >> ((b) % 8)) & 1)

#ifndef RGUI_TEST   /* real hardware input: the test build injects events from a script instead */
static void scan_devices(void)
{
    for (int i = 0; i < 32; i++) {
        if (devs[i].fd > 0)
            continue;
        char path[64];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned char ev[8] = {0}, key[KEY_MAX / 8 + 1] = {0}, rel[8] = {0}, abs[ABS_MAX / 8 + 1] = {0}, props[8] = {0};
        ioctl(fd, EVIOCGBIT(0, sizeof ev), ev);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key);
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
        ioctl(fd, EVIOCGPROP(sizeof props), props);
        struct dev d;
        memset(&d, 0, sizeof d);
        d.fd = fd;
        d.kb = TESTBIT(EV_KEY, ev) && TESTBIT(KEY_A, key) && TESTBIT(KEY_ENTER, key);
        d.mouse = TESTBIT(EV_REL, ev) && TESTBIT(REL_X, rel) && TESTBIT(REL_Y, rel);
        int st = TESTBIT(EV_ABS, ev) && TESTBIT(ABS_X, abs) && TESTBIT(ABS_Y, abs);
        int mt = TESTBIT(EV_ABS, ev) && TESTBIT(ABS_MT_POSITION_X, abs) && TESTBIT(ABS_MT_POSITION_Y, abs);
        int fingerbtn = TESTBIT(BTN_TOUCH, key) || TESTBIT(BTN_TOOL_FINGER, key);
        d.touch = (st || mt) && fingerbtn;
        d.use_mt = mt;
        d.direct = props[0] & (1 << INPUT_PROP_DIRECT);
        d.buttonpad = props[0] & (1 << INPUT_PROP_BUTTONPAD);
        if (d.touch) {
            struct input_absinfo ax, ay;
            int cx = mt ? ABS_MT_POSITION_X : ABS_X, cy = mt ? ABS_MT_POSITION_Y : ABS_Y;
            if (ioctl(fd, EVIOCGABS(cx), &ax) < 0 || ioctl(fd, EVIOCGABS(cy), &ay) < 0 ||
                ax.maximum <= ax.minimum || ay.maximum <= ay.minimum)
                d.touch = 0;
            else {
                d.minx = ax.minimum; d.maxx = ax.maximum;
                d.miny = ay.minimum; d.maxy = ay.maximum;
            }
        }
        if (!d.kb && !d.mouse && !d.touch) {
            close(fd);
            continue;
        }
        devs[i] = d;
    }
    n_kb = n_mouse = n_touch = 0;
    for (int i = 0; i < 32; i++)
        if (devs[i].fd > 0) {
            n_kb += devs[i].kb;
            n_mouse += devs[i].mouse;
            n_touch += devs[i].touch;
        }
    int vis = n_mouse + n_touch > 0;
    if (vis != pointer_visible)
        pointer_visible = vis;
}
#endif /* !RGUI_TEST */

static void touch_sync(struct dev *d)
{
    if (!d->have_x || !d->have_y)
        return;
    if (d->direct) {
        if (d->down) {
            int x = (d->cx - d->minx) * (W - 1) / (d->maxx - d->minx);
            int y = (d->cy - d->miny) * (H - 1) / (d->maxy - d->miny);
            move_cursor(x - cur_x, y - cur_y);
        }
        return;
    }
    if (!d->down)
        return;
    if (d->have_last) {
        int dx = d->cx - d->lx, dy = d->cy - d->ly;
        d->moved += abs(dx) + abs(dy);
        if (d->nf >= 2) {
            // two fingers: scroll instead of moving the pointer
            d->scroll_acc += dy;
            int step = imax(1, (d->maxy - d->miny) / 30);
            while (d->scroll_acc >= step) { on_wheel(-1); d->scroll_acc -= step; }
            while (d->scroll_acc <= -step) { on_wheel(1); d->scroll_acc += step; }
        } else {
            // 1.5 screen widths per full pad width, same speed in both directions
            double k = 1.5 * W / (double)(d->maxx - d->minx) * speeds[set_speed].pct / 100.0;
            move_cursor((int)(dx * k), (int)(dy * k));
        }
    }
    d->lx = d->cx;
    d->ly = d->cy;
    d->have_last = 1;
}

static void touch_down(struct dev *d, int down)
{
    if (down == d->down)
        return;
    d->down = down;
    if (down) {
        d->have_last = 0;
        d->moved = 0;
        d->scroll_acc = 0;
        d->max_nf = d->nf > 0 ? d->nf : 1;
        d->down_ms = now_ms();
        if (d->direct) {
            touch_sync(d);
            on_button(1, 1);
        }
    } else if (d->direct) {
        on_button(1, 0);
    } else if (now_ms() - d->down_ms < 250 && d->moved < (d->maxx - d->minx) / 40) {
        if (d->max_nf == 2) {
            on_button(3, 1);   // two-finger tap = right click
            on_button(3, 0);
        } else if (d->max_nf <= 1) {
            on_button(1, 1);   // a quick tap counts as a click
            on_button(1, 0);
        }
    }
}

static void set_fingers(struct dev *d, int code, int value)
{
    int n = code == BTN_TOOL_FINGER ? 1 : code == BTN_TOOL_DOUBLETAP ? 2 : code == BTN_TOOL_TRIPLETAP ? 3 : 4;
    if (value) {
        if (d->nf != n)
            d->have_last = 0;
        d->nf = n;
        if (n > d->max_nf)
            d->max_nf = n;
    } else if (d->nf == n) {
        d->nf = 0;
    }
}

static void handle_event(struct dev *d, const struct input_event *e) __attribute__((unused));
static void handle_event(struct dev *d, const struct input_event *e)
{
    if (e->type == EV_KEY && e->value == 1)
        tip_hide();
    if (e->type == EV_KEY) {
        if (e->code == BTN_LEFT) {
            if (d->buttonpad && d->touch) {
                // clickpad: no separate buttons. Press with two fingers or in the bottom-right corner = right click
                if (e->value) {
                    int corner = d->cx > d->minx + (d->maxx - d->minx) * 6 / 10 && d->cy > d->miny + (d->maxy - d->miny) * 8 / 10;
                    d->left_as_right = d->nf >= 2 || (d->down && corner && d->nf <= 1);
                }
                if (d->left_as_right) {
                    on_button(3, e->value != 0);
                    if (!e->value)
                        d->left_as_right = 0;
                    return;
                }
            }
            on_button(1, e->value != 0);
        } else if (e->code == BTN_RIGHT) {
            on_button(3, e->value != 0);
        } else if (e->code == BTN_TOUCH && d->touch) {
            touch_down(d, e->value != 0);
        } else if (d->touch && (e->code == BTN_TOOL_FINGER || e->code == BTN_TOOL_DOUBLETAP ||
                                e->code == BTN_TOOL_TRIPLETAP || e->code == BTN_TOOL_QUADTAP)) {
            set_fingers(d, e->code, e->value);
        } else if (e->code < BTN_MISC || e->code > BTN_GEAR_UP) {
            on_key(e->code, e->value);
        }
    } else if (e->type == EV_REL) {
        if (e->code == REL_X) {
            static int acc_x;
            acc_x += e->value * S * speeds[set_speed].pct;
            move_cursor(acc_x / 100, 0);
            acc_x %= 100;
        } else if (e->code == REL_Y) {
            static int acc_y;
            acc_y += e->value * S * speeds[set_speed].pct;
            move_cursor(0, acc_y / 100);
            acc_y %= 100;
        } else if (e->code == REL_WHEEL)
            on_wheel(-e->value);
    } else if (e->type == EV_ABS && d->touch) {
        if (d->use_mt) {
            if (e->code == ABS_MT_SLOT)
                d->slot = e->value;
            else if (d->slot == 0) {
                if (e->code == ABS_MT_POSITION_X) { d->cx = e->value; d->have_x = 1; }
                else if (e->code == ABS_MT_POSITION_Y) { d->cy = e->value; d->have_y = 1; }
                else if (e->code == ABS_MT_TRACKING_ID)
                    touch_down(d, e->value >= 0);
            }
        } else {
            if (e->code == ABS_X) { d->cx = e->value; d->have_x = 1; }
            else if (e->code == ABS_Y) { d->cy = e->value; d->have_y = 1; }
        }
    } else if (e->type == EV_SYN && e->code == SYN_REPORT && d->touch) {
        touch_sync(d);
    }
}

/* ------------------------------------------------------------------ scene rendering */
/* desktop icons */
/* the colored tile of an app (desktop, title bar, start menu): gradient, glossy top, a vector symbol */
static void app_tile(int a, int *ic, uint32_t *c1, uint32_t *c2)
{
    switch (a) {
    case APP_NOTES:    *ic = IC_FILE;       *c1 = RGB(250, 205, 90);  *c2 = RGB(214, 150, 40); break;
    case APP_CODE:     *ic = IC_TERMINAL;   *c1 = RGB(80, 150, 230);  *c2 = RGB(40, 90, 180); break;
    case APP_FILES:    *ic = IC_FOLDER;     *c1 = RGB(240, 180, 70);  *c2 = RGB(200, 120, 30); break;
    case APP_NET:      *ic = IC_WIFI;       *c1 = RGB(70, 200, 190);  *c2 = RGB(30, 120, 130); break;
    case APP_BROWSER:  *ic = IC_GLOBE;      *c1 = RGB(100, 170, 250); *c2 = RGB(40, 90, 190); break;
    case APP_PAINT:    *ic = IC_PALETTE;    *c1 = RGB(240, 110, 150); *c2 = RGB(190, 60, 110); break;
    case APP_CALC:     *ic = IC_CALCULATOR; *c1 = RGB(150, 160, 190); *c2 = RGB(80, 90, 120); break;
    case APP_MINES:    *ic = IC_MINE;       *c1 = RGB(140, 150, 170); *c2 = RGB(70, 76, 96); break;
    case APP_SNAKE:    *ic = IC_SNAKE;      *c1 = RGB(110, 210, 120); *c2 = RGB(40, 140, 70); break;
    case APP_CLOCK:    *ic = IC_CLOCK;      *c1 = RGB(250, 190, 90);  *c2 = RGB(210, 120, 40); break;
    case APP_SETTINGS: *ic = IC_GEAR;       *c1 = RGB(150, 160, 180); *c2 = RGB(80, 90, 112); break;
    case APP_INFO:     *ic = IC_INFO;       *c1 = RGB(120, 170, 240); *c2 = RGB(60, 100, 190); break;
    case APP_ABOUT:    *ic = IC_STAR;       *c1 = RGB(150, 120, 230); *c2 = RGB(90, 60, 170); break;
    default:           *ic = IC_GRID;       *c1 = RGB(150, 160, 190); *c2 = RGB(80, 90, 120); break;
    }
}

static void draw_icon(int a, int x, int y, int sz)
{
    int ic;
    uint32_t c1, c2;
    app_tile(a, &ic, &c1, &c2);
    int r = imax(3, sz / 5);
    fill_round(x, y, sz, sz, r, c1, c2);
    /* soft highlight on the upper half */
    for (int i = 0; i < sz / 2; i++) {
        int al = 56 * (sz / 2 - i) / (sz / 2);
        int inset = i < r ? r - isqrt_i(imax(0, r * r - (r - i) * (r - i))) : 0;
        for (int xx = x + inset; xx < x + sz - inset; xx++) {
            if (xx < clx0 || xx >= clx1 || y + i < cly0 || y + i >= cly1) continue;
            uint32_t *d = gx + (size_t)(y + i) * W + xx;
            *d = mix(*d, RGB(255, 255, 255), al);
        }
    }
    int isz = sz * 3 / 5;
    icon_blit(x + (sz - isz) / 2 + imax(0, sz / 48), y + (sz - isz) / 2 + imax(1, sz / 32), isz, ic, RGB(20, 24, 40));   /* soft shadow */
    icon_blit(x + (sz - isz) / 2, y + (sz - isz) / 2, isz, ic, RGB(252, 252, 255));
}

static const int icon_apps[] = {APP_NOTES, APP_CODE, APP_FILES, APP_NET, APP_BROWSER, APP_PAINT, APP_CALC, APP_MINES, APP_SNAKE, APP_CLOCK, APP_SETTINGS, APP_INFO};
#define NICONS ((int)(sizeof icon_apps / sizeof icon_apps[0]))

static void draw_icons(void)
{
    int cellw = 80 * S, cellh = 82 * S, sz = 48 * S;
    int rows = imax(1, (H - TB - 12 * S) / cellh);
    for (int i = 0; i < NICONS; i++) {
        int a = icon_apps[i];
        int cx = 8 * S + (i / rows) * cellw, cy = 8 * S + (i % rows) * cellh;
        int hovered = is_hover(cx, cy, cellw - 4 * S, cellh - 4 * S);
        if (hovered)
            shade(cx, cy, 0, 0, 0);   // no-op, keeps symmetry with below
        if (hovered)
            fill_round(cx, cy, cellw - 4 * S, cellh - 4 * S, 6 * S, RGB(50, 74, 120), RGB(40, 58, 98));
        draw_icon(a, cx + (cellw - 4 * S - sz) / 2, cy + 6 * S, sz);
        int tw = (int)strlen(apps[a].name) * CW;
        text(cx + (cellw - 4 * S - tw) / 2, cy + 6 * S + sz + 4 * S, apps[a].name, C_TEXT);
        add_hot(cx, cy, cellw - 4 * S, cellh - 4 * S, HOT_ICON, a, 0);
    }
}

static void draw_window(int a, int active, int noshadow)
{
    struct win *w = &wins[a];
    if (apps[a].get_title)
        apps[a].get_title(w->title, sizeof w->title);
    else
        snprintf(w->title, sizeof w->title, "%s", apps[a].title);

    clip_reset();
    {   /* the shadow is the window rectangle moved 4 px: only the two strips that stick out are visible, the rest is covered anyway */
        if (!noshadow && !w->max) {
            shade(w->x + w->w, w->y + 4 * S, 4 * S, w->h, 110);
            shade(w->x + 4 * S, w->y + w->h, w->w - 4 * S, 4 * S, 110);
        }
    }
    fill(w->x, w->y, w->w, w->h, C_WIN_BORDER);
    fill_vgrad(w->x + BD, w->y + BD, w->w - 2 * BD, TH, active ? lerp(C_TITLE_ON, RGB(255, 255, 255), 28, 255) : RGB(64, 69, 90),
               active ? lerp(C_TITLE_ON, RGB(0, 0, 0), 40, 255) : C_TITLE_OFF);
    {
        int tsz = TH - 6 * S;
        draw_icon(a, w->x + BD + 4 * S, w->y + BD + 3 * S, tsz);
        text_fit(w->x + BD + 4 * S + tsz + 6 * S, w->y + BD + (TH - CH) / 2, w->w - 2 * BD - 2 * TH - tsz - 14 * S, w->title, C_TEXT);
    }
    int cbx = w->x + w->w - BD - TH, mbx = cbx - TH;
    int hc = is_hover(cbx, w->y + BD, TH, TH), hm = is_hover(mbx, w->y + BD, TH, TH);
    fill(cbx, w->y + BD, TH, TH, active ? (hc ? C_CLOSE_HOV : C_CLOSE) : (hc ? C_CLOSE : C_TITLE_OFF));
    text(cbx + (TH - CW) / 2, w->y + BD + (TH - CH) / 2, "x", C_TEXT);
    if (hm)
        fill(mbx, w->y + BD, TH, TH, active ? RGB(80, 140, 230) : C_BTN);
    {
        int bx = mbx + TH / 4, by = w->y + BD + TH / 4, bs = TH / 2;
        outline(bx, by, bs, bs, C_TEXT, S);
        fill(bx, by, bs, 2 * S, C_TEXT);
    }
    int cx, cy, cw, ch;
    content_rect(a, &cx, &cy, &cw, &ch);
    fill_vgrad(cx, cy, cw, ch, RGB(38, 42, 58), RGB(29, 32, 43));

    add_hot(w->x, w->y, w->w, w->h, HOT_WINBODY, a, 0);
    add_hot(w->x + BD, w->y + BD, w->w - 2 * BD - 2 * TH, TH, HOT_TITLE, a, HF_NOHOVER);
    next_tip = w->max ? "Restore the window size" : "Make the window fill the screen";
    add_hot(mbx, w->y + BD, TH, TH, HOT_MAX, a, 0);
    next_tip = "Close this window";
    add_hot(cbx, w->y + BD, TH, TH, HOT_CLOSE, a, 0);

    set_clip(cx, cy, cw, ch);
    cur_app = a;
    if (apps[a].draw)
        apps[a].draw(cx, cy, cw, ch, active);
    clip_reset();
}

/* A window that is opening or closing: draw it into the layer buffer, then blit it scaled and faded. */
static int *xmap;

static void draw_window_anim(int a, int active)
{
    struct win *w = &wins[a];
    long now = now_ms();
    int dur = w->anim == 1 ? OPEN_MS : CLOSE_MS;
    int p = clampi((int)((now - w->t0) * 1000 / dur), 0, 1000);
    int e = w->anim == 1 ? ease_out(p) : 1000 - ease_out(p);   // 0..1000 visibility
    int scale = w->anim == 1 ? 900 + 100 * e / 1000 : 930 + 70 * e / 1000;
    int alpha = e * 256 / 1000;
    if (!layer) {
        layer = calloc((size_t)W * H, sizeof(uint32_t));
        xmap = malloc((size_t)W * sizeof(int));
        if (!layer || !xmap) {
            draw_window(a, active, 0);
            return;
        }
    }
    // soft shadow follows the fade
    int sax = ra_x0, say = ra_y0, sbx = ra_x1, sby = ra_y1;
    clip_reset();
    int dw = w->w * scale / 1000, dh = w->h * scale / 1000;
    int dx = w->x + (w->w - dw) / 2, dy = w->y + (w->h - dh) / 2;
    shade(dx + 4 * S, dy + 4 * S, dw, dh, 110 * alpha / 256);

    // render the window into the layer, restricted to its own rectangle
    int lx0 = imax(w->x, 0), ly0 = imax(w->y, 0), lx1 = imin(w->x + w->w, W), ly1 = imin(w->y + w->h, H);
    if (lx1 <= lx0 || ly1 <= ly0)
        return;
    ra_x0 = lx0; ra_y0 = ly0; ra_x1 = lx1; ra_y1 = ly1;
    gx = layer;
    int save_hots = hots_on;
    hots_on = 0;
    draw_window(a, active, 1);
    hots_on = save_hots;
    gx = scene;
    ra_x0 = sax; ra_y0 = say; ra_x1 = sbx; ra_y1 = sby;
    clip_reset();

    int x0 = imax(dx, ra_x0), y0 = imax(dy, ra_y0), x1 = imin(dx + dw, ra_x1), y1 = imin(dy + dh, ra_y1);
    if (x1 <= x0 || y1 <= y0 || dw <= 0 || dh <= 0)
        return;
    for (int x = x0; x < x1; x++)
        xmap[x] = clampi(lx0 + (int)((long)(x - dx) * (lx1 - lx0) / dw), lx0, lx1 - 1);
    for (int y = y0; y < y1; y++) {
        int sy = clampi(ly0 + (int)((long)(y - dy) * (ly1 - ly0) / dh), ly0, ly1 - 1);
        const uint32_t *src = layer + (size_t)sy * W;
        uint32_t *dst = scene + (size_t)y * W;
        if (alpha >= 256)
            for (int x = x0; x < x1; x++)
                dst[x] = src[xmap[x]];
        else
            for (int x = x0; x < x1; x++)
                dst[x] = mix(dst[x], src[xmap[x]], alpha);
    }
}

static void clock_text(char *out, size_t n)
{
    time_t t = wall_time();
    struct tm tm;
    localtime_r(&t, &tm);   /* TZ comes from the Settings app */
    strftime(out, n, set_clock24 ? "%H:%M" : "%I:%M %p", &tm);
}

static void draw_taskbar(void)
{
    int y = H - TB;
    clip_reset();
    fill(0, y, W, TB, C_TASKBAR);
    fill(0, y, W, S, C_TASK_LINE);
    int bh = TB - 8 * S, by = y + 4 * S, x = 4 * S;
    int sw = 10 * CW;
    fill(x, by, sw, bh, menu_open ? mix(C_BTN_HI, RGB(255, 255, 255), 44) : is_hover(x, by, sw, bh) ? mix(C_BTN_HI, RGB(255, 255, 255), 24) : C_BTN_HI);
    text(x + (sw - 7 * CW) / 2, by + (bh - CH) / 2, "rybikOS", C_TEXT);
    next_tip = "Start menu: apps, restart, power off";
    add_hot(x, by, sw, bh, HOT_START, 0, 0);
    x += sw + 8 * S;
    int act = top_win();
    char right[64];
    clock_text(right, sizeof right);
    int rw = (int)strlen(right) * CW;
    /* buttons share what is left between the menu button and the clock; when there are too many they get narrower */
    int nopen = 0, want = 0;
    for (int a = 0; a < NAPPS; a++)
        if (wins[a].open && wins[a].anim != 2) {
            nopen++;
            want += ((int)strlen(apps[a].name) + 2) * CW + 4 * S;
        }
    int room = W - rw - 16 * S - x;
    for (int a = 0; a < NAPPS; a++) {
        if (!wins[a].open || wins[a].anim == 2)
            continue;
        int bw = ((int)strlen(apps[a].name) + 2) * CW;
        if (want > room && nopen > 0) {
            int cap = room / nopen - 4 * S;
            bw = imax(cap, 4 * CW);
        }
        fill(x, by, bw, bh, a == act ? C_BTN : is_hover(x, by, bw, bh) ? RGB(34, 38, 52) : C_TASKBAR);
        outline(x, by, bw, bh, C_TASK_LINE, S);
        if (a == act)
            fill(x, by + bh - 2 * S, bw, 2 * S, C_TITLE_ON);
        text_fit(x + CW, by + (bh - CH) / 2, bw - 2 * CW, apps[a].name, C_TEXT);
        next_tip = "Switch to this window";
        add_hot(x, by, bw, bh, HOT_TASKBTN, a, 0);
        x += bw + 4 * S;
    }
    text(W - rw - 8 * S, by + (bh - CH) / 2, right, C_TEXT);
}

static void draw_menu(void)
{
    int rowh = CH + 8 * S, sep = 6 * S;
    int x, y, w, h;
    menu_geom(&x, &y, &w, &h);
    int p = ease_out(menu_prog);
    y += (h + 4 * S) * (1000 - p) / 1000;   // slides up out of the taskbar
    set_clip(0, 0, W, H - TB);
    fill(x - S, y - S, w + 2 * S, h + 2 * S, C_TASK_LINE);
    fill(x, y, w, h, C_MENU);
    int yy = y + 2 * S;
    for (int i = 0; i < nmenu; i++) {
        if (mitems[i].action == MI_SHELL) {
            fill(x + 6 * S, yy + sep / 2, w - 12 * S, S, C_TASK_LINE);
            yy += sep;
        }
        int hov_i = is_hover(x, yy, w, rowh);
        if (i == menu_sel || hov_i)
            fill(x + 2 * S, yy, w - 4 * S, rowh, i == menu_sel ? C_SEL : RGB(44, 52, 78));
        text(x + 2 * CW, yy + 4 * S, mitems[i].label, mitems[i].action >= MI_REBOOT ? C_WARN : C_TEXT);
        add_hot(x, yy, w, rowh, HOT_MENUITEM, i, 0);
        yy += rowh;
    }
    clip_reset();
}

/* ------------------------------------------------------------------ wallpaper */
/* A smooth picture made once per screen size / theme: the theme gradient, a few soft glows and a light sweep, with a little
   noise so the gradient has no visible bands. Windows are drawn over a copy of it. */
static uint32_t *wall;
static uint32_t wall_key[4];

static void wallpaper_ready(void)
{
    uint32_t key[4] = {C_BG_TOP, C_BG_BOT, C_BTN_HI, (uint32_t)W << 16 | (uint32_t)H};
    if (wall && !memcmp(key, wall_key, sizeof key))
        return;
    free(wall);
    wall = malloc((size_t)W * H * sizeof(uint32_t));
    if (!wall) {
        wall = calloc((size_t)W * H, sizeof(uint32_t));
        if (!wall) return;
    }
    memcpy(wall_key, key, sizeof key);
    static const struct { int x, y, r, a; } glow[] = {{82, 20, 60, 120}, {10, 95, 50, 90}, {50, 55, 34, 46}};
    uint32_t seed = 12345;
    for (int y = 0; y < H; y++) {
        uint32_t base = lerp(C_BG_TOP, C_BG_BOT, y, H);
        for (int x = 0; x < W; x++) {
            int add = 0;
            for (int g = 0; g < 3; g++) {
                long dx = (long)x * 100 / W - glow[g].x, dy = (long)y * 100 / H - glow[g].y;
                /* the glows are ellipses that follow the screen shape */
                long d2 = (dx * dx + dy * dy) * 1000 / ((long)glow[g].r * glow[g].r);
                if (d2 < 1000) {
                    long f = 1000 - d2;
                    add += (int)(f * f / 1000 * glow[g].a / 1000);
                }
            }
            /* a diagonal light sweep */
            long band = ((long)x * 100 / W + (long)y * 100 / H) - 105;
            if (band > -30 && band < 30)
                add += (int)((30 - labs(band)) * 30 / 30 / 4);
            seed = seed * 1664525u + 1013904223u;
            int noise = (int)(seed >> 29) - 3;   /* -3..4 */
            uint32_t c = mix(base, lerp(C_BTN_HI, RGB(150, 190, 255), 90, 255), imin(256, add));
            int r = clampi((int)(c >> 16 & 255) + noise / 2, 0, 255), gg = clampi((int)(c >> 8 & 255) + noise / 2, 0, 255), b = clampi((int)(c & 255) + noise / 2, 0, 255);
            wall[(size_t)y * W + x] = RGB(r, gg, b);
        }
    }
}

static void render_region(int x0, int y0, int x1, int y1)
{
    ra_x0 = x0; ra_y0 = y0; ra_x1 = x1; ra_y1 = y1;
    nhots = 0;
    hots_on = 1;
    gx = scene;
    clip_reset();
    wallpaper_ready();
    for (int y = y0; y < y1; y++)
        memcpy(scene + (size_t)y * W + x0, wall + (size_t)y * W + x0, (size_t)(x1 - x0) * sizeof(uint32_t));
    draw_icons();
    int act = top_win();
    for (int i = 0; i < nz; i++) {
        int a = zorder[i];
        if (wins[a].anim)
            draw_window_anim(a, a == act);
        else
            draw_window(a, a == act, 0);
    }
    draw_taskbar();
    if (menu_prog > 0)
        draw_menu();
    if (intro_alpha < 256) {
        clip_reset();
        shade(0, 0, W, H, 256 - intro_alpha);
    }
    draw_tip();
}

/* ------------------------------------------------------------------ mouse cursor */
static const char *cursor_img[] = {
    "X           ", "XX          ", "XoX         ", "XooX        ", "XoooX       ", "XooooX      ",
    "XoooooX     ", "XooooooX    ", "XoooooooX   ", "XooooooooX  ", "XoooooXXXXX ", "XooXooX     ",
    "XoX XooX    ", "XX  XooX    ", "X    XooX   ", "     XooX   ", "      XX    ",
};
#define CUR_W 12
#define CUR_H 17
static int cdx = -1000, cdy = -1000;   // where the cursor is currently drawn in `frame`

static void draw_cursor(int x, int y)
{
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++) {
            char ch = cursor_img[r][c];
            if (ch == ' ')
                continue;
            uint32_t col = ch == 'X' ? RGB(0, 0, 0) : RGB(255, 255, 255);
            for (int yy = 0; yy < S; yy++)
                for (int xx = 0; xx < S; xx++) {
                    int px = x + c * S + xx, py = y + r * S + yy;
                    if (px >= 0 && px < W && py >= 0 && py < H)
                        frame[(size_t)py * W + px] = col;
                }
        }
}

static void restore_rect(int x, int y, int w, int h)   // frame <- scene
{
    int x0 = imax(x, 0), y0 = imax(y, 0), x1 = imin(x + w, W), y1 = imin(y + h, H);
    for (int yy = y0; yy < y1; yy++)
        memcpy(frame + (size_t)yy * W + x0, scene + (size_t)yy * W + x0, (size_t)(x1 - x0) * sizeof(uint32_t));
}

/* ------------------------------------------------------------------ output backends */
static long present_px;   // pixels copied to the screen (for the benchmark)

#ifndef RGUI_TEST
static int fbfd = -1;
static uint8_t *fbmem;
static size_t fbsize;
static int fb_stride, fb_bpp, fb_fast;
static int roff, goff, boff, rlen, glen, blen;

static int fb_open(void)
{
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    fbfd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fbfd < 0) {
        perror("rgui: /dev/fb0");
        return -1;
    }
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0 || ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) {
        perror("rgui: framebuffer info");
        return -1;
    }
    if (vi.bits_per_pixel != 16 && vi.bits_per_pixel != 24 && vi.bits_per_pixel != 32) {
        fprintf(stderr, "rgui: unsupported framebuffer depth %u bpp\n", vi.bits_per_pixel);
        return -1;
    }
    W = (int)vi.xres;
    H = (int)vi.yres;
    fb_bpp = (int)vi.bits_per_pixel / 8;
    fb_stride = (int)fi.line_length;
    roff = (int)vi.red.offset; rlen = (int)vi.red.length;
    goff = (int)vi.green.offset; glen = (int)vi.green.length;
    boff = (int)vi.blue.offset; blen = (int)vi.blue.length;
    fb_fast = fb_bpp == 4 && rlen == 8 && glen == 8 && blen == 8 && roff == 16 && goff == 8 && boff == 0;
    fbsize = fi.smem_len ? fi.smem_len : (size_t)fb_stride * vi.yres_virtual;
    void *m = mmap(NULL, fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (m == MAP_FAILED) {
        perror("rgui: mmap framebuffer");
        return -1;
    }
    fbmem = (uint8_t *)m + (size_t)vi.yoffset * fb_stride + (size_t)vi.xoffset * fb_bpp;
    return 0;
}

static void present(int x, int y, int w, int h)
{
    int x0 = imax(x, 0), y0 = imax(y, 0), x1 = imin(x + w, W), y1 = imin(y + h, H);
    if (!fbmem || x1 <= x0 || y1 <= y0)
        return;
    present_px += (long)(x1 - x0) * (y1 - y0);
    for (int yy = y0; yy < y1; yy++) {
        const uint32_t *src = frame + (size_t)yy * W;
        uint8_t *dst = fbmem + (size_t)yy * fb_stride;
        if (fb_fast) {
            memcpy(dst + x0 * 4, src + x0, (size_t)(x1 - x0) * 4);
            continue;
        }
        for (int xx = x0; xx < x1; xx++) {
            uint32_t c = src[xx];
            uint32_t v = (((c >> 16 & 255) >> (8 - rlen)) << roff) | (((c >> 8 & 255) >> (8 - glen)) << goff) |
                         (((c & 255) >> (8 - blen)) << boff);
            uint8_t *p = dst + xx * fb_bpp;
            for (int b = 0; b < fb_bpp; b++)
                p[b] = (uint8_t)(v >> (8 * b));
        }
    }
}
#else
static void present(int x, int y, int w, int h)
{
    int x0 = imax(x, 0), y0 = imax(y, 0), x1 = imin(x + w, W), y1 = imin(y + h, H);
    if (x1 > x0 && y1 > y0)
        present_px += (long)(x1 - x0) * (y1 - y0);
}
#endif

#ifdef RGUI_TEST
static int verify_on;
static char dbg_line[256];
static long verify_fail;
static uint32_t *scene2;
#endif

/* ------------------------------------------------------------------ tooltips */
/* Hover a button for a moment and a small label says what it does. The text is copied; it is drawn last, above everything. */
#define TIP_DELAY_MS 450
static const char *hov_tip;
static long hov_t0;
static int tip_on, tip_x, tip_y, tip_w, tip_h;
static char tip_text[160];

static void tip_hide(void)
{
    if (tip_on) {
        tip_on = 0;
        damage(tip_x, tip_y, tip_w + 4 * S, tip_h + 4 * S);
    }
}

static void tip_show(void)
{
    snprintf(tip_text, sizeof tip_text, "%s", hov_tip);
    int n = (int)strlen(tip_text);
    tip_w = n * CW + 12 * S;
    tip_h = CH + 8 * S;
    tip_x = clampi(cur_x + 10 * S, 2, imax(2, W - tip_w - 2));
    tip_y = cur_y + 22 * S;
    if (tip_y + tip_h > H - 2)
        tip_y = cur_y - tip_h - 4 * S;
    tip_on = 1;
    damage(tip_x, tip_y, tip_w + 4 * S, tip_h + 4 * S);
}

static void draw_tip(void)
{
    if (!tip_on)
        return;
    clip_reset();
    fill_round(tip_x + 2 * S, tip_y + 2 * S, tip_w, tip_h, 4 * S, RGB(8, 10, 16), RGB(8, 10, 16));
    shade(tip_x + 2 * S, tip_y + 2 * S, tip_w, tip_h, 90);
    fill_round(tip_x, tip_y, tip_w, tip_h, 4 * S, RGB(255, 246, 204), RGB(240, 226, 170));
    text(tip_x + 6 * S, tip_y + 4 * S, tip_text, RGB(40, 36, 20));
}

static void update_hover(void)
{
    struct hot h;
    struct hot none = {0, 0, 0, 0, -1, 0, 0};
    if (drag_win >= 0 || !pointer_visible) {
        h = none;
    } else if (!hit(cur_x, cur_y, &h) || (h.flags & HF_NOHOVER) || h.id == HOT_WINBODY || h.id == HOT_TITLE) {
        h = none;
    }
    if (h.id == hov.id && h.x == hov.x && h.y == hov.y && h.w == hov.w && h.h == hov.h) {
        hov_tip = h.id >= 0 ? h.tip : NULL;
        return;
    }
    tip_hide();
    hov_tip = h.id >= 0 ? h.tip : NULL;
    hov_t0 = now_ms();
    if (hov.id >= 0)
        damage(hov.x, hov.y, hov.w, hov.h);
    if (h.id >= 0)
        damage(h.x, h.y, h.w, h.h);
    hov = h;
}


static int frame_pass(void)
{
    if (hov.id == 0 && hov.w == 0)
        hov.id = -1;   // first call: nothing hovered
    int cw = CUR_W * S, chh = CUR_H * S;
    int cursor_moved = pointer_visible ? (cdx != cur_x || cdy != cur_y) : cdx > -1000;
    if (pointer_visible && cursor_moved)
        update_hover();
    int have_dmg = dm_x1 > dm_x0;
    if (!cursor_moved && !have_dmg)
        return 0;
    int had_cursor = cdx > -1000;
    int ox = cdx, oy = cdy;
    if (had_cursor)
        restore_rect(ox, oy, cw, chh);
    int rx = dm_x0, ry = dm_y0, rw = dm_x1 - dm_x0, rh = dm_y1 - dm_y0;
    if (have_dmg) {
        dm_x0 = dm_y0 = dm_x1 = dm_y1 = 0;
        render_region(rx, ry, rx + rw, ry + rh);
        for (int yy = ry; yy < ry + rh; yy++)
            memcpy(frame + (size_t)yy * W + rx, scene + (size_t)yy * W + rx, (size_t)rw * sizeof(uint32_t));
        // the redraw may have moved things under the pointer
        if (pointer_visible)
            update_hover();
    }
    if (pointer_visible) {
        draw_cursor(cur_x, cur_y);
        cdx = cur_x;
        cdy = cur_y;
    } else {
        cdx = cdy = -1000;
    }
    present_px = 0;
    if (have_dmg)
        present(rx, ry, rw, rh);
    if (had_cursor && (ox != cdx || oy != cdy || !pointer_visible))
        present(ox, oy, cw, chh);
    if (pointer_visible && (cdx != ox || cdy != oy || !had_cursor))
        present(cdx, cdy, cw, chh);
    return have_dmg;
}

static void frame_update(void)
{
    int rendered = 0;
    for (int i = 0; i < 4; i++) {
        rendered |= frame_pass();
        if (dm_x1 <= dm_x0)
            break;   // hover changes caused by a redraw are drawn right away, not at the next input event
    }
#ifdef RGUI_TEST
    if (verify_on && rendered) {
        // a full redraw must look exactly like what the partial redraws built up
        uint32_t *keep = scene;
        int nh = nhots;
        struct hot *hs = malloc(sizeof hots);
        memcpy(hs, hots, sizeof hots);
        scene = scene2;
        render_region(0, 0, W, H);
        scene = keep;
        long bad = 0;
        int bx0 = W, by0 = H, bx1 = 0, by1 = 0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                if (scene[(size_t)y * W + x] != scene2[(size_t)y * W + x]) {
                    bad++;
                    bx0 = imin(bx0, x); by0 = imin(by0, y); bx1 = imax(bx1, x); by1 = imax(by1, y);
                }
        if (bad) {
            verify_fail++;
            fprintf(stderr, "VERIFY FAIL [%s]: %ld pixels differ in (%d,%d)-(%d,%d)\n", dbg_line, bad, bx0, by0, bx1, by1);
            if (getenv("RGUI_VERIFY_DUMP") && verify_fail == 1) {
                for (int k = 0; k < 2; k++) {
                    FILE *df = fopen(k ? "/tmp/vd-full.ppm" : "/tmp/vd-part.ppm", "wb");
                    fprintf(df, "P6\n%d %d\n255\n", W, H);
                    uint32_t *src = k ? scene2 : scene;
                    for (int i = 0; i < W * H; i++) {
                        unsigned char px[3] = {(unsigned char)(src[i] >> 16), (unsigned char)(src[i] >> 8), (unsigned char)src[i]};
                        fwrite(px, 1, 3, df);
                    }
                    fclose(df);
                }
            }
            memcpy(scene, scene2, (size_t)W * H * sizeof(uint32_t));   // resync so one miss is reported once
            memcpy(frame, scene, (size_t)W * H * sizeof(uint32_t));
        }
        memcpy(hots, hs, sizeof hots);
        nhots = nh;
        free(hs);
    }
#endif
}

/* ------------------------------------------------------------------ timers: animations and app ticks */
static long last_tick_ms;
static int last_min = -1;

static int anim_busy;
static long last_blink_ms;

// The text caret of the focused editor blinks: repaint just its few pixels.
static void caret_damage(void)
{
    int a = top_win(), x, y, w, h;
    if (a == APP_NOTES) {
        ed_caret_rect(&note_ed, &x, &y, &w, &h);
        damage(x, y, w, h);
    } else if (a == APP_CODE) {
        if (focus_in && py_pid > 0)
            damage_win(APP_CODE);   // the input line's caret
        else {
            ed_caret_rect(&code_ed, &x, &y, &w, &h);
            damage(x, y, w, h);
        }
    } else if (a == APP_NET) {
        if (wprompt)
            damage_win(APP_NET);
    } else if (a == APP_BROWSER) {
        if (bfocus)
            damage_win(APP_BROWSER);
    } else if (a == APP_FILES) {
        if (fprompt)
            damage_win(APP_FILES);
    } else if (a == APP_PAINT) {
        if (pprompt)
            damage_win(APP_PAINT);
    }
}

static void tick_all(long now)
{
    long dt = last_tick_ms ? now - last_tick_ms : 0;
    last_tick_ms = now;
    anim_busy = 0;
    if (intro_alpha < 256) {
        int p = clampi((int)((now - intro_t0) * 1000 / INTRO_MS), 0, 1000);
        intro_alpha = p >= 1000 ? 256 : imax(8, ease_out(p) * 256 / 1000);
        damage_all();
        anim_busy = 1;
    }
    for (int i = nz - 1; i >= 0; i--) {
        int a = zorder[i];
        struct win *w = &wins[a];
        if (!w->anim)
            continue;
        int dur = w->anim == 1 ? OPEN_MS : CLOSE_MS;
        if (now - w->t0 >= dur) {
            if (w->anim == 2) {
                remove_window(a);
                continue;
            }
            w->anim = 0;
            damage_win(a);
        } else {
            damage_win(a);
            anim_busy = 1;
        }
    }
    int target = menu_open ? 1000 : 0;
    if (menu_prog != target) {
        int step = (int)(dt * 1000 / MENU_MS);
        if (step < 1)
            step = 1;
        menu_prog = menu_prog < target ? imin(target, menu_prog + step) : imax(target, menu_prog - step);
        int x, y, w, h;
        menu_geom(&x, &y, &w, &h);
        damage(x - 2 * S, y - 2 * S, w + 4 * S, h + 4 * S + 6 * S);
        anim_busy = menu_prog != target;
    }
    if (hov_tip && hov_tip[0] && !tip_on && pointer_visible && now - hov_t0 >= TIP_DELAY_MS)
        tip_show();
    if (now - last_blink_ms >= 530) {
        last_blink_ms = now;
        blink ^= 1;
        caret_damage();
    }
    for (int a = 0; a < NAPPS; a++)
        if (wins[a].open && apps[a].tick && apps[a].tickms && now >= next_tick[a]) {
            next_tick[a] = now + apps[a].tickms;
            apps[a].tick(now);
        }
    time_t tt = wall_time();
    struct tm tm;
    gmtime_r(&tt, &tm);
    if (tm.tm_min != last_min) {
        last_min = tm.tm_min;
        damage(W - 36 * CW, H - TB, 36 * CW, TB);
    }
}

// How long the main loop may sleep before something needs to happen (ms).
static int next_wakeup(long now) __attribute__((unused));
static int next_wakeup(long now)
{
    int t = 1000;
    if (anim_busy)
        t = 8;
    {
        long d = last_blink_ms + 530 - now;
        t = imin(t, (int)imax(1, (int)d));
    }
    if (hov_tip && hov_tip[0] && !tip_on)
        t = imin(t, (int)imax(1, (int)(hov_t0 + TIP_DELAY_MS - now)));
    for (int a = 0; a < NAPPS; a++)
        if (wins[a].open && apps[a].tick && apps[a].tickms) {
            long d = next_tick[a] - now;
            t = imin(t, (int)imax(1, (int)d));
        }
    time_t tt = time(NULL);
    t = imin(t, (int)(61 - tt % 60) * 1000);
    return imax(t, 1);
}

/* ------------------------------------------------------------------ setup */
static void init_metrics(void)
{
    S = (W >= 1700 || H >= 1000) ? 2 : 1;
    CW = 8 * S;
    CH = 16 * S;
    BD = S;
    TH = CH + 6 * S;
    BTNH = CH + 6 * S;
    TB = CH + 14 * S;
}

static void place_window(int a)
{
    struct win *w = &wins[a];
    static int placed;
    w->w = imin(apps[a].gw * S, W - 8 * S);
    w->h = imin(apps[a].gh * S, H - TB - 8 * S);
    int k = placed++ % 6;
    w->x = clampi((90 + k * 30) * S, 0, W - w->w);
    w->y = clampi((24 + k * 26) * S, 0, H - TB - w->h);
}

#ifndef RGUI_TEST
static void stop_signal(int sig)
{
    (void)sig;
    running = 0;
}

static struct termios orig_tio;
static int have_tio, ttyfd = -1;

static void tty_restore(void)
{
    if (ttyfd >= 0) {
        ioctl(ttyfd, KDSETMODE, KD_TEXT);
        close(ttyfd);
        ttyfd = -1;
    }
    if (have_tio) {
        tcsetattr(0, TCSANOW, &orig_tio);
        tcflush(0, TCIFLUSH);
        have_tio = 0;
    }
}

static void tty_setup(void)
{
    ttyfd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
    if (ttyfd >= 0)
        ioctl(ttyfd, KDSETMODE, KD_GRAPHICS);   // stop the text console drawing over us
    if (isatty(0) && tcgetattr(0, &orig_tio) == 0) {
        struct termios raw = orig_tio;
        cfmakeraw(&raw);
        tcsetattr(0, TCSANOW, &raw);
        have_tio = 1;
    }
    atexit(tty_restore);
}
#endif

static void start_up_state(void)
{
    const char *h = getenv("HOME");
    if (h && *h)
        snprintf(home, sizeof home, "%s", h);
    const char *p = getenv("RYBIKOS_PERSIST");
    persistent = p && p[0] == '1';
    anim_on = 1;
    settings_load();
    if (getenv("RGUI_NO_ANIM"))
        anim_on = 0;
    hov.id = -1;
    init_keymap();
    init_metrics();
    apps_init();
    init_menu();
    for (int a = 0; a < NAPPS; a++)
        place_window(a);
    code_samples();
    notes_startup();
    open_window(APP_ABOUT);
    intro_t0 = now_ms();
    intro_alpha = anim_on ? 8 : 256;
    damage_all();
}

#ifndef RGUI_TEST
int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = stop_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (fb_open() < 0) {
        fprintf(stderr, "rgui: no usable framebuffer (is the screen driver in the kernel?)\n");
        return EX_NOFB;
    }
    scene = calloc((size_t)W * H, sizeof(uint32_t));
    frame = calloc((size_t)W * H, sizeof(uint32_t));
    if (!scene || !frame) {
        fprintf(stderr, "rgui: out of memory\n");
        return 1;
    }
    start_up_state();
    cur_x = W / 2;
    cur_y = H / 2;
    tty_setup();
    scan_devices();

    long last_scan = now_ms();
    while (running) {
        frame_update();
        struct pollfd pf[32 + MAX_EXT];
        int map[32 + MAX_EXT], n = 0;
        for (int i = 0; i < 32; i++)
            if (devs[i].fd > 0) {
                pf[n].fd = devs[i].fd;
                pf[n].events = POLLIN;
                map[n++] = i;
            }
        int ndev = n;
        for (int i = 0; i < MAX_EXT; i++)
            if (ext[i].fd) {
                pf[n].fd = ext[i].fd;
                pf[n].events = POLLIN;
                map[n++] = 100 + i;
            }
        int pr = poll(pf, n, next_wakeup(now_ms()));
        if (pr > 0) {
            for (int k = 0; k < n; k++) {
                if (k >= ndev) {
                    int i = map[k] - 100;
                    if ((pf[k].revents & (POLLIN | POLLHUP | POLLERR)) && ext[i].fd == pf[k].fd && ext[i].cb)
                        ext[i].cb(pf[k].fd);
                    continue;
                }
                if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    close(devs[map[k]].fd);
                    memset(&devs[map[k]], 0, sizeof devs[0]);
                    last_scan = 0;   // rescan soon
                    continue;
                }
                if (!(pf[k].revents & POLLIN))
                    continue;
                struct input_event ev[64];
                ssize_t r = read(pf[k].fd, ev, sizeof ev);
                if (r < 0 && errno != EAGAIN && errno != EINTR) {
                    close(devs[map[k]].fd);
                    memset(&devs[map[k]], 0, sizeof devs[0]);
                    continue;
                }
                for (int i = 0; i < (int)(r / (ssize_t)sizeof ev[0]); i++)
                    handle_event(&devs[map[k]], &ev[i]);
            }
        }
        long t = now_ms();
        if (t - last_scan > 3000) {
            scan_devices();   // picks up USB keyboards/mice plugged in later
            last_scan = t;
        }
        tick_all(t);
    }
    for (int a = 0; a < NAPPS; a++)
        if (wins[a].open && apps[a].on_close)
            apps[a].on_close();
    tty_restore();
    return exit_code;
}
#else
/* ------------------------------------------------------------------ headless test build */
// Usage: RGUI_TEST_SIZE=1024x768 [RGUI_NO_ANIM=1] [RGUI_VERIFY=1] ./rgui-test script.txt
// Script commands: text STR | key NAME | ctrl NAME | alt NAME | shift NAME | moveto X Y | click | rclick | press |
//                  release | drag X1 Y1 X2 Y2 | wheel N | wait MS | open APP | shot FILE.ppm | bench NAME | quit
static int keyname(const char *n)
{
    static const struct { const char *n; int c; } t[] = {
        {"enter", KEY_ENTER}, {"backspace", KEY_BACKSPACE}, {"delete", KEY_DELETE}, {"left", KEY_LEFT},
        {"right", KEY_RIGHT}, {"up", KEY_UP}, {"down", KEY_DOWN}, {"home", KEY_HOME}, {"end", KEY_END},
        {"tab", KEY_TAB}, {"esc", KEY_ESC}, {"f1", KEY_F1}, {"f2", KEY_F2}, {"f12", KEY_F12}, {"pgup", KEY_PAGEUP},
        {"pgdn", KEY_PAGEDOWN}, {"f4", KEY_F4}, {"f5", KEY_F5}, {"space", KEY_SPACE},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!strcmp(n, t[i].n))
            return t[i].c;
    if (strlen(n) == 1)
        for (int c = 0; c < 256; c++)
            if (kmap[0][c] == n[0])
                return c;
    return -1;
}

static void tap_key(int code)
{
    on_key(code, 1);
    on_key(code, 0);
}

static void type_char(char ch)
{
    if (ch == '\n') { tap_key(KEY_ENTER); return; }
    for (int c = 0; c < 256; c++)
        for (int sh = 0; sh < 2; sh++)
            if (kmap[sh][c] == ch) {
                if (sh) on_key(KEY_LEFTSHIFT, 1);
                tap_key(c);
                if (sh) on_key(KEY_LEFTSHIFT, 0);
                return;
            }
}

static void shot(const char *file)
{
    frame_update();
    FILE *f = fopen(file, "wb");
    if (!f) { perror(file); return; }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; i++) {
        unsigned char px[3] = {(unsigned char)(frame[i] >> 16), (unsigned char)(frame[i] >> 8), (unsigned char)frame[i]};
        fwrite(px, 1, 3, f);
    }
    fclose(f);
}

static int app_by_name(const char *n)
{
    for (int a = 0; a < NAPPS; a++)
        if (!strcasecmp(n, apps[a].name))
            return a;
    return -1;
}

// advance virtual time, letting children (python, rfetch) run in real time
static void wait_ms(int ms)
{
    for (int t = 0; t < ms; t += 10) {
        vnow += 10;
        struct pollfd pf[MAX_EXT];
        int map[MAX_EXT], n = 0;
        for (int i = 0; i < MAX_EXT; i++)
            if (ext[i].fd) {
                pf[n].fd = ext[i].fd;
                pf[n].events = POLLIN;
                map[n++] = i;
            }
        int pr = poll(pf, n, 10);
        if (pr > 0)
            for (int k = 0; k < n; k++)
                if ((pf[k].revents & (POLLIN | POLLHUP | POLLERR)) && ext[map[k]].fd == pf[k].fd && ext[map[k]].cb)
                    ext[map[k]].cb(pf[k].fd);
        tick_all(vnow);
        frame_update();
    }
}

static void bench(const char *name)
{
    long t0 = real_us(), px = 0;
    int n = 0;
    if (!strcmp(name, "cursor")) {
        for (int i = 0; i < 200; i++) {
            move_cursor(i & 1 ? 7 : -7, i & 2 ? 3 : -3);
            frame_update();
            px += present_px;
            n++;
        }
    } else if (!strcmp(name, "type")) {
        for (int i = 0; i < 100; i++) {
            type_char('a' + i % 26);
            frame_update();
            px += present_px;
            n++;
        }
    } else if (!strcmp(name, "drag")) {
        struct win *w = &wins[top_win()];
        move_cursor(w->x + 30 - cur_x, w->y + BD + TH / 2 - cur_y);
        frame_update();
        on_button(1, 1);
        for (int i = 0; i < 100; i++) {
            move_cursor(i & 1 ? 9 : -5, i & 1 ? 4 : -2);
            frame_update();
            px += present_px;
            n++;
        }
        on_button(1, 0);
    }
    long us = real_us() - t0;
    if (n)
        printf("bench %-7s %3d frames  %6.3f ms/frame  %8ld px/frame (%.1f%% of screen)\n", name, n, us / 1000.0 / n,
               px / n, 100.0 * (px / n) / ((double)W * H));
}

int main(int argc, char **argv)
{
    const char *sz = getenv("RGUI_TEST_SIZE");
    if (!sz || sscanf(sz, "%dx%d", &W, &H) != 2) { W = 1024; H = 768; }
    scene = calloc((size_t)W * H, sizeof(uint32_t));
    frame = calloc((size_t)W * H, sizeof(uint32_t));
    scene2 = calloc((size_t)W * H, sizeof(uint32_t));
    signal(SIGPIPE, SIG_IGN);
    verify_on = getenv("RGUI_VERIFY") != NULL;
    start_up_state();
    pointer_visible = 1;
    cur_x = W / 2;
    cur_y = H / 2;
    if (argc < 2) { fprintf(stderr, "usage: %s script\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "r");
    if (!f) { perror(argv[1]); return 1; }
    char line[1024];
    while (running && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        snprintf(dbg_line, sizeof dbg_line, "%.250s", line);
        char *arg = strchr(line, ' ');
        if (arg) *arg++ = 0; else arg = line + strlen(line);
        int a, b, c, d;
        char nm[32];
        if (!strcmp(line, "text")) { for (char *p = arg; *p; p++) type_char(*p); frame_update(); }
        else if (!strcmp(line, "key")) { int k = keyname(arg); if (k < 0) fprintf(stderr, "unknown key %s\n", arg); else tap_key(k); frame_update(); }
        else if (!strcmp(line, "ctrl") || !strcmp(line, "alt") || !strcmp(line, "shift")) {
            int mod = line[0] == 'c' ? KEY_LEFTCTRL : line[0] == 'a' ? KEY_LEFTALT : KEY_LEFTSHIFT, k = keyname(arg);
            on_key(mod, 1); if (k >= 0) tap_key(k); on_key(mod, 0);
            frame_update();
        }
        else if (!strcmp(line, "moveto") && sscanf(arg, "%d %d", &a, &b) == 2) { frame_update(); move_cursor(a - cur_x, b - cur_y); frame_update(); }
        else if (!strcmp(line, "clickhot") && sscanf(arg, "%31s %d", nm, &b) == 2) {   /* clickhot Files 11: click that button */
            int k = app_by_name(nm), found = 0;
            frame_update();
            for (int i = nhots - 1; i >= 0 && k >= 0; i--)
                if (hots[i].id == HOT_APP && hots[i].arg == ((k << 16) | b)) {
                    move_cursor(hots[i].x + hots[i].w / 2 - cur_x, hots[i].y + hots[i].h / 2 - cur_y);
                    frame_update();
                    on_button(1, 1); on_button(1, 0); frame_update();
                    found = 1;
                    break;
                }
            if (!found) fprintf(stderr, "clickhot: no %s button %d\n", nm, b);
        }
        else if (!strcmp(line, "click")) { frame_update(); on_button(1, 1); on_button(1, 0); frame_update(); }
        else if (!strcmp(line, "rclick")) { frame_update(); on_button(3, 1); on_button(3, 0); frame_update(); }
        else if (!strcmp(line, "press")) { frame_update(); on_button(1, 1); }
        else if (!strcmp(line, "release")) { on_button(1, 0); frame_update(); }
        else if (!strcmp(line, "wheel")) { on_wheel(atoi(arg)); frame_update(); }
        else if (!strcmp(line, "wait")) wait_ms(atoi(arg));
        else if (!strcmp(line, "open")) { int k = app_by_name(arg); if (k < 0) fprintf(stderr, "unknown app %s\n", arg); else { open_window(k); frame_update(); } }
        else if (!strcmp(line, "drag") && sscanf(arg, "%d %d %d %d", &a, &b, &c, &d) == 4) {
            frame_update(); move_cursor(a - cur_x, b - cur_y); on_button(1, 1);
            for (int i = 1; i <= 5; i++) { move_cursor(a + (c - a) * i / 5 - cur_x, b + (d - b) * i / 5 - cur_y); frame_update(); }
            on_button(1, 0);
            frame_update();
        }
        else if (!strcmp(line, "shot")) shot(arg);
        else if (!strcmp(line, "textcheck")) {
            snprintf(tc_label, sizeof tc_label, "%s", arg);
            uint32_t *keep = scene;
            int nh = nhots;
            struct hot *hs = malloc(sizeof hots);
            memcpy(hs, hots, sizeof hots);
            scene = scene2;
            ntcb = 0;
            tc_on = 1;
            render_region(0, 0, W, H);
            tc_on = 0;
            scene = keep;
            memcpy(hots, hs, sizeof hots);
            nhots = nh;
            free(hs);
        }
        else if (!strcmp(line, "bench")) bench(arg);
        else if (!strcmp(line, "quit")) running = 0;
        else if (line[0] && line[0] != '#') fprintf(stderr, "bad script line: %s %s\n", line, arg);
        tick_all(vnow);
    }
    fclose(f);
    for (int a2 = 0; a2 < NAPPS; a2++)
        if (wins[a2].open && apps[a2].on_close)
            apps[a2].on_close();
    fprintf(stderr, "textcheck_issues=%d\n", tc_issues);
    printf("exit_code=%d verify_failures=%ld\n", exit_code, verify_fail);
    return verify_fail ? 99 : exit_code;
}
#endif
