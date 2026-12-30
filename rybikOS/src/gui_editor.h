// gui_editor.h - text editor used by Notes and Code. Included by rgui.c (single translation unit).

#define ED_MAX 65536

struct editor {
    char *buf;
    int len, cur, scr_y, scr_x, mod, follow;
    char path[300];
    char status[160];
    int ax, ay, aw, ah, rows, cols;   // text area as last drawn (for mouse clicks)
    int is_code;
    int win;                          // app id that owns this editor
    int ro;                           // read-only: outside the home folder, too big, or not a regular file
};

static void ed_init(struct editor *e, int is_code, int win)
{
    memset(e, 0, sizeof *e);
    e->buf = calloc(1, ED_MAX);
    e->is_code = is_code;
    e->win = win;
    e->rows = 20;
    e->cols = 60;
    e->follow = 1;
}

static int ed_line_start(struct editor *e, int i)
{
    while (i > 0 && e->buf[i - 1] != '\n')
        i--;
    return i;
}
static int ed_line_end(struct editor *e, int i)
{
    while (i < e->len && e->buf[i] != '\n')
        i++;
    return i;
}
static int ed_nth_line_start(struct editor *e, int n)
{
    int idx = 0;
    while (n > 0) {
        int en = ed_line_end(e, idx);
        if (en >= e->len)
            return e->len;
        idx = en + 1;
        n--;
    }
    return idx;
}
static void ed_cursor_linecol(struct editor *e, int *line, int *col)
{
    int l = 0, ls = 0;
    for (int i = 0; i < e->cur; i++)
        if (e->buf[i] == '\n') {
            l++;
            ls = i + 1;
        }
    *line = l;
    *col = e->cur - ls;
}
static void ed_set_linecol(struct editor *e, int line, int col)
{
    int s = ed_nth_line_start(e, line < 0 ? 0 : line);
    int en = ed_line_end(e, s);
    e->cur = s + imin(col < 0 ? 0 : col, en - s);
}
static int ed_count_lines(struct editor *e)
{
    int n = 1;
    for (int i = 0; i < e->len; i++)
        if (e->buf[i] == '\n')
            n++;
    return n;
}

static void ed_insert(struct editor *e, char c)
{
    if (e->ro) {
        snprintf(e->status, sizeof e->status, "Read-only: only files in your home folder can be changed");
        return;
    }
    if (e->len >= ED_MAX - 1) {
        snprintf(e->status, sizeof e->status, "File is full");
        return;
    }
    memmove(e->buf + e->cur + 1, e->buf + e->cur, e->len - e->cur);
    e->buf[e->cur++] = c;
    e->len++;
    e->mod = 1;
}
static void ed_erase(struct editor *e, int at)
{
    if (e->ro || at < 0 || at >= e->len)
        return;
    memmove(e->buf + at, e->buf + at + 1, e->len - at - 1);
    e->len--;
    e->mod = 1;
}

static int ed_save(struct editor *e)
{
    if (!e->path[0])
        return -1;
    if (e->ro) {
        snprintf(e->status, sizeof e->status, "Read-only: only files in your home folder can be changed");
        damage_win(e->win);
        return -1;
    }
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp", e->path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        snprintf(e->status, sizeof e->status, "Save failed: %s", strerror(errno));
        damage_win(e->win);
        return -1;
    }
    int off = 0, ok = 1;
    while (off < e->len) {
        ssize_t w = write(fd, e->buf + off, e->len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            ok = 0;
            break;
        }
        off += (int)w;
    }
    if (ok && fsync(fd) != 0)
        ok = 0;
    if (close(fd) != 0)
        ok = 0;
    if (ok && rename(tmp, e->path) != 0)
        ok = 0;
    if (!ok) {
        snprintf(e->status, sizeof e->status, "Save failed: %s", strerror(errno));
        unlink(tmp);
        damage_win(e->win);
        return -1;
    }
    e->mod = 0;
    snprintf(e->status, sizeof e->status, persistent ? "Saved" : "Saved (RAM only: lost at shutdown)");
    damage_win(e->win);
    return 0;
}

