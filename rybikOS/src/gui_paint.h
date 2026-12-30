/* gui_paint.h - Paint (included by rgui.c).
   A 560x340 canvas: pen, eraser, line, rectangle, oval, fill, 16 colors, undo, BMP save/open
   (24-bit BMP files in ~/Pictures). Right click picks the color under the pointer. */

#define PW 560
#define PH 340
#define PUNDO 12

static uint32_t *pcan, *psnap, *pundo[PUNDO];
static int pundo_n, pundo_top;               /* ring: pundo_n valid entries, newest at pundo_top-1 */
static int ptool, psize = 3, pfilled, pdown;
static uint32_t pcol = RGB(0, 0, 0);
static int pub_x, pub_y, pub_w, pub_h;      /* where the Undo button is (set by the last draw) */
static int pcx, pcy;                         /* screen position of the canvas (set by the last draw) */
static int pax, pay, plx, ply;               /* stroke start and last point (canvas coordinates) */
static int pmod;
static char pmsg[160], ppath[300];
static int pprompt;                          /* 0 none, 1 save, 2 open */
static char pbuf[100];
static int plen, pfresh;

enum { PT_PEN, PT_LINE, PT_RECT, PT_OVAL, PT_FILL, PT_ERASE, NPT };
static const char *const ptool_names[NPT] = {"Pen", "Line", "Rect", "Oval", "Fill", "Eraser"};
enum { PS_CANVAS = 1, PS_UNDO, PS_CLEAR, PS_OPEN, PS_SAVE, PS_SMALLER, PS_BIGGER, PS_SOLID, PS_TOOL = 20, PS_COL = 40 };

static const uint32_t ppalette[16] = {
    RGB(0, 0, 0),       RGB(90, 90, 100),   RGB(170, 172, 180), RGB(255, 255, 255),
    RGB(220, 40, 40),   RGB(240, 140, 30),  RGB(245, 215, 40),  RGB(150, 210, 50),
    RGB(40, 160, 70),   RGB(30, 170, 160),  RGB(60, 190, 240),  RGB(40, 90, 220),
    RGB(120, 60, 200),  RGB(215, 60, 180),  RGB(250, 150, 170), RGB(130, 80, 40),
};
static const int psizes[] = {1, 2, 3, 5, 8, 12, 20};
#define NPSIZES ((int)(sizeof psizes / sizeof psizes[0]))

static int paint_ready(void)
{
    if (pcan)
        return 1;
    pcan = malloc((size_t)PW * PH * sizeof *pcan);
    psnap = malloc((size_t)PW * PH * sizeof *psnap);
    if (!pcan || !psnap) {
        free(pcan); free(psnap);
        pcan = psnap = NULL;
        return 0;
    }
    for (int i = 0; i < PW * PH; i++)
        pcan[i] = RGB(255, 255, 255);
    return 1;
}

