/* gui_settings.h - Settings app (included by rgui.c after Files).
   Every change takes effect at once and is written to <home>/.config/rybikos.conf. */

struct theme { const char *name; uint32_t accent, top, bot, logo; };
static const struct theme themes[] = {
    {"Blue",     RGB(52, 102, 190), RGB(22, 40, 72), RGB(8, 14, 28),  RGB(34, 56, 94)},
    {"Green",    RGB(36, 120, 76),  RGB(18, 52, 40), RGB(6, 22, 16),  RGB(30, 80, 60)},
    {"Purple",   RGB(108, 72, 190), RGB(40, 28, 72), RGB(14, 10, 30), RGB(62, 46, 110)},
    {"Red",      RGB(176, 56, 64),  RGB(64, 26, 32), RGB(24, 8, 12),  RGB(100, 44, 52)},
    {"Teal",     RGB(24, 118, 128), RGB(16, 50, 60), RGB(6, 20, 26),  RGB(28, 80, 92)},
    {"Graphite", RGB(84, 94, 114),  RGB(40, 42, 50), RGB(14, 15, 19), RGB(60, 64, 76)},
};
#define NTHEMES ((int)(sizeof themes / sizeof themes[0]))

/* POSIX TZ strings: they carry the daylight saving rules, so no zoneinfo files are needed */
static const struct { const char *name, *tz; } tzones[] = {
    {"UTC", "UTC0"},
    {"London", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Central Europe", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Eastern Europe", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Moscow / Istanbul", "<+03>-3"},
    {"India", "<+0530>-5:30"},
    {"China / Singapore", "CST-8"},
    {"Japan / Korea", "JST-9"},
    {"Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"New Zealand", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"US Eastern", "EST5EDT,M3.2.0,M11.1.0"},
    {"US Central", "CST6CDT,M3.2.0,M11.1.0"},
    {"US Mountain", "MST7MDT,M3.2.0,M11.1.0"},
    {"US Pacific", "PST8PDT,M3.2.0,M11.1.0"},
    {"Brazil", "<-03>3"},
};
#define NTZ ((int)(sizeof tzones / sizeof tzones[0]))

static const struct { const char *name; int pct; } speeds[] = {{"Slow", 60}, {"Normal", 100}, {"Fast", 160}, {"Very fast", 250}};
#define NSPEEDS 4

static int set_theme, set_tz = 2, set_clock24 = 1, set_speed = 1, set_revscroll;
static int set_sel;
static char set_msg[120];

enum { SR_THEME, SR_ANIM, SR_TZ, SR_CLOCK, SR_SPEED, SR_SCROLL, SR_HIDDEN, NSROWS };
static const char *const set_labels[NSROWS] = {"Theme", "Animations", "Time zone", "Clock", "Pointer speed", "Scrolling", "Hidden files"};

static void settings_apply_theme(void)
{
    const struct theme *t = &themes[clampi(set_theme, 0, NTHEMES - 1)];
    C_SEL = C_TITLE_ON = C_BTN_HI = t->accent;
    C_BG_TOP = t->top;
    C_BG_BOT = t->bot;
    C_LOGO = t->logo;
}

static void settings_apply_tz(void)
{
    setenv("TZ", tzones[clampi(set_tz, 0, NTZ - 1)].tz, 1);
    tzset();
}

static void settings_path(char *out, size_t n) { snprintf(out, n, "%s/.config/rybikos.conf", home); }

static void settings_save(void)
{
    char dir[300], path[330], tmp[340];
    snprintf(dir, sizeof dir, "%s/.config", home);
    mkdir(dir, 0755);
    settings_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        snprintf(set_msg, sizeof set_msg, "Could not save: %s", strerror(errno));
        return;
    }
    fprintf(f, "theme=%d\nanim=%d\ntz=%d\nclock24=%d\nspeed=%d\nrevscroll=%d\nhidden=%d\n", set_theme, anim_on, set_tz,
            set_clock24, set_speed, set_revscroll, fhidden);
    int bad = fclose(f);
    if (bad || rename(tmp, path) != 0) {
        snprintf(set_msg, sizeof set_msg, "Could not save: %s", strerror(errno));
        unlink(tmp);
        return;
    }
    set_msg[0] = 0;
}

static void settings_load(void)
{
    char path[330], line[120];
    settings_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *eq = strchr(line, '=');
            if (!eq)
                continue;
            *eq = 0;
            int v = atoi(eq + 1);
            if (!strcmp(line, "theme")) set_theme = clampi(v, 0, NTHEMES - 1);
            else if (!strcmp(line, "anim")) anim_on = v != 0;
            else if (!strcmp(line, "tz")) set_tz = clampi(v, 0, NTZ - 1);
            else if (!strcmp(line, "clock24")) set_clock24 = v != 0;
            else if (!strcmp(line, "speed")) set_speed = clampi(v, 0, NSPEEDS - 1);
            else if (!strcmp(line, "revscroll")) set_revscroll = v != 0;
            else if (!strcmp(line, "hidden")) fhidden = v != 0;
        }
        fclose(f);
    }
    settings_apply_theme();
    settings_apply_tz();
}