static void ed_autosave(struct editor *e)
{
    if (e->mod && e->path[0])
        ed_save(e);
}

static void ed_load(struct editor *e, const char *path)
{
    snprintf(e->path, sizeof e->path, "%s", path);
    e->len = e->cur = e->scr_x = e->scr_y = e->mod = 0;
    e->follow = 1;
    e->ro = !path_modifiable(path);   // system files can be read but never changed
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
        close(fd);
        e->ro = 1;
        snprintf(e->status, sizeof e->status, "Not a regular file");
        damage_win(e->win);
        return;
    }
    if (fd < 0) {
        if (errno == ENOENT && !e->ro)
            snprintf(e->status, sizeof e->status, "New file");
        else {
            e->ro = 1;
            snprintf(e->status, sizeof e->status, "Cannot open: %s", strerror(errno));
        }
        damage_win(e->win);
        return;
    }
    ssize_t r;
    while (e->len < ED_MAX - 1 && (r = read(fd, e->buf + e->len, ED_MAX - 1 - e->len)) > 0)
        e->len += (int)r;
    if (e->len >= ED_MAX - 1) {
        char c;
        if (read(fd, &c, 1) > 0)
            e->ro = 1;   // the file is bigger than the editor: saving would cut it off
    }
    close(fd);
    if (e->ro && e->len >= ED_MAX - 1)
        snprintf(e->status, sizeof e->status, "File is bigger than 64 KB: showing the start, read-only");
    else
        snprintf(e->status, sizeof e->status, e->ro ? "Opened (read-only)" : "Opened");
    damage_win(e->win);
}

/* ---- damage: after a key press, repaint as little as possible */
struct ed_snap { int line, nlines, mod; };

static void ed_snapshot(struct editor *e, struct ed_snap *s)
{
    int col;
    ed_cursor_linecol(e, &s->line, &col);
    s->nlines = ed_count_lines(e);
    s->mod = e->mod;
}

// status_h: height of a status bar under the text area that shows Ln/Col (0 if none)
static void ed_damage_after(struct editor *e, const struct ed_snap *b, int app, int status_h)
{
    int line, col;
    ed_cursor_linecol(e, &line, &col);
    int need_scroll = line < e->scr_y || line >= e->scr_y + e->rows || col < e->scr_x || col >= e->scr_x + e->cols - 1;
    if (b->mod != e->mod) {
        damage_win(app);   // the title shows the "unsaved" star
    } else if (need_scroll || b->nlines != ed_count_lines(e)) {
        damage(e->ax, e->ay, e->aw, e->ah + status_h);
    } else {
        int r0 = imin(b->line, line) - e->scr_y, r1 = imax(b->line, line) - e->scr_y;
        damage(e->ax, e->ay + r0 * CH, e->aw, (r1 - r0 + 1) * CH);
        if (status_h)
            damage(e->ax, e->ay + e->ah, e->aw, status_h);
    }
}

/* ---- Python syntax colors */
#define C_SY_KW RGB(255, 140, 110)
#define C_SY_STR RGB(160, 220, 130)
#define C_SY_CMT RGB(115, 126, 150)
#define C_SY_NUM RGB(245, 195, 100)
#define C_SY_BI RGB(120, 180, 255)

static int py_word_in(const char *w, int n, const char *list)
{
    // list: space separated words
    const char *p = list;
    while (*p) {
        const char *q = p;
        while (*q && *q != ' ')
            q++;
        if ((int)(q - p) == n && !strncmp(p, w, n))
            return 1;
        p = *q ? q + 1 : q;
    }
    return 0;
}