static void pmsg_set(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void pmsg_set(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(pmsg, sizeof pmsg, fmt, ap);
    va_end(ap);
}

/* ---- undo */
static void paint_undo_button_changed(void) { damage(pub_x, pub_y, pub_w, pub_h); }

static void paint_push(void)
{
    if (!pcan)
        return;
    if (!pundo[pundo_top]) {
        pundo[pundo_top] = malloc((size_t)PW * PH * sizeof **pundo);
        if (!pundo[pundo_top])
            return;
    }
    memcpy(pundo[pundo_top], pcan, (size_t)PW * PH * sizeof *pcan);
    pundo_top = (pundo_top + 1) % PUNDO;
    if (pundo_n < PUNDO)
        pundo_n++;
    paint_undo_button_changed();
}

static void paint_damage_all(void)
{
    damage(pcx, pcy, PW * S, PH * S);
}

static void paint_undo(void)
{
    if (!pcan || pundo_n == 0) {
        pmsg_set("Nothing to undo.");
        damage_win(APP_PAINT);
        return;
    }
    pundo_top = (pundo_top + PUNDO - 1) % PUNDO;
    pundo_n--;
    memcpy(pcan, pundo[pundo_top], (size_t)PW * PH * sizeof *pcan);
    pmod = 1;
    pmsg[0] = 0;
    damage_win(APP_PAINT);
    paint_undo_button_changed();
}

/* ---- drawing primitives (canvas coordinates) */
static void pput(int x, int y, uint32_t c)
{
    if (x >= 0 && y >= 0 && x < PW && y < PH)
        pcan[y * PW + x] = c;
}

static void pdisc(int x, int y, int size, uint32_t c)
{
    if (size <= 1) {
        pput(x, y, c);
        return;
    }
    int r2 = size * size / 4;
    int lo = -(size - 1) / 2, hi = size / 2;
    for (int dy = lo; dy <= hi; dy++)
        for (int dx = lo; dx <= hi; dx++)
            if (dx * dx + dy * dy <= r2 + size / 2)
                pput(x + dx, y + dy, c);
}

static void pline(int x0, int y0, int x1, int y1, int size, uint32_t c)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        pdisc(x0, y0, size, c);
        if (x0 == x1 && y0 == y1)
            break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void prect(int x0, int y0, int x1, int y1, int size, uint32_t c, int filled)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (filled) {
        for (int y = imax(y0, 0); y <= imin(y1, PH - 1); y++)
            for (int x = imax(x0, 0); x <= imin(x1, PW - 1); x++)
                pcan[y * PW + x] = c;
        return;
    }
    pline(x0, y0, x1, y0, size, c);
    pline(x1, y0, x1, y1, size, c);
    pline(x1, y1, x0, y1, size, c);
    pline(x0, y1, x0, y0, size, c);
}

static void poval(int x0, int y0, int x1, int y1, int size, uint32_t c, int filled)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    double cx = (x0 + x1) / 2.0, cy = (y0 + y1) / 2.0, rx = (x1 - x0) / 2.0, ry = (y1 - y0) / 2.0;
    if (filled) {
        for (int y = imax(y0, 0); y <= imin(y1, PH - 1); y++) {
            double t = ry > 0 ? (y - cy) / ry : 0;
            double w = rx * sqrt(imax(0, (int)((1 - t * t) * 1e6)) / 1e6);
            for (int x = imax((int)(cx - w + 0.5), 0); x <= imin((int)(cx + w), PW - 1); x++)
                pcan[y * PW + x] = c;
        }
        return;
    }
    int steps = 8 + 4 * (int)(rx + ry);
    int lx = (int)(cx + rx), ly = (int)cy;
    for (int i = 1; i <= steps; i++) {
        double a = 6.283185307179586 * i / steps;
        int nx = (int)lround(cx + rx * cos(a)), ny = (int)lround(cy + ry * sin(a));
        pline(lx, ly, nx, ny, size, c);
        lx = nx; ly = ny;
    }
}

static void pflood(int x, int y, uint32_t c)
{
    if (x < 0 || y < 0 || x >= PW || y >= PH)
        return;
    uint32_t old = pcan[y * PW + x];
    if (old == c)
        return;
    size_t cap = 1024, n = 0;
    int *st = malloc(cap * 2 * sizeof *st);
    if (!st)
        return;
    st[0] = x; st[1] = y; n = 1;
    while (n) {
        n--;
        int sx = st[n * 2], sy = st[n * 2 + 1];
        if (pcan[sy * PW + sx] != old)
            continue;
        int l = sx, r = sx;
        while (l > 0 && pcan[sy * PW + l - 1] == old) l--;
        while (r < PW - 1 && pcan[sy * PW + r + 1] == old) r++;
        for (int i = l; i <= r; i++)
            pcan[sy * PW + i] = c;
        for (int dir = -1; dir <= 1; dir += 2) {
            int ny = sy + dir;
            if (ny < 0 || ny >= PH)
                continue;
            int in = 0;
            for (int i = l; i <= r; i++) {
                int match = pcan[ny * PW + i] == old;
                if (match && !in) {
                    if (n + 1 > cap) {
                        cap *= 2;
                        int *ns = realloc(st, cap * 2 * sizeof *st);
                        if (!ns) { free(st); return; }
                        st = ns;
                    }
                    st[n * 2] = i; st[n * 2 + 1] = ny; n++;
                }
                in = match;
            }
        }
    }
    free(st);
}