static void settings_value(int row, char *out, size_t n)
{
    switch (row) {
    case SR_THEME: snprintf(out, n, "%s", themes[set_theme].name); break;
    case SR_ANIM: snprintf(out, n, "%s", anim_on ? "On" : "Off"); break;
    case SR_TZ: snprintf(out, n, "%s", tzones[set_tz].name); break;
    case SR_CLOCK: snprintf(out, n, "%s", set_clock24 ? "24-hour" : "12-hour"); break;
    case SR_SPEED: snprintf(out, n, "%s", speeds[set_speed].name); break;
    case SR_SCROLL: snprintf(out, n, "%s", set_revscroll ? "Reversed" : "Normal"); break;
    case SR_HIDDEN: snprintf(out, n, "%s", fhidden ? "Shown in Files" : "Hidden in Files"); break;
    default: out[0] = 0;
    }
}

static int wrap(int v, int n) { return ((v % n) + n) % n; }

static void settings_change(int row, int dir)
{
    switch (row) {
    case SR_THEME: set_theme = wrap(set_theme + dir, NTHEMES); settings_apply_theme(); damage_all(); break;
    case SR_ANIM: anim_on = !anim_on; break;
    case SR_TZ: set_tz = wrap(set_tz + dir, NTZ); settings_apply_tz(); damage(0, H - TB, W, TB); break;
    case SR_CLOCK: set_clock24 = !set_clock24; damage(0, H - TB, W, TB); break;
    case SR_SPEED: set_speed = wrap(set_speed + dir, NSPEEDS); break;
    case SR_SCROLL: set_revscroll = !set_revscroll; break;
    case SR_HIDDEN: fhidden = !fhidden; files_refresh(); damage_win(APP_FILES); break;
    }
    settings_save();
    damage_win(APP_SETTINGS);
}

static void settings_click(int sub, int x, int y, int btn)
{
    (void)x; (void)y;
    if (btn != 1)
        return;
    int row = sub / 4, k = sub % 4;
    if (row < 0 || row >= NSROWS)
        return;
    set_sel = row;
    if (k == 0) settings_change(row, -1);
    else if (k == 1 || k == 2) settings_change(row, 1);
    else damage_win(APP_SETTINGS);
}

static int settings_key(int code)
{
    switch (code) {
    case KEY_UP: set_sel = wrap(set_sel - 1, NSROWS); break;
    case KEY_DOWN: case KEY_TAB: set_sel = wrap(set_sel + 1, NSROWS); break;
    case KEY_LEFT: settings_change(set_sel, -1); break;
    case KEY_RIGHT: case KEY_ENTER: case KEY_KPENTER: case KEY_SPACE: settings_change(set_sel, 1); break;
    default: return 0;
    }
    damage_win(APP_SETTINGS);
    return 1;
}

static void settings_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)ch; (void)focused;
    int x = cx + 10 * S, y = cy + 8 * S;
    text(x, y, "Settings", C_GOOD);
    y += CH + 2 * S;
    text(x, y, "Changes apply at once and are remembered.", C_DIM);
    y += CH + 10 * S;
    int rowh = BTNH + 6 * S, labw = 16 * CW, boxw = 18 * CW;
    int ax = x + labw;                       /* left arrow */
    int bx = ax + BTNH + 2 * S;              /* value box */
    int rx = bx + boxw + 2 * S;              /* right arrow */
    for (int r = 0; r < NSROWS; r++, y += rowh) {
        if (r == set_sel)
            fill(cx + 4 * S, y - 2 * S, cw - 8 * S, rowh, RGB(40, 46, 64));
        text(x, y + (BTNH - CH) / 2, set_labels[r], r == set_sel ? C_TEXT : C_DIM);
        ahot(cx + 4 * S, y - 2 * S, labw, rowh, r * 4 + 3);
        char v[48];
        settings_value(r, v, sizeof v);
        abutton(ax, y, BTNH, "<", r * 4 + 0, 1);
        fill(bx, y, boxw, BTNH, is_hover(bx, y, boxw, BTNH) ? C_BTN_HOV : C_TEXT_BG);
        int vl = (int)strlen(v);
        if (vl * CW > boxw - 2 * S)
            vl = (boxw - 2 * S) / CW;
        v[vl] = 0;
        text(bx + (boxw - vl * CW) / 2, y + (BTNH - CH) / 2, v, C_TEXT);
        ahot(bx, y, boxw, BTNH, r * 4 + 1);
        abutton(rx, y, BTNH, ">", r * 4 + 2, 1);
        if (r == SR_THEME) {   /* a little swatch of the accent color after the arrows */
            fill(rx + BTNH + 6 * S, y + 2 * S, BTNH - 4 * S, BTNH - 4 * S, themes[set_theme].accent);
        }
    }
    y += 4 * S;
    char path[330];
    settings_path(path, sizeof path);
    int maxc = imax(8, cw / CW - 2);
    if (set_msg[0]) {
        text_fit(x, y, cw - 20 * S, set_msg, C_WARN);
    } else if (!persistent) {
        text(x, y, "Not saved: no data partition (RAM only).", C_WARN);
    } else {
        int pl = (int)strlen(path);
        text(x, y, pl > maxc ? path + pl - maxc : path, C_DIM);
    }
}

static const struct app app_settings_def = {"Settings", "Settings", 480, 340, settings_draw, settings_click, settings_key,
                                            NULL, NULL, NULL, NULL, NULL, 0, NULL, NULL};