// Colors one line. st: 0 normal, 1 inside ''' string, 2 inside """ string (carried between lines).
static void py_scan_line(const char *s, int n, int *st, uint32_t *col)
{
    int i = 0;
    uint32_t base = C_TEXT;
    while (i < n) {
        if (*st) {
            char q = *st == 1 ? '\'' : '"';
            int j = i;
            while (j < n) {
                if (s[j] == '\\') { j += 2; continue; }
                if (s[j] == q && j + 2 < n && s[j + 1] == q && s[j + 2] == q) { j += 3; *st = 0; break; }
                j++;
            }
            if (j > n) j = n;
            if (col) for (int k = i; k < j; k++) col[k] = C_SY_STR;
            i = j;
            continue;
        }
        char c = s[i];
        if (c == '#') {
            if (col) for (int k = i; k < n; k++) col[k] = C_SY_CMT;
            return;
        }
        if (c == '"' || c == '\'') {
            if (i + 2 < n && s[i + 1] == c && s[i + 2] == c) {
                *st = c == '\'' ? 1 : 2;
                if (col) col[i] = col[i + 1] = col[i + 2] = C_SY_STR;
                i += 3;
                continue;
            }
            int j = i + 1;
            while (j < n && s[j] != c) {
                if (s[j] == '\\') j++;
                j++;
            }
            if (j < n) j++;
            if (j > n) j = n;
            if (col) for (int k = i; k < j; k++) col[k] = C_SY_STR;
            i = j;
            continue;
        }
        if (isdigit((unsigned char)c) || (c == '.' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) {
            int j = i;
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '.' || s[j] == '_'))
                j++;
            if (col) for (int k = i; k < j; k++) col[k] = C_SY_NUM;
            i = j;
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            int j = i;
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_'))
                j++;
            uint32_t cc = base;
            if (py_word_in(s + i, j - i, "False None True and as assert async await break class continue def del elif else except "
                                         "finally for from global if import in is lambda nonlocal not or pass raise return try while with yield"))
                cc = C_SY_KW;
            else if (py_word_in(s + i, j - i, "print input range len int str float list dict set tuple open abs min max sum sorted "
                                              "enumerate zip map filter isinstance type bool bytes round reversed any all"))
                cc = C_SY_BI;
            if (col) for (int k = i; k < j; k++) col[k] = cc;
            i = j;
            continue;
        }
        if (col) col[i] = base;
        i++;
    }
}

/* ---- drawing */
static void ed_draw(struct editor *e, int ax, int ay, int aw, int ah, int focused)
{
    e->ax = ax; e->ay = ay; e->aw = aw; e->ah = ah;
    e->rows = imax(1, ah / CH);
    e->cols = imax(1, (aw - 6 * S) / CW);

    int line, col;
    ed_cursor_linecol(e, &line, &col);
    if (e->follow) {
        if (line < e->scr_y) e->scr_y = line;
        if (line >= e->scr_y + e->rows) e->scr_y = line - e->rows + 1;
        if (col < e->scr_x) e->scr_x = col;
        if (col >= e->scr_x + e->cols - 1) e->scr_x = col - e->cols + 2;
    }
    if (e->scr_x < 0) e->scr_x = 0;
    if (e->scr_y < 0) e->scr_y = 0;

    fill(ax, ay, aw, ah, C_TEXT_BG);
    set_clip(ax, ay, aw, ah);
    // colors need the string state at the first visible line
    int st = 0;
    int idx = 0;
    if (e->is_code) {
        for (int l = 0; l < e->scr_y; l++) {
            int en = ed_line_end(e, idx);
            py_scan_line(e->buf + idx, en - idx, &st, NULL);
            if (en >= e->len) { idx = e->len + 1; break; }
            idx = en + 1;
        }
    } else {
        idx = ed_nth_line_start(e, e->scr_y);
    }
    static uint32_t colbuf[2048];
    for (int r = 0; r < e->rows; r++) {
        if (idx > e->len)
            break;
        int en = ed_line_end(e, idx);
        int n = en - idx;
        int have = 0;
        if (e->is_code) {
            int m = imin(n, 2048);
            for (int k = 0; k < m; k++) colbuf[k] = C_TEXT;
            py_scan_line(e->buf + idx, m, &st, colbuf);
            have = 1;
        }
        for (int c = 0; c < e->cols; c++) {
            int p = idx + e->scr_x + c;
            if (p >= en)
                break;
            uint32_t cc = (have && p - idx < 2048) ? colbuf[p - idx] : C_TEXT;
            draw_char(ax + 3 * S + c * CW, ay + r * CH, (unsigned char)e->buf[p], cc, S);
        }
        if (en >= e->len)
            break;
        idx = en + 1;
    }
    if (focused && blink)
        fill(ax + 3 * S + (col - e->scr_x) * CW, ay + (line - e->scr_y) * CH, 2 * S, CH, C_GOOD);
    e->follow = 0;
}