/* ---- screen <-> canvas */
static void paint_pt(int x, int y, int *px, int *py)
{
    *px = clampi((x - pcx) / S, 0, PW - 1);
    *py = clampi((y - pcy) / S, 0, PH - 1);
}

static void paint_damage_box(int x0, int y0, int x1, int y1, int pad)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    x0 = imax(0, x0 - pad); y0 = imax(0, y0 - pad);
    x1 = imin(PW - 1, x1 + pad); y1 = imin(PH - 1, y1 + pad);
    damage(pcx + x0 * S, pcy + y0 * S, (x1 - x0 + 1) * S, (y1 - y0 + 1) * S);
}

static void paint_shape(int x1, int y1)
{
    memcpy(pcan, psnap, (size_t)PW * PH * sizeof *pcan);
    if (ptool == PT_LINE)
        pline(pax, pay, x1, y1, psize, pcol);
    else if (ptool == PT_RECT)
        prect(pax, pay, x1, y1, psize, pcol, pfilled);
    else if (ptool == PT_OVAL)
        poval(pax, pay, x1, y1, psize, pcol, pfilled);
}

static void paint_drag(int x, int y)
{
    if (!pdown || !pcan)
        return;
    int px, py;
    paint_pt(x, y, &px, &py);
    if (px == plx && py == ply)
        return;
    if (ptool == PT_PEN || ptool == PT_ERASE) {
        pline(plx, ply, px, py, psize, ptool == PT_ERASE ? RGB(255, 255, 255) : pcol);
        paint_damage_box(plx, ply, px, py, psize);
    } else {
        paint_damage_box(pax, pay, plx, ply, psize + 1);
        paint_damage_box(pax, pay, px, py, psize + 1);
        paint_shape(px, py);
    }
    plx = px; ply = py;
}

static void paint_release(void)
{
    if (!pdown)
        return;
    pdown = 0;
    pmod = 1;
    damage_win(APP_PAINT);   /* title: unsaved mark, status line */
}

static void paint_cancel_stroke(void)
{
    if (!pdown)
        return;
    pdown = 0;
    if (pundo_n > 0) {   /* the stroke began with a push: take it back */
        pundo_top = (pundo_top + PUNDO - 1) % PUNDO;
        pundo_n--;
        memcpy(pcan, pundo[pundo_top], (size_t)PW * PH * sizeof *pcan);
    }
    damage_win(APP_PAINT);
}

/* ---- files */
static void paint_pictures_dir(char *out, size_t n) { snprintf(out, n, "%s/Pictures", home); }

