// gui_tools.h - Calculator, Minesweeper and Snake. Included by rgui.c (single translation unit).

/* ================================================================== Calculator */
#define CALC_HIST 5
static char calc_expr[128];
static int calc_len;
static struct { char e[128]; char r[40]; } calc_hist[CALC_HIST];
static int calc_nhist;
static double calc_ans;
static int calc_fresh;   // the expression is a finished result: typing a digit starts a new one

static const char *cp_;
static int cerr_;
static double c_expr(void);

static void c_ws(void) { while (*cp_ == ' ') cp_++; }

static double c_primary(void)
{
    c_ws();
    if (*cp_ == '(') {
        cp_++;
        double v = c_expr();
        c_ws();
        if (*cp_ == ')')
            cp_++;
        else
            cerr_ = 1;
        return v;
    }
    if (isdigit((unsigned char)*cp_) || *cp_ == '.') {
        char *end;
        double v = strtod(cp_, &end);
        if (end == cp_)
            cerr_ = 1;
        cp_ = end;
        return v;
    }
    if (isalpha((unsigned char)*cp_)) {
        char id[16];
        int n = 0;
        while (isalnum((unsigned char)*cp_) && n < 15)
            id[n++] = *cp_++;
        id[n] = 0;
        if (!strcmp(id, "pi")) return M_PI;
        if (!strcmp(id, "e")) return M_E;
        if (!strcmp(id, "ans")) return calc_ans;
        c_ws();
        if (*cp_ != '(') { cerr_ = 1; return 0; }
        cp_++;
        double v = c_expr();
        c_ws();
        if (*cp_ == ')') cp_++; else cerr_ = 1;
        if (!strcmp(id, "sqrt")) { if (v < 0) cerr_ = 1; return sqrt(v); }
        if (!strcmp(id, "sin")) return sin(v);
        if (!strcmp(id, "cos")) return cos(v);
        if (!strcmp(id, "tan")) return tan(v);
        if (!strcmp(id, "ln")) { if (v <= 0) cerr_ = 1; return log(v); }
        if (!strcmp(id, "log")) { if (v <= 0) cerr_ = 1; return log10(v); }
        if (!strcmp(id, "abs")) return fabs(v);
        cerr_ = 1;
        return 0;
    }
    cerr_ = 1;
    return 0;
}

static double c_unary(void);

static double c_pow(void)
{
    double b = c_primary();
    c_ws();
    if (*cp_ == '^') {
        cp_++;
        double ex = c_unary();
        return pow(b, ex);
    }
    return b;
}

static double c_unary(void)
{
    c_ws();
    if (*cp_ == '-') { cp_++; return -c_unary(); }
    if (*cp_ == '+') { cp_++; return c_unary(); }
    return c_pow();
}

static double c_term(void)
{
    double v = c_unary();
    for (;;) {
        c_ws();
        if (*cp_ == '*') { cp_++; v *= c_unary(); }
        else if (*cp_ == '/') { cp_++; double d = c_unary(); if (d == 0) cerr_ = 1; else v /= d; }
        else if (*cp_ == '%') { cp_++; double d = c_unary(); if (d == 0) cerr_ = 1; else v = fmod(v, d); }
        else break;
    }
    return v;
}

static double c_expr(void)
{
    double v = c_term();
    for (;;) {
        c_ws();
        if (*cp_ == '+') { cp_++; v += c_term(); }
        else if (*cp_ == '-') { cp_++; v -= c_term(); }
        else break;
    }
    return v;
}

// returns 0 on success
static int calc_eval(const char *s, double *out)
{
    cp_ = s;
    cerr_ = 0;
    double v = c_expr();
    c_ws();
    if (*cp_ || cerr_ || isnan(v) || isinf(v))
        return -1;
    *out = v;
    return 0;
}

static void calc_fmt(double v, char *out, size_t n)
{
    snprintf(out, n, "%.12g", v);
}