static void ed_caret_rect(struct editor *e, int *x, int *y, int *w, int *h)
{
    int line, col;
    ed_cursor_linecol(e, &line, &col);
    *x = e->ax + 3 * S + (col - e->scr_x) * CW;
    *y = e->ay + (line - e->scr_y) * CH;
    *w = 2 * S;
    *h = CH;
}

static void ed_click(struct editor *e, int x, int y)
{
    int line = e->scr_y + (y - e->ay) / CH;
    int col = e->scr_x + (x - e->ax - 3 * S + CW / 2) / CW;
    ed_set_linecol(e, line, col);
    e->follow = 1;
}

static void ed_wheel(struct editor *e, int dir)
{
    int max = imax(0, ed_count_lines(e) - 1);
    e->scr_y = clampi(e->scr_y + dir * 3, 0, max);
    e->follow = 0;
}

// returns 1 if the key was used
static int ed_key(struct editor *e, int code)
{
    int ctrl = ctrl_down();
    if (ctrl) {
        if (code == KEY_S) {
            ed_save(e);
            return 1;
        }
        if (code == KEY_HOME) { e->cur = 0; e->follow = 1; return 1; }
        if (code == KEY_END) { e->cur = e->len; e->follow = 1; return 1; }
        return 0;
    }
    if (alt_down())
        return 0;
    int line, col;
    e->follow = 1;
    switch (code) {
    case KEY_ENTER: case KEY_KPENTER: {
        int ls = ed_line_start(e, e->cur);
        int ind = 0;
        if (e->is_code) {
            while (ls + ind < e->cur && e->buf[ls + ind] == ' ')
                ind++;
            int p = e->cur - 1;
            while (p >= ls && e->buf[p] == ' ')
                p--;
            ed_insert(e, '\n');
            for (int i = 0; i < ind; i++)
                ed_insert(e, ' ');
            if (p >= ls && e->buf[p] == ':')
                for (int i = 0; i < 4; i++)
                    ed_insert(e, ' ');
        } else {
            ed_insert(e, '\n');
        }
        break;
    }
    case KEY_BACKSPACE:
        if (e->cur > 0) {
            // in code, backspace over 4 spaces of indentation at once
            int ls = ed_line_start(e, e->cur), k = 0;
            if (e->is_code && e->cur - ls >= 4) {
                int allsp = 1;
                for (int i = ls; i < e->cur; i++)
                    if (e->buf[i] != ' ') { allsp = 0; break; }
                if (allsp && (e->cur - ls) % 4 == 0)
                    k = 3;
            }
            for (int i = 0; i <= k; i++) {
                ed_erase(e, e->cur - 1);
                e->cur--;
            }
        }
        break;
    case KEY_DELETE: ed_erase(e, e->cur); break;
    case KEY_LEFT: if (e->cur > 0) e->cur--; break;
    case KEY_RIGHT: if (e->cur < e->len) e->cur++; break;
    case KEY_UP: ed_cursor_linecol(e, &line, &col); ed_set_linecol(e, line - 1, col); break;
    case KEY_DOWN: ed_cursor_linecol(e, &line, &col); ed_set_linecol(e, line + 1, col); break;
    case KEY_PAGEUP: ed_cursor_linecol(e, &line, &col); ed_set_linecol(e, line - (e->rows - 1), col); break;
    case KEY_PAGEDOWN: ed_cursor_linecol(e, &line, &col); ed_set_linecol(e, line + (e->rows - 1), col); break;
    case KEY_HOME: e->cur = ed_line_start(e, e->cur); break;
    case KEY_END: e->cur = ed_line_end(e, e->cur); break;
    case KEY_TAB: for (int i = 0; i < 4; i++) ed_insert(e, ' '); break;
    default: {
        char c = key_char(code);
        if (!c) {
            e->follow = 0;
            return 0;
        }
        ed_insert(e, c);
        break;
    }
    }
    return 1;
}