static void put32(unsigned char *p, uint32_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24); }
static uint32_t get32(const unsigned char *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t get16(const unsigned char *p) { return p[0] | (uint32_t)p[1] << 8; }

static int paint_save_to(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    int stride = (PW * 3 + 3) & ~3;
    uint32_t size = 54 + (uint32_t)stride * PH;
    unsigned char hd[54];
    memset(hd, 0, sizeof hd);
    hd[0] = 'B'; hd[1] = 'M';
    put32(hd + 2, size);
    put32(hd + 10, 54);
    put32(hd + 14, 40);
    put32(hd + 18, PW);
    put32(hd + 22, PH);
    hd[26] = 1;
    hd[28] = 24;
    put32(hd + 34, (uint32_t)stride * PH);
    put32(hd + 38, 2835);
    put32(hd + 42, 2835);
    int ok = fwrite(hd, 1, sizeof hd, f) == sizeof hd;
    unsigned char *row = calloc(1, (size_t)stride);
    if (!row) { fclose(f); return -1; }
    for (int y = PH - 1; y >= 0 && ok; y--) {
        for (int x = 0; x < PW; x++) {
            uint32_t c = pcan[y * PW + x];
            row[x * 3] = (unsigned char)c;
            row[x * 3 + 1] = (unsigned char)(c >> 8);
            row[x * 3 + 2] = (unsigned char)(c >> 16);
        }
        ok = fwrite(row, 1, (size_t)stride, f) == (size_t)stride;
    }
    free(row);
    if (fclose(f) != 0)
        ok = 0;
    return ok ? 0 : -1;
}

/* loads a 24 or 32-bit uncompressed BMP; bigger pictures are cropped to the canvas */
static int paint_open_path(const char *path)
{
    if (!paint_ready())
        return -1;
    FILE *f = fopen(path, "rb");
    if (!f) {
        pmsg_set("Cannot open: %s", strerror(errno));
        return -1;
    }
    unsigned char hd[54];
    if (fread(hd, 1, sizeof hd, f) != sizeof hd || hd[0] != 'B' || hd[1] != 'M') {
        fclose(f);
        pmsg_set("That is not a BMP picture (only BMP files can be opened).");
        return -1;
    }
    uint32_t off = get32(hd + 10), hsz = get32(hd + 14);
    int32_t w = (int32_t)get32(hd + 18), h = (int32_t)get32(hd + 22);
    int bpp = (int)get16(hd + 28);
    uint32_t comp = get32(hd + 30);
    int top_down = h < 0;
    if (top_down) h = -h;
    if (hsz < 40 || (bpp != 24 && bpp != 32) || (comp != 0 && comp != 3) || w <= 0 || h <= 0 || w > 16384 || h > 16384) {
        fclose(f);
        pmsg_set("Only plain 24-bit or 32-bit BMP pictures can be opened.");
        return -1;
    }
    size_t stride = ((size_t)w * (size_t)bpp / 8 + 3) & ~(size_t)3;
    unsigned char *row = malloc(stride);
    if (!row) { fclose(f); return -1; }
    paint_push();
    for (int i = 0; i < PW * PH; i++)
        pcan[i] = RGB(255, 255, 255);
    int bad = 0;
    for (int y = 0; y < h && y < PH; y++) {
        int r = top_down ? y : h - 1 - y;   /* BMP rows are usually stored bottom-up */
        if (fseek(f, (long)off + (long)((size_t)r * stride), SEEK_SET) != 0 || fread(row, 1, stride, f) != stride) {
            bad = 1;
            break;
        }
        for (int x = 0; x < w && x < PW; x++) {
            const unsigned char *q = row + (size_t)x * (size_t)(bpp / 8);
            pcan[y * PW + x] = RGB(q[2], q[1], q[0]);
        }
    }
    free(row);
    fclose(f);
    if (bad) {
        paint_undo();
        pmsg_set("The picture file is damaged or cut short.");
        return -1;
    }
    snprintf(ppath, sizeof ppath, "%s", path);
    pmod = 0;
    if (w > PW || h > PH)
        pmsg_set("Opened (cropped to %dx%d).", PW, PH);
    else
        pmsg_set("Opened %.100s", base_name(path));
    paint_damage_all();
    return 0;
}

static void paint_prompt_start(int kind)
{
    if (!paint_ready())
        return;
    pprompt = kind;
    pfresh = 1;
    if (kind == 1) {
        if (ppath[0]) {
            snprintf(pbuf, sizeof pbuf, "%.90s", base_name(ppath));
        } else {
            char dir[320], p[400];
            paint_pictures_dir(dir, sizeof dir);
            for (int n = 1; n < 1000; n++) {
                snprintf(pbuf, sizeof pbuf, "picture-%d.bmp", n);
                snprintf(p, sizeof p, "%s/%s", dir, pbuf);
                if (access(p, F_OK) != 0)
                    break;
            }
        }
    } else {
        snprintf(pbuf, sizeof pbuf, "%.90s", ppath[0] ? base_name(ppath) : "");
    }
    plen = (int)strlen(pbuf);
    pmsg[0] = 0;
    damage_win(APP_PAINT);
}

static void paint_prompt_done(void)
{
    int kind = pprompt;
    pprompt = 0;
    damage_win(APP_PAINT);
    char name[100], dir[320], p[440];
    snprintf(name, sizeof name, "%s", pbuf);
    if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) {
        pmsg_set("That name is not allowed (no slashes, not empty).");
        return;
    }
    paint_pictures_dir(dir, sizeof dir);
    if (kind == 1 && !ends_with(name, ".bmp"))
        strncat(name, ".bmp", sizeof name - strlen(name) - 1);
    snprintf(p, sizeof p, "%s/%s", dir, name);
    if (kind == 2) {
        paint_open_path(p);
        return;
    }
    mkdir(dir, 0755);
    struct stat st;
    if (lstat(p, &st) == 0 && strcmp(p, ppath) != 0) {
        pmsg_set("%.60s already exists. Pick another name.", name);
        return;
    }
    if (paint_save_to(p) != 0) {
        pmsg_set("Cannot save: %s", strerror(errno));
        return;
    }
    snprintf(ppath, sizeof ppath, "%s", p);
    pmod = 0;
    pmsg_set("Saved Pictures/%.100s", name);
}