static void calc_equals(void)
{
    if (!calc_len)
        return;
    double v;
    char r[40];
    if (calc_eval(calc_expr, &v) == 0) {
        calc_fmt(v, r, sizeof r);
        if (calc_nhist == CALC_HIST) {
            memmove(&calc_hist[0], &calc_hist[1], sizeof calc_hist[0] * (CALC_HIST - 1));
            calc_nhist--;
        }
        snprintf(calc_hist[calc_nhist].e, sizeof calc_hist[0].e, "%s", calc_expr);
        snprintf(calc_hist[calc_nhist].r, sizeof calc_hist[0].r, "%s", r);
        calc_nhist++;
        calc_ans = v;
        calc_len = (int)strlen(r);
        memcpy(calc_expr, r, calc_len + 1);
        calc_fresh = 1;
    } else {
        if (calc_nhist == CALC_HIST) {
            memmove(&calc_hist[0], &calc_hist[1], sizeof calc_hist[0] * (CALC_HIST - 1));
            calc_nhist--;
        }
        snprintf(calc_hist[calc_nhist].e, sizeof calc_hist[0].e, "%s", calc_expr);
        snprintf(calc_hist[calc_nhist].r, sizeof calc_hist[0].r, "Error");
        calc_nhist++;
    }
}

static void calc_add(const char *s)
{
    if (calc_fresh) {
        calc_fresh = 0;
        if (!strchr("+-*/^%", s[0])) {   // operators continue the result, anything else starts over
            calc_len = 0;
            calc_expr[0] = 0;
        }
    }
    int n = (int)strlen(s);
    if (calc_len + n >= (int)sizeof calc_expr - 1)
        return;
    memcpy(calc_expr + calc_len, s, n + 1);
    calc_len += n;
}

static const char *calc_labels[] = {
    "C", "(", ")", "/",
    "7", "8", "9", "*",
    "4", "5", "6", "-",
    "1", "2", "3", "+",
    "0", ".", "<", "=",
    "^", "%", "sqrt", "pi",
};
#define CALC_BTNS ((int)(sizeof calc_labels / sizeof calc_labels[0]))

static void calc_press(int i)
{
    const char *l = calc_labels[i];
    if (!strcmp(l, "C")) { calc_len = 0; calc_expr[0] = 0; calc_fresh = 0; }
    else if (!strcmp(l, "<")) { if (calc_len) calc_expr[--calc_len] = 0; calc_fresh = 0; }
    else if (!strcmp(l, "=")) calc_equals();
    else if (!strcmp(l, "sqrt")) calc_add("sqrt(");
    else calc_add(l);
}

static void calc_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)focused;
    int pad = 8 * S;
    // display
    int dh = 5 * CH + 2 * pad + 2 * CH;
    dh = imin(dh, ch / 2);
    fill(cx + pad, cy + pad, cw - 2 * pad, dh, C_TEXT_BG);
    int hy = cy + pad + 2 * S;
    int lines = imax(0, (dh - 4 * CH) / CH);
    int first = imax(0, calc_nhist - lines);
    for (int i = first; i < calc_nhist; i++) {
        char l[140];
        snprintf(l, sizeof l, "%s = %s", calc_hist[i].e, calc_hist[i].r);
        int tw = imin((int)strlen(l) * CW, cw - 2 * pad - 8 * S);
        text_tail(cx + cw - pad - 4 * S - tw, hy, tw, l, C_DIM, S);
        hy += CH;
    }
    int sc = (int)strlen(calc_expr) * 16 * S < cw - 2 * pad - 8 * S ? 2 * S : S;
    int ey = cy + pad + dh - 2 * CH - 4 * S;
    set_clip(cx + pad, cy + pad, cw - 2 * pad, dh);
    int tw = imin(calc_len * 8 * sc, cw - 2 * pad - 8 * S);
    text_tail(cx + cw - pad - 4 * S - tw, ey, tw, calc_expr, C_TEXT, sc);
    double v;
    char pv[60] = "";
    if (calc_len && calc_eval(calc_expr, &v) == 0) {
        char r[40];
        calc_fmt(v, r, sizeof r);
        if (strcmp(r, calc_expr))
            snprintf(pv, sizeof pv, "= %s", r);
    }
    text(cx + cw - pad - 4 * S - (int)strlen(pv) * CW, cy + pad + dh - CH - 2 * S, pv, C_GOOD);
    set_clip(cx, cy, cw, ch);

    // buttons: 4 columns
    int top = cy + 2 * pad + dh, rows = (CALC_BTNS + 3) / 4;
    int bw = (cw - 2 * pad - 3 * 4 * S) / 4, bh = imin((cy + ch - top - pad - (rows - 1) * 4 * S) / rows, 36 * S);
    for (int i = 0; i < CALC_BTNS; i++) {
        int r = i / 4, c = i % 4;
        int x = cx + pad + c * (bw + 4 * S), y = top + r * (bh + 4 * S);
        const char *l = calc_labels[i];
        int op = c == 3 || !strcmp(l, "^") || !strcmp(l, "%");
        uint32_t bg = !strcmp(l, "=") ? C_BTN_HI : op ? RGB(70, 76, 100) : C_BTN;
        if (is_hover(x, y, bw, bh))
            bg = lerp(bg, RGB(255, 255, 255), 1, 6);
        fill(x, y, bw, bh, bg);
        text(x + (bw - (int)strlen(l) * CW) / 2, y + (bh - CH) / 2, l, C_TEXT);
        ahot(x, y, bw, bh, i + 1);
    }
}