/* ================================================================== Notes app */
static struct editor note_ed;
enum { NS_SAVE = 1, NS_TEXT };

static void notes_open_file(const char *path)
{
    ed_autosave(&note_ed);
    ed_load(&note_ed, path);
    open_window(APP_NOTES);
}

static void notes_startup(void)
{
    static int inited;
    if (!inited) {
        ed_init(&note_ed, 0, APP_NOTES);
        inited = 1;
    }
    char path[320];
    snprintf(path, sizeof path, "%s/notes.txt", home);
    ed_load(&note_ed, path);
    if (!note_ed.ro) snprintf(note_ed.status, sizeof note_ed.status, "%s", note_ed.len ? "Opened" : "New file");
}

static void notes_draw(int cx, int cy, int cw, int ch, int focused)
{
    struct editor *e = &note_ed;
    int tbh = BTNH + 4 * S;
    toolbar_bg(cx, cy, cw, tbh);
    tb_begin(cx + 4 * S, cy + 2 * S);
    tb_icon(IC_SAVE, "Save (Ctrl+S)", NS_SAVE, 1, 0);
    char head[400];
    snprintf(head, sizeof head, "%.380s%s", base_name(e->path[0] ? e->path : "notes.txt"), e->ro ? "  (read-only)" : e->mod ? "  (unsaved changes)" : "");
    text(tbx + 4 * S, cy + (tbh - CH) / 2, head, e->mod ? C_WARN : C_DIM);

    int ax = cx, ay = cy + tbh, aw = cw, ah = ch - tbh - (CH + 4 * S);
    ed_draw(e, ax, ay, aw, ah, focused);
    set_clip(cx, cy, cw, ch);
    ahot_nh(ax, ay, aw, ah, NS_TEXT);

    int line, col;
    ed_cursor_linecol(e, &line, &col);
    int sy = ay + ah;
    fill(cx, sy, cw, CH + 4 * S, C_BODY);
    char st[300];
    snprintf(st, sizeof st, "Ln %d, Col %d   %s   Ctrl+S saves", line + 1, col + 1, e->status);
    text(cx + 4 * S, sy + 2 * S, st, C_DIM);
}

static void notes_click(int sub, int x, int y, int btn)
{
    if (btn != 1)
        return;
    if (sub == NS_SAVE)
        ed_save(&note_ed);
    else if (sub == NS_TEXT)
        ed_click(&note_ed, x, y);
    damage_win(APP_NOTES);
}

static int notes_key(int code)
{
    struct ed_snap b;
    ed_snapshot(&note_ed, &b);
    int r = ed_key(&note_ed, code);
    if (r)
        ed_damage_after(&note_ed, &b, APP_NOTES, CH + 4 * S);
    return r;
}

static void notes_wheel(int dir)
{
    ed_wheel(&note_ed, dir);
    damage_win(APP_NOTES);
}

static void notes_close(void) { ed_autosave(&note_ed); }

static void notes_title(char *out, size_t n)
{
    snprintf(out, n, "Notes - %s%s", base_name(note_ed.path[0] ? note_ed.path : "notes.txt"), note_ed.mod ? " *" : "");
}

static const struct app app_notes_def = {"Notes", "Notes", 620, 420, notes_draw, notes_click, notes_key, notes_wheel,
                                         NULL, NULL, notes_close, notes_title, 0};