static void paint_clear(void)
{
    if (!paint_ready())
        return;
    paint_push();
    for (int i = 0; i < PW * PH; i++)
        pcan[i] = RGB(255, 255, 255);
    pmod = 1;
    pmsg[0] = 0;
    damage_win(APP_PAINT);
}

static void paint_size_step(int dir)
{
    int i = 0;
    while (i < NPSIZES - 1 && psizes[i] < psize) i++;
    i = clampi(i + dir, 0, NPSIZES - 1);
    psize = psizes[i];
    damage_win(APP_PAINT);
}

static void paint_click(int sub, int x, int y, int btn)
{
    if (!paint_ready())
        return;
    if (sub == PS_CANVAS) {
        if (pprompt)
            return;
        int px, py;
        paint_pt(x, y, &px, &py);
        if (btn == 3) {   /* right click: pick the color */
            pcol = pcan[py * PW + px];
            pmsg[0] = 0;
            damage_win(APP_PAINT);
            return;
        }
        pmsg[0] = 0;
        paint_push();
        pax = plx = px;
        pay = ply = py;
        if (ptool == PT_FILL) {
            pflood(px, py, pcol);
            pmod = 1;
            paint_damage_all();
            damage_win(APP_PAINT);
            return;
        }
        pdown = 1;
        if (ptool == PT_PEN || ptool == PT_ERASE) {
            pdisc(px, py, psize, ptool == PT_ERASE ? RGB(255, 255, 255) : pcol);
            paint_damage_box(px, py, px, py, psize);
        } else {
            memcpy(psnap, pcan, (size_t)PW * PH * sizeof *pcan);
            paint_shape(px, py);
            paint_damage_box(px, py, px, py, psize + 1);
        }
        return;
    }
    if (btn != 1)
        return;
    if (sub >= PS_COL && sub < PS_COL + 16) {
        pcol = ppalette[sub - PS_COL];
        if (ptool == PT_ERASE)
            ptool = PT_PEN;
    } else if (sub >= PS_TOOL && sub < PS_TOOL + NPT) {
        ptool = sub - PS_TOOL;
    } else {
        pprompt = 0;
        switch (sub) {
        case PS_UNDO: paint_undo(); break;
        case PS_CLEAR: paint_clear(); break;
        case PS_OPEN: paint_prompt_start(2); break;
        case PS_SAVE: paint_prompt_start(1); break;
        case PS_SMALLER: paint_size_step(-1); break;
        case PS_BIGGER: paint_size_step(1); break;
        case PS_SOLID: pfilled = !pfilled; break;
        }
    }
    damage_win(APP_PAINT);
}