static void calc_click(int sub, int x, int y, int btn)
{
    (void)x; (void)y;
    if (btn != 1 || sub < 1 || sub > CALC_BTNS)
        return;
    calc_press(sub - 1);
    damage_win(APP_CALC);
}

static int calc_key(int code)
{
    if (code == KEY_ENTER || code == KEY_KPENTER) { calc_equals(); damage_win(APP_CALC); return 1; }
    if (code == KEY_BACKSPACE) { if (calc_len) calc_expr[--calc_len] = 0; calc_fresh = 0; damage_win(APP_CALC); return 1; }
    if (code == KEY_ESC) { calc_len = 0; calc_expr[0] = 0; calc_fresh = 0; damage_win(APP_CALC); return 1; }
    if (ctrl_down() || alt_down())
        return 0;
    char c = key_char(code);
    if (!c)
        return 0;
    if (c == '=') { calc_equals(); }
    else if (isalnum((unsigned char)c) || strchr("+-*/%^().,", c)) {
        char s[2] = {c == ',' ? '.' : c, 0};
        calc_add(s);
    } else
        return 0;
    damage_win(APP_CALC);
    return 1;
}

static const struct app app_calc_def = {"Calc", "Calculator", 300, 420, calc_draw, calc_click, calc_key, NULL,
                                        NULL, NULL, NULL, NULL, 0};

/* ================================================================== Minesweeper */
#define MW_MAXC 30
#define MW_MAXR 24
static const struct { int c, r, m; const char *name; } mw_levels[3] = {{9, 9, 10, "Easy"}, {16, 16, 40, "Medium"}, {30, 16, 99, "Hard"}};
static int mw_level, mw_cols = 9, mw_rows = 9, mw_mines = 10;
static uint8_t mw_mine[MW_MAXC * MW_MAXR], mw_st[MW_MAXC * MW_MAXR];   // st: 0 hidden, 1 open, 2 flag
static int mw_over, mw_started, mw_open_n, mw_flags, mw_selx, mw_sely, mw_flagmode, mw_secs;
static long mw_t0;
static int mw_bx, mw_by, mw_cs;   // board geometry from the last draw
static int mw_info_x, mw_info_y, mw_info_w;
enum { MS_EASY = 1, MS_MED, MS_HARD, MS_NEW, MS_FLAG, MS_BOARD };

static void mw_new(int level)
{
    mw_level = level;
    mw_cols = mw_levels[level].c;
    mw_rows = mw_levels[level].r;
    mw_mines = mw_levels[level].m;
    memset(mw_mine, 0, sizeof mw_mine);
    memset(mw_st, 0, sizeof mw_st);
    mw_over = mw_started = mw_open_n = mw_flags = mw_secs = 0;
    mw_selx = mw_cols / 2;
    mw_sely = mw_rows / 2;
}

static int mw_adj(int x, int y)
{
    int n = 0;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int nx = x + dx, ny = y + dy;
            if ((dx || dy) && nx >= 0 && ny >= 0 && nx < mw_cols && ny < mw_rows && mw_mine[ny * MW_MAXC + nx])
                n++;
        }
    return n;
}

