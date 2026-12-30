/* gui_clock.h - World clock (included by rgui.c after Settings).
   Date and time here, and the time in a list of other places. Zones are POSIX TZ rules, so daylight saving
   changes are handled without any zoneinfo files. */

struct city { const char *name, *tz; };
static const struct city cities[] = {
    {"Honolulu", "HST10"},
    {"Los Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    {"Denver", "MST7MDT,M3.2.0,M11.1.0"},
    {"Chicago", "CST6CDT,M3.2.0,M11.1.0"},
    {"New York", "EST5EDT,M3.2.0,M11.1.0"},
    {"Sao Paulo", "<-03>3"},
    {"Reykjavik", "GMT0"},
    {"London", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Warsaw", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Athens", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Johannesburg", "SAST-2"},
    {"Moscow", "<+03>-3"},
    {"Dubai", "<+04>-4"},
    {"Delhi", "IST-5:30"},
    {"Bangkok", "<+07>-7"},
    {"Beijing", "CST-8"},
    {"Tokyo", "JST-9"},
    {"Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"UTC", "UTC0"},
};
#define NCITIES ((int)(sizeof cities / sizeof cities[0]))

static const char *const day_names[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *const month_names[12] = {"January", "February", "March", "April", "May", "June", "July",
                                            "August", "September", "October", "November", "December"};

static void clock_offset_text(long secs, char *out, size_t n)
{
    long m = secs / 60;
    char sign = m < 0 ? '-' : '+';
    if (m < 0) m = -m;
    if (m % 60)
        snprintf(out, n, "%c%ld:%02ld", sign, m / 60, m % 60);
    else
        snprintf(out, n, "%c%ldh", sign, m / 60);
}

static time_t clock_shown;   /* the second on screen: set by clock_tick, so a redraw never shows a different one */

static void clock_draw(int cx, int cy, int cw, int ch, int focused)
{
    (void)focused;
    fill(cx, cy, cw, ch, C_BODY);
    time_t t = clock_shown ? clock_shown : wall_time();
    struct tm here;
    localtime_r(&t, &here);   /* your zone, from Settings */
    long here_off = here.tm_gmtoff;
    int pad = 12 * S;

    /* big local time and date */
    char tb[32];
    if (set_clock24)
        strftime(tb, sizeof tb, "%H:%M:%S", &here);
    else
        strftime(tb, sizeof tb, "%I:%M:%S %p", &here);
    int sc = 4 * S;
    if ((int)strlen(tb) * 8 * sc > cw - 2 * pad)
        sc = 2 * S;
    int y = cy + pad;
    text_sc(cx + pad, y, tb, C_TEXT, sc);
    y += 16 * sc + 6 * S;
    char db[80];
    snprintf(db, sizeof db, "%s %d %s %d", day_names[here.tm_wday], here.tm_mday, month_names[here.tm_mon], here.tm_year + 1900);
    text_sc(cx + pad, y, db, C_GOOD, 2 * S);
    y += 32 * S + 4 * S;
    char off[24], zl[160];
    clock_offset_text(here_off, off, sizeof off);
    snprintf(zl, sizeof zl, "%s  (UTC%s)   Change it in Settings.", tzones[set_tz].name, off);
    text_fit(cx + pad, y, cw - 2 * pad, zl, C_DIM);
    y += CH + 2 * S;
    if (here.tm_year + 1900 < 2026) {
        text_fit(cx + pad, y, cw - 2 * pad, "The clock is not set yet: it is set automatically once you are online.", C_WARN);
        y += CH + 2 * S;
    }
    y += 6 * S;
    fill(cx + pad, y, cw - 2 * pad, S, C_WIN_BORDER);
    y += 8 * S;

    /* other places, two columns */
    struct tm tmv[NCITIES];
    const char *old = getenv("TZ");
    char keep[100] = "";
    if (old)
        snprintf(keep, sizeof keep, "%s", old);
    for (int i = 0; i < NCITIES; i++) {
        setenv("TZ", cities[i].tz, 1);
        tzset();
        localtime_r(&t, &tmv[i]);
    }
    if (old) setenv("TZ", keep, 1); else unsetenv("TZ");
    tzset();

    int rowh = CH + 4 * S, per_col = (NCITIES + 1) / 2;
    int colw = (cw - 2 * pad) / 2;
    for (int i = 0; i < NCITIES; i++) {
        int col = i / per_col, row = i % per_col;
        int x = cx + pad + col * colw, ry = y + row * rowh;
        if (ry + CH > cy + ch)
            continue;
        struct tm *c = &tmv[i];
        int hour = c->tm_hour;
        int day = hour >= 6 && hour < 18;
        int ds = 8 * S;
        fill_circle(x + ds / 2, ry + CH / 2, ds / 2, day ? RGB(245, 200, 60) : RGB(90, 110, 170));
        char nm[16], tm_[16], dd[24], of[16];
        snprintf(nm, sizeof nm, "%-12.12s", cities[i].name);
        if (set_clock24)
            strftime(tm_, sizeof tm_, "%H:%M", c);
        else
            strftime(tm_, sizeof tm_, "%I:%M%p", c);
        int same_day = c->tm_yday == here.tm_yday && c->tm_year == here.tm_year;
        snprintf(dd, sizeof dd, "%.3s %d", day_names[c->tm_wday], c->tm_mday);
        clock_offset_text(c->tm_gmtoff - here_off, of, sizeof of);
        int tx = x + ds + 6 * S;
        tx = text(tx, ry, nm, C_TEXT);
        tx = text(tx + CW, ry, tm_, C_TEXT);
        tx = text(tx + CW, ry, dd, same_day ? C_DIM : C_WARN);
        text(x + colw - 7 * CW, ry, of, C_DIM);
    }
}

static void clock_tick(long now)
{
    (void)now;
    time_t t = wall_time();
    if (t != clock_shown) {   /* checked often so the seconds change on time; redrawn only when they do */
        clock_shown = t;
        damage_content(APP_CLOCK);
    }
}

static void clock_open(void)
{
    clock_shown = wall_time();
    damage_win(APP_CLOCK);
}

static const struct app app_clock_def = {"Clock", "World clock", 640, 410, clock_draw, NULL, NULL, NULL, clock_tick, clock_open, NULL, NULL, 200, NULL, NULL};