static int paint_key(int code)
{
    if (pprompt) {
        if (code == KEY_ENTER || code == KEY_KPENTER) paint_prompt_done();
        else if (code == KEY_ESC) { pprompt = 0; damage_win(APP_PAINT); }
        else if (code == KEY_BACKSPACE) { pfresh = 0; if (plen > 0) pbuf[--plen] = 0; damage_win(APP_PAINT); }
        else if (!ctrl_down() && !alt_down()) {
            char c = key_char(code);
            if (!c)
                return 0;
            if (pfresh) { plen = 0; pbuf[0] = 0; pfresh = 0; }
            if (plen < (int)sizeof pbuf - 2) { pbuf[plen++] = c; pbuf[plen] = 0; }
            damage_win(APP_PAINT);
        } else
            return 0;
        return 1;
    }
    if (ctrl_down()) {
        if (code == KEY_Z) paint_undo();
        else if (code == KEY_S) paint_prompt_start(1);
        else if (code == KEY_O) paint_prompt_start(2);
        else if (code == KEY_N) paint_clear();
        else return 0;
        return 1;
    }
    if (alt_down())
        return 0;
    if (code == KEY_ESC && pdown) {
        paint_cancel_stroke();
        return 1;
    }
    char c = key_char(code);
    switch (c) {
    case 'b': ptool = PT_PEN; break;
    case 'l': ptool = PT_LINE; break;
    case 'r': ptool = PT_RECT; break;
    case 'o': ptool = PT_OVAL; break;
    case 'f': ptool = PT_FILL; break;
    case 'e': ptool = PT_ERASE; break;
    case 'u': paint_undo(); return 1;
    case '[': paint_size_step(-1); return 1;
    case ']': paint_size_step(1); return 1;
    case 'x': pfilled = !pfilled; break;
    default: return 0;
    }
    damage_win(APP_PAINT);
    return 1;
}

static void paint_title(char *out, size_t n)
{
    snprintf(out, n, "Paint - %.200s%s", ppath[0] ? base_name(ppath) : "untitled", pmod ? " *" : "");
}

static void paint_open_from_files(const char *path)
{
    paint_open_path(path);   /* on failure the status line says why */
    open_window(APP_PAINT);
}