static void mw_place(int fx, int fy)
{
    srand((unsigned)(real_us() ^ (unsigned)getpid()));
    int placed = 0, safe_radius = 1;
    if (mw_cols * mw_rows - 9 < mw_mines)
        safe_radius = 0;
    while (placed < mw_mines) {
        int x = rand() % mw_cols, y = rand() % mw_rows;
        if (mw_mine[y * MW_MAXC + x])
            continue;
        if (abs(x - fx) <= safe_radius && abs(y - fy) <= safe_radius)
            continue;
        mw_mine[y * MW_MAXC + x] = 1;
        placed++;
    }
}

static void mw_lose(void)
{
    mw_over = 2;
    for (int i = 0; i < MW_MAXC * MW_MAXR; i++)
        if (mw_mine[i] && mw_st[i] != 2)
            mw_st[i] = 3;   // revealed mine
}

static void mw_reveal(int x, int y)
{
    if (x < 0 || y < 0 || x >= mw_cols || y >= mw_rows || mw_over)
        return;
    int i = y * MW_MAXC + x;
    if (mw_st[i] != 0)
        return;
    if (!mw_started) {
        mw_started = 1;
        mw_t0 = now_ms();
        mw_place(x, y);
    }
    if (mw_mine[i]) {
        mw_st[i] = 4;   // the one that exploded
        mw_lose();
        return;
    }
    int stack[MW_MAXC * MW_MAXR], sp = 0;
    stack[sp++] = i;
    mw_st[i] = 1;
    mw_open_n++;
    while (sp) {
        int c = stack[--sp], cx = c % MW_MAXC, cy = c / MW_MAXC;
        if (mw_adj(cx, cy))
            continue;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                int nx = cx + dx, ny = cy + dy;
                if (nx < 0 || ny < 0 || nx >= mw_cols || ny >= mw_rows)
                    continue;
                int j = ny * MW_MAXC + nx;
                if (mw_st[j] == 0) {
                    mw_st[j] = 1;
                    mw_open_n++;
                    stack[sp++] = j;
                }
            }
    }
    if (mw_open_n == mw_cols * mw_rows - mw_mines) {
        mw_over = 1;
        for (int k = 0; k < MW_MAXC * MW_MAXR; k++)
            if (mw_mine[k])
                mw_st[k] = 2;
        mw_flags = mw_mines;
    }
}

static void mw_flag(int x, int y)
{
    if (x < 0 || y < 0 || x >= mw_cols || y >= mw_rows || mw_over)
        return;
    int i = y * MW_MAXC + x;
    if (mw_st[i] == 0) { mw_st[i] = 2; mw_flags++; }
    else if (mw_st[i] == 2) { mw_st[i] = 0; mw_flags--; }
}

static void mw_chord(int x, int y)
{
    int i = y * MW_MAXC + x;
    if (mw_st[i] != 1)
        return;
    int n = mw_adj(x, y), f = 0;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int nx = x + dx, ny = y + dy;
            if ((dx || dy) && nx >= 0 && ny >= 0 && nx < mw_cols && ny < mw_rows && mw_st[ny * MW_MAXC + nx] == 2)
                f++;
        }
    if (n != f || n == 0)
        return;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++)
            if (dx || dy)
                mw_reveal(x + dx, y + dy);
}

static void mw_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)focused;
    int tbh = BTNH + 4 * S;
    toolbar_bg(cx, cy, cw, tbh);
    int bw = 8 * CW, bx = cx + 4 * S, step = bw + 4 * S;
    for (int i = 0; i < 3; i++) {
        int x = bx + i * step;
        abutton(x, cy + 2 * S, bw, mw_levels[i].name, MS_EASY + i, 1);
        if (i == mw_level)
            fill(x, cy + 2 * S + BTNH - 2 * S, bw, 2 * S, C_GOOD);
    }
    tb_begin(bx + 3 * step, cy + 2 * S);
    tb_icon(IC_RELOAD, "Start a new game", MS_NEW, 1, 0);
    tb_icon(IC_FLAG, mw_flagmode ? "Flag mode is ON: clicks place flags. Click to switch off" : "Flag mode: clicks place flags instead of opening squares", MS_FLAG, 1, mw_flagmode);

    int iy = cy + tbh;
    fill(cx, iy, cw, CH + 6 * S, C_BODY);
    mw_info_x = cx;
    mw_info_y = iy;
    mw_info_w = cw;
    char info[120];
    snprintf(info, sizeof info, "Mines left: %-3d   Time: %-4d  %s", mw_mines - mw_flags, mw_secs,
             mw_over == 1 ? "YOU WIN!" : mw_over == 2 ? "Boom! Press New." : mw_flagmode ? "(flag mode)" : "");
    text(cx + 6 * S, iy + 3 * S, info, mw_over == 1 ? C_GOOD : mw_over == 2 ? C_BAD : C_TEXT);

    int top = iy + CH + 6 * S;
    fill(cx, top, cw, ch - (top - cy), RGB(22, 25, 34));
    int avail_w = cw - 8 * S, avail_h = cy + ch - top - 8 * S;
    int cs = imin(avail_w / mw_cols, avail_h / mw_rows);
    cs = imax(cs, 10 * S);
    int bwid = cs * mw_cols, bhei = cs * mw_rows;
    int ox = cx + (cw - bwid) / 2, oy = top + (cy + ch - top - bhei) / 2;
    mw_bx = ox; mw_by = oy; mw_cs = cs;
    set_clip(cx, top, cw, cy + ch - top);
    static const uint32_t numcol[9] = {0, RGB(90, 150, 255), RGB(90, 200, 110), RGB(240, 100, 100), RGB(170, 130, 255),
                                       RGB(240, 150, 80), RGB(80, 210, 210), RGB(240, 240, 240), RGB(150, 150, 160)};
    for (int y = 0; y < mw_rows; y++)
        for (int x = 0; x < mw_cols; x++) {
            int px = ox + x * cs, py = oy + y * cs, st = mw_st[y * MW_MAXC + x];
            if (st == 1) {
                fill(px, py, cs, cs, RGB(30, 34, 46));
                outline(px, py, cs, cs, RGB(22, 25, 34), S);
                int n = mw_adj(x, y);
                if (n) {
                    char d[2] = {(char)('0' + n), 0};
                    text(px + (cs - CW) / 2, py + (cs - CH) / 2, d, numcol[n]);
                }
            } else if (st == 3 || st == 4) {
                fill(px, py, cs, cs, st == 4 ? RGB(190, 50, 50) : RGB(30, 34, 46));
                outline(px, py, cs, cs, RGB(22, 25, 34), S);
                int r = cs / 4;
                fill_circle(px + cs / 2, py + cs / 2, r, RGB(10, 10, 14));
                fill(px + cs / 2 - r - S, py + cs / 2, 2 * r + 2 * S, S, RGB(10, 10, 14));
                fill(px + cs / 2, py + cs / 2 - r - S, S, 2 * r + 2 * S, RGB(10, 10, 14));
                fill(px + cs / 2 - r / 2, py + cs / 2 - r / 2, S, S, RGB(255, 255, 255));
            } else {
                uint32_t base = RGB(86, 96, 128);
                fill(px, py, cs, cs, base);
                fill(px, py, cs, S, RGB(130, 142, 178));
                fill(px, py, S, cs, RGB(130, 142, 178));
                fill(px, py + cs - S, cs, S, RGB(50, 56, 78));
                fill(px + cs - S, py, S, cs, RGB(50, 56, 78));
                if (mw_over == 2 && st == 2 && !mw_mine[y * MW_MAXC + x])
                    fill(px + 2 * S, py + 2 * S, cs - 4 * S, cs - 4 * S, RGB(120, 60, 60));
                if (st == 2) {
                    int u = imax(1, cs / 8);
                    fill(px + 3 * u, py + 2 * u, u, 5 * u, RGB(240, 240, 240));
                    for (int i = 0; i < 3 * u; i++)
                        fill(px + 3 * u + u, py + 2 * u + i / 2 + (i < u ? 0 : 0), imax(1, 3 * u - i), 1, RGB(240, 70, 70));
                    fill(px + 2 * u, py + 6 * u, 3 * u, u, RGB(240, 240, 240));
                }
            }
            if (x == mw_selx && y == mw_sely && !mw_over)
                outline(px, py, cs, cs, C_WARN, S);
        }
    set_clip(cx, cy, cw, ch);
    ahot_nh(ox, oy, bwid, bhei, MS_BOARD);
}