static void paint_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)focused;
    paint_ready();
    int rowbh = BTNH + 4 * S, palh = CH + 8 * S, stath = CH + 4 * S;
    fill(cx, cy, cw, ch, C_BODY);
    int bx = cx + 4 * S, y1 = cy + 2 * S;
    static const int tool_icon[NPT] = {IC_PENCIL, IC_LINE_TOOL, IC_RECT_TOOL, IC_OVAL_TOOL, IC_BUCKET, IC_ERASER};
    static const char *const tool_tip[NPT] = {"Pen: draw freehand", "Line: drag from one point to another", "Rectangle: drag a corner to the opposite corner",
                                             "Oval: drag across the shape", "Fill: click to fill an area with the color", "Eraser: rub out"};
    tb_begin(bx, y1);
    for (int t = 0; t < NPT; t++)
        tb_icon(tool_icon[t], tool_tip[t], PS_TOOL + t, 1, ptool == t);
    tb_icon(pfilled ? IC_SOLID : IC_OUTLINE, pfilled ? "Rectangles and ovals are filled. Click for outlines only" : "Rectangles and ovals are outlines. Click to fill them", PS_SOLID, 1, 0);
    tb_sep();
    pub_x = tbx; pub_y = y1; pub_w = BTNH; pub_h = BTNH;
    tb_icon(IC_UNDO, "Undo the last change", PS_UNDO, pundo_n > 0, 0);
    tb_icon(IC_FILE_NEW, "Clear: start a new empty picture", PS_CLEAR, 1, 0);
    tb_icon(IC_OPEN, "Open a picture", PS_OPEN, 1, 0);
    tb_icon(IC_SAVE, "Save the picture", PS_SAVE, 1, 0);
    tb_sep();
    int sx = tbx, y2 = y1;
    ibutton(sx, y2, IC_MINUS, "Thinner lines", PS_SMALLER, psize > psizes[0], 0);
    char sz[24];
    snprintf(sz, sizeof sz, "Size %d", psize);
    int sw = 8 * CW;
    fill(sx + BTNH + 2 * S, y2, sw, BTNH, C_TEXT_BG);
    text(sx + BTNH + 2 * S + (sw - (int)strlen(sz) * CW) / 2, y2 + (BTNH - CH) / 2, sz, C_TEXT);
    ibutton(sx + BTNH + sw + 4 * S, y2, IC_PLUS, "Thicker lines", PS_BIGGER, psize < psizes[NPSIZES - 1], 0);

    /* palette */
    int py0 = cy + rowbh + 2 * S, sq = palh - 4 * S;
    fill(bx, py0, sq * 2 + 2 * S, sq, pcol);   /* current color */
    outline(bx, py0, sq * 2 + 2 * S, sq, C_TEXT, S);
    int px0 = bx + sq * 2 + 10 * S;
    for (int i = 0; i < 16; i++) {
        int x = px0 + i * (sq + 3 * S);
        fill(x, py0, sq, sq, ppalette[i]);
        if (ppalette[i] == pcol)
            outline(x - S, py0 - S, sq + 2 * S, sq + 2 * S, C_TEXT, S);
        ahot_nh(x, py0, sq, sq, PS_COL + i);
    }

    /* canvas */
    int ty = cy + rowbh + palh + 2 * S;
    int avail_h = ch - (ty - cy) - stath - 2 * S;
    pcx = cx + 4 * S;
    pcy = ty;
    int vw = imin(PW * S, cw - 8 * S), vh = imin(PH * S, avail_h);
    if (vw > 0 && vh > 0) {
        outline(pcx - S, pcy - S, vw + 2 * S, vh + 2 * S, C_WIN_BORDER, S);
        if (pcan) {
            int ox0 = imax(pcx, clx0), oy0 = imax(pcy, cly0), ox1 = imin(pcx + vw, clx1), oy1 = imin(pcy + vh, cly1);
            int sh = S > 1;
            for (int yy = oy0; yy < oy1; yy++) {
                const uint32_t *src = pcan + (size_t)((yy - pcy) >> sh) * PW;
                uint32_t *dst = gx + (size_t)yy * W;
                for (int xx = ox0; xx < ox1; xx++)
                    dst[xx] = src[(xx - pcx) >> sh];
            }
        }
        ahot_nh(pcx, pcy, vw, vh, PS_CANVAS);
    }

    /* status line */
    int sy = cy + ch - stath;
    fill(cx, sy, cw, stath, C_BODY);
    if (pprompt) {
        const char *lab = pprompt == 1 ? "Save as (in Pictures): " : "Open from Pictures: ";
        fill(cx + 2 * S, sy, cw - 4 * S, stath - S, C_TEXT_BG);
        outline(cx + 2 * S, sy, cw - 4 * S, stath - S, C_SEL, S);
        int lx = text(cx + 4 * S, sy + 2 * S, lab, C_DIM);
        int room = (cx + cw - 6 * S - lx) / CW;
        const char *shown = plen > room - 1 ? pbuf + plen - (room - 1) : pbuf;
        int tx = text(lx, sy + 2 * S, shown, C_TEXT);
        if (blink && focused)
            fill(tx, sy + 2 * S, 2 * S, CH, C_GOOD);
    } else {
        char msg[200];
        if (pmsg[0])
            snprintf(msg, sizeof msg, "%s", pmsg);
        else
            snprintf(msg, sizeof msg, "%s%s, size %d. Right click picks a color.", ptool_names[ptool],
                     (ptool == PT_RECT || ptool == PT_OVAL) ? (pfilled ? " (solid)" : " (outline)") : "", psize);
        int room = (cw - 12 * S) / CW;
        if (room < 4) room = 4;
        if ((int)strlen(msg) > room) { msg[room - 1] = '~'; msg[room] = 0; }
        text(cx + 4 * S, sy + 2 * S, msg, pmsg[0] ? C_WARN : C_DIM);
    }
}

static const struct app app_paint_def = {"Paint", "Paint", 580, 470, paint_draw, paint_click, paint_key, NULL, NULL,
                                         NULL, NULL, paint_title, 0, paint_drag, paint_release};