static void mw_click(int sub, int x, int y, int btn)
{
    switch (sub) {
    case MS_EASY: case MS_MED: case MS_HARD: mw_new(sub - MS_EASY); break;
    case MS_NEW: mw_new(mw_level); break;
    case MS_FLAG: mw_flagmode = !mw_flagmode; break;
    case MS_BOARD: {
        int cx = (x - mw_bx) / mw_cs, cy = (y - mw_by) / mw_cs;
        if (cx < 0 || cy < 0 || cx >= mw_cols || cy >= mw_rows)
            break;
        mw_selx = cx;
        mw_sely = cy;
        int i = cy * MW_MAXC + cx;
        if (btn == 3 || mw_flagmode)
            mw_flag(cx, cy);
        else if (mw_st[i] == 1)
            mw_chord(cx, cy);
        else if (mw_st[i] == 0)
            mw_reveal(cx, cy);
        break;
    }
    }
    damage_win(APP_MINES);
}

static int mw_key(int code)
{
    switch (code) {
    case KEY_LEFT: mw_selx = imax(0, mw_selx - 1); break;
    case KEY_RIGHT: mw_selx = imin(mw_cols - 1, mw_selx + 1); break;
    case KEY_UP: mw_sely = imax(0, mw_sely - 1); break;
    case KEY_DOWN: mw_sely = imin(mw_rows - 1, mw_sely + 1); break;
    case KEY_SPACE: case KEY_ENTER: case KEY_KPENTER:
        if (mw_st[mw_sely * MW_MAXC + mw_selx] == 1) mw_chord(mw_selx, mw_sely);
        else mw_reveal(mw_selx, mw_sely);
        break;
    case KEY_F: mw_flag(mw_selx, mw_sely); break;
    case KEY_N: mw_new(mw_level); break;
    case KEY_1: mw_new(0); break;
    case KEY_2: mw_new(1); break;
    case KEY_3: mw_new(2); break;
    default: return 0;
    }
    damage_win(APP_MINES);
    return 1;
}

static void mw_tick(long now)
{
    if (mw_started && !mw_over) {
        int s = (int)((now - mw_t0) / 1000);
        if (s != mw_secs) {
            mw_secs = s;
            damage(mw_info_x, mw_info_y, mw_info_w, CH + 6 * S);
        }
    }
}

static void mw_open(void)
{
    if (!mw_started && !mw_over)
        mw_new(mw_level);
}

static const struct app app_mines_def = {"Mines", "Minesweeper", 560, 540, mw_draw, mw_click, mw_key, NULL,
                                         mw_tick, mw_open, NULL, NULL, 250};

/* ================================================================== Snake */
#define SN_COLS 24
#define SN_ROWS 18
static int sn_x[SN_COLS * SN_ROWS], sn_y[SN_COLS * SN_ROWS], sn_len, sn_dir, sn_q[2], sn_nq;
static int sn_fx, sn_fy, sn_score, sn_best, sn_state;   // 0 ready, 1 playing, 2 paused, 3 dead
static long sn_last;
static int sn_step_ms = 140;
static int sn_bx, sn_by, sn_cs;
enum { SS_BOARD = 1 };

static void sn_load_best(void)
{
    char p[512];
    snprintf(p, sizeof p, "%s/.snake-best", home);
    FILE *f = fopen(p, "r");
    if (f) {
        if (fscanf(f, "%d", &sn_best) != 1)
            sn_best = 0;
        fclose(f);
    }
}

static void sn_save_best(void)
{
    char p[512];
    snprintf(p, sizeof p, "%s/.snake-best", home);
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "%d\n", sn_best);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
}

static void sn_food(void)
{
    for (int tries = 0; tries < 1000; tries++) {
        int x = rand() % SN_COLS, y = rand() % SN_ROWS, ok = 1;
        for (int i = 0; i < sn_len; i++)
            if (sn_x[i] == x && sn_y[i] == y) { ok = 0; break; }
        if (ok) { sn_fx = x; sn_fy = y; return; }
    }
    sn_fx = sn_fy = 0;
}

static void sn_reset(void)
{
    srand((unsigned)(real_us() ^ (unsigned)getpid()));
    sn_len = 4;
    for (int i = 0; i < sn_len; i++) {
        sn_x[i] = SN_COLS / 2 - i;
        sn_y[i] = SN_ROWS / 2;
    }
    sn_dir = 1;
    sn_nq = 0;
    sn_score = 0;
    sn_step_ms = 140;
    sn_state = 0;
    sn_food();
}

static void sn_turn(int d)
{
    int last = sn_nq ? sn_q[sn_nq - 1] : sn_dir;
    if (d == last || (d + 2) % 4 == last)
        return;
    if (sn_nq < 2)
        sn_q[sn_nq++] = d;
}

static void sn_step(void)
{
    if (sn_nq) {
        sn_dir = sn_q[0];
        sn_q[0] = sn_q[1];
        sn_nq--;
    }
    static const int dx[4] = {0, 1, 0, -1}, dy[4] = {-1, 0, 1, 0};
    int nx = sn_x[0] + dx[sn_dir], ny = sn_y[0] + dy[sn_dir];
    int eat = nx == sn_fx && ny == sn_fy;
    int dead = nx < 0 || ny < 0 || nx >= SN_COLS || ny >= SN_ROWS;
    for (int i = 0; !dead && i < sn_len - (eat ? 0 : 1); i++)
        if (sn_x[i] == nx && sn_y[i] == ny)
            dead = 1;
    if (dead) {
        sn_state = 3;
        if (sn_score > sn_best) {
            sn_best = sn_score;
            sn_save_best();
        }
        return;
    }
    if (eat && sn_len < SN_COLS * SN_ROWS)
        sn_len++;
    memmove(sn_x + 1, sn_x, sizeof(int) * (sn_len - 1));
    memmove(sn_y + 1, sn_y, sizeof(int) * (sn_len - 1));
    sn_x[0] = nx;
    sn_y[0] = ny;
    if (eat) {
        sn_score++;
        sn_step_ms = imax(60, 140 - sn_score * 4);
        sn_food();
    }
}

static void sn_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)focused;
    int hh = CH + 8 * S;
    fill(cx, cy, cw, hh, C_BODY);
    char hd[100];
    snprintf(hd, sizeof hd, "Score %d    Best %d", sn_score, sn_best);
    text(cx + 8 * S, cy + 4 * S, hd, C_TEXT);
    const char *hint = "Arrows/WASD: steer   Space: pause";
    text(cx + cw - (int)strlen(hint) * CW - 8 * S, cy + 4 * S, hint, C_DIM);
    int top = cy + hh;
    fill(cx, top, cw, ch - hh, RGB(22, 25, 34));
    int cs = imin((cw - 8 * S) / SN_COLS, (ch - hh - 8 * S) / SN_ROWS);
    cs = imax(cs, 6);
    int bw = cs * SN_COLS, bh = cs * SN_ROWS;
    int ox = cx + (cw - bw) / 2, oy = top + (ch - hh - bh) / 2;
    sn_bx = ox; sn_by = oy; sn_cs = cs;
    set_clip(cx, top, cw, ch - hh);
    for (int y = 0; y < SN_ROWS; y++)
        for (int x = 0; x < SN_COLS; x++)
            fill(ox + x * cs, oy + y * cs, cs, cs, (x + y) & 1 ? RGB(26, 32, 44) : RGB(30, 37, 50));
    outline(ox - S, oy - S, bw + 2 * S, bh + 2 * S, C_WIN_BORDER, S);
    // food
    fill_circle(ox + sn_fx * cs + cs / 2, oy + sn_fy * cs + cs / 2, imax(2, cs / 2 - S), RGB(235, 70, 70));
    fill(ox + sn_fx * cs + cs / 3, oy + sn_fy * cs + cs / 4, imax(1, cs / 6), imax(1, cs / 6), RGB(255, 190, 190));
    // snake: head bright, tail darker
    for (int i = sn_len - 1; i >= 0; i--) {
        int t = sn_len > 1 ? i * 100 / (sn_len - 1) : 0;
        uint32_t c = lerp(RGB(120, 235, 130), RGB(40, 130, 70), t, 100);
        int px = ox + sn_x[i] * cs, py = oy + sn_y[i] * cs;
        fill_round(px + S / 2, py + S / 2, cs - S, cs - S, imax(1, cs / 5), c, c);
    }
    {   // eyes
        int px = ox + sn_x[0] * cs, py = oy + sn_y[0] * cs, e = imax(2, cs / 5);
        int ex1, ey1, ex2, ey2;
        switch (sn_dir) {
        case 0: ex1 = px + cs / 4; ey1 = py + cs / 4; ex2 = px + cs * 3 / 4 - e; ey2 = ey1; break;
        case 2: ex1 = px + cs / 4; ey1 = py + cs * 3 / 4 - e; ex2 = px + cs * 3 / 4 - e; ey2 = ey1; break;
        case 1: ex1 = px + cs * 3 / 4 - e; ey1 = py + cs / 4; ex2 = ex1; ey2 = py + cs * 3 / 4 - e; break;
        default: ex1 = px + cs / 4; ey1 = py + cs / 4; ex2 = ex1; ey2 = py + cs * 3 / 4 - e; break;
        }
        fill(ex1, ey1, e, e, RGB(15, 20, 25));
        fill(ex2, ey2, e, e, RGB(15, 20, 25));
    }
    const char *msg = sn_state == 0 ? "Press Space or click to start" : sn_state == 2 ? "Paused - press Space" :
                      sn_state == 3 ? "Game over - press Enter" : NULL;
    if (msg) {
        int tw = (int)strlen(msg) * CW + 16 * S;
        fill(ox + (bw - tw) / 2, oy + bh / 2 - CH, tw, 2 * CH, RGB(10, 12, 18));
        outline(ox + (bw - tw) / 2, oy + bh / 2 - CH, tw, 2 * CH, C_TASK_LINE, S);
        text(ox + (bw - tw) / 2 + 8 * S, oy + bh / 2 - CH / 2, msg, sn_state == 3 ? C_BAD : C_TEXT);
    }
    set_clip(cx, cy, cw, ch);
    ahot_nh(ox, oy, bw, bh, SS_BOARD);
}

static void sn_toggle(void)
{
    if (sn_state == 3)
        sn_reset();
    if (sn_state == 0 || sn_state == 2) {
        sn_state = 1;
        sn_last = now_ms();
    } else if (sn_state == 1)
        sn_state = 2;
}

static void sn_click(int sub, int x, int y, int btn)
{
    (void)x; (void)y;
    if (btn == 1 && sub == SS_BOARD)
        sn_toggle();
    damage_win(APP_SNAKE);
}

static int sn_key(int code)
{
    switch (code) {
    case KEY_UP: case KEY_W: sn_turn(0); if (sn_state == 0) sn_toggle(); break;
    case KEY_RIGHT: case KEY_D: sn_turn(1); if (sn_state == 0) sn_toggle(); break;
    case KEY_DOWN: case KEY_S: sn_turn(2); if (sn_state == 0) sn_toggle(); break;
    case KEY_LEFT: case KEY_A: sn_turn(3); if (sn_state == 0) sn_toggle(); break;
    case KEY_SPACE: sn_toggle(); break;
    case KEY_ENTER: case KEY_KPENTER: if (sn_state == 3) { sn_reset(); sn_toggle(); } else sn_toggle(); break;
    case KEY_N: sn_reset(); break;
    default: return 0;
    }
    damage_win(APP_SNAKE);
    return 1;
}

static void sn_tick(long now)
{
    if (sn_state != 1)
        return;
    if (now - sn_last >= sn_step_ms) {
        sn_last += sn_step_ms;
        if (now - sn_last > 4 * sn_step_ms)
            sn_last = now;
        sn_step();
        damage_content(APP_SNAKE);
    }
}

static void sn_open(void)
{
    sn_load_best();
    if (sn_state != 1)
        sn_reset();
}

static void sn_close(void)
{
    if (sn_score > sn_best) {
        sn_best = sn_score;
        sn_save_best();
    }
    sn_state = 0;
}

static const struct app app_snake_def = {"Snake", "Snake", 520, 470, sn_draw, sn_click, sn_key, NULL,
                                         sn_tick, sn_open, sn_close, NULL, 15};
