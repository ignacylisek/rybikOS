// gui_code.h - "Code": a Python editor with Run, Stop, an output pane and an input line.
// Included by rgui.c (single translation unit).

static struct editor code_ed;

#define OUT_MAX 65536
static char *out_buf;
static int out_len, out_scroll;
static int out_y0, out_y1;           // output pane position (for the mouse wheel)
static char inp[256];
static int inp_len, focus_in;
static pid_t py_pid;
static int py_out = -1, py_in = -1, py_eof;
static char run_status[120] = "Press F5 or Run to start your program";
static int out_esc;                  // inside an ANSI escape sequence

enum { CS_RUN = 1, CS_REPL, CS_STOP, CS_SAVE, CS_EDIT, CS_OUT, CS_IN };

static const char *py_path(void)
{
    const char *e = getenv("RYBIKOS_PYTHON");
    return (e && *e) ? e : "/usr/bin/python3";
}

static void out_append(const char *s, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (out_esc) {   // skip ESC [ ... letter
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '~')
                out_esc = 0;
            continue;
        }
        if (c == 27) { out_esc = 1; continue; }
        if (c == '\r')
            continue;
        const char *rep = NULL;
        if (c == '\t') rep = "    ";
        else if (c < 32 && c != '\n' && c != 1) continue;
        if (out_len + 5 >= OUT_MAX) {   // drop the oldest half
            int cut = OUT_MAX / 2;
            while (cut < out_len && out_buf[cut - 1] != '\n')
                cut++;
            memmove(out_buf, out_buf + cut, out_len - cut);
            out_len -= cut;
        }
        if (rep) {
            memcpy(out_buf + out_len, rep, 4);
            out_len += 4;
        } else {
            out_buf[out_len++] = (char)c;
        }
    }
}

// A line from the system (not from the program), shown dim. Always starts on a fresh line.
static void out_sys(const char *msg)
{
    if (out_len && out_buf[out_len - 1] != '\n')
        out_append("\n", 1);
    out_append("\x01", 1);
    out_append(msg, (int)strlen(msg));
    out_append("\n", 1);
}

static void code_finish(int st)
{
    char m[120];
    if (WIFEXITED(st))
        snprintf(m, sizeof m, "[program finished, exit code %d]", WEXITSTATUS(st));
    else
        snprintf(m, sizeof m, "[program ended by signal %d]", WTERMSIG(st));
    out_sys(m);
    snprintf(run_status, sizeof run_status, "%s", m + 1);
    run_status[strlen(run_status) - 1] = 0;
    py_pid = 0;
    py_eof = 0;
    focus_in = 0;
    if (py_in >= 0) { close(py_in); py_in = -1; }
    out_scroll = 0;
    damage_win(APP_CODE);
}

static void code_data(int fd)
{
    char tmp[4096];
    ssize_t r = read(fd, tmp, sizeof tmp);
    if (r > 0) {
        out_append(tmp, (int)r);
        damage_win(APP_CODE);
        return;
    }
    if (r < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    ext_del(fd);
    close(fd);
    py_out = -1;
    int st;
    if (py_pid > 0 && waitpid(py_pid, &st, WNOHANG) == py_pid)
        code_finish(st);
    else
        py_eof = 1;   // output closed, but the process lingers: the tick reaps it
}

static void code_stop(void)
{
    if (py_pid <= 0)
        return;
    kill(-py_pid, SIGKILL);
    kill(py_pid, SIGKILL);
    int st;
    waitpid(py_pid, &st, 0);
    if (py_out >= 0) {
        ext_del(py_out);
        close(py_out);
        py_out = -1;
    }
    if (py_in >= 0) { close(py_in); py_in = -1; }
    py_pid = 0;
    py_eof = 0;
    focus_in = 0;
    out_sys("[stopped]");
    snprintf(run_status, sizeof run_status, "stopped");
    damage_win(APP_CODE);
}

static void code_start(int repl)
{
    if (py_pid > 0)
        code_stop();
    out_len = 0;
    out_scroll = 0;
    out_esc = 0;
    if (access(py_path(), X_OK) != 0) {
        out_sys("Python is not installed in this image.");
        out_sys("Rebuild it on your PC with:  ./build.sh all   (the build bundles Python from your Linux).");
        snprintf(run_status, sizeof run_status, "Python missing");
        damage_win(APP_CODE);
        return;
    }
    if (!repl) {
        if (!code_ed.path[0]) {
            out_sys("Open a .py file first (Files > New .py).");
            damage_win(APP_CODE);
            return;
        }
        ed_save(&code_ed);
    }
    int pin[2], pout[2];
    if (pipe(pin) < 0 || pipe(pout) < 0) {
        out_sys("Cannot create pipes.");
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        out_sys("Cannot start the program (fork failed).");
        close(pin[0]); close(pin[1]); close(pout[0]); close(pout[1]);
        return;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(pin[0], 0);
        dup2(pout[1], 1);
        dup2(pout[1], 2);
        close(pin[0]); close(pin[1]); close(pout[0]); close(pout[1]);
        if (chdir(home) < 0 && chdir("/") < 0)
            _exit(126);
        setenv("PYTHONUNBUFFERED", "1", 1);
        setenv("PATH", "/usr/bin:/bin", 1);
        setenv("TERM", "dumb", 1);
        setenv("HOME", home, 1);
        if (repl)
            execl(py_path(), "python3", "-i", "-u", "-q", (char *)NULL);
        else
            execl(py_path(), "python3", "-u", code_ed.path, (char *)NULL);
        dprintf(2, "cannot run %s: %s\n", py_path(), strerror(errno));
        _exit(127);
    }
    setpgid(pid, pid);
    close(pin[0]);
    close(pout[1]);
    fcntl(pout[0], F_SETFL, O_NONBLOCK);
    fcntl(pin[1], F_SETFL, O_NONBLOCK);
    fcntl(pout[0], F_SETFD, FD_CLOEXEC);
    fcntl(pin[1], F_SETFD, FD_CLOEXEC);
    py_pid = pid;
    py_out = pout[0];
    py_in = pin[1];
    py_eof = 0;
    ext_add(py_out, code_data);
    focus_in = 1;
    inp_len = 0;
    inp[0] = 0;
    snprintf(run_status, sizeof run_status, "running...");
    damage_win(APP_CODE);
}

static void code_send_line(void)
{
    if (py_pid <= 0 || py_in < 0)
        return;
    char line[300];
    int n = snprintf(line, sizeof line, "%s\n", inp);
    if (write(py_in, line, n) < 0 && errno != EAGAIN)
        out_sys("[the program is not reading input]");
    out_append(line, n);   // like a terminal, show what was typed
    inp_len = 0;
    inp[0] = 0;
    out_scroll = 0;
}

static void code_open_file(const char *path)
{
    ed_autosave(&code_ed);
    ed_load(&code_ed, path);
    focus_in = 0;
    open_window(APP_CODE);
}

static void code_new_file(const char *path)
{
    ed_autosave(&code_ed);
    ed_load(&code_ed, path);
    const char *tpl = "# New Python program. Press F5 to run it.\nprint(\"Hello from rybikOS!\")\n";
    code_ed.len = (int)strlen(tpl);
    memcpy(code_ed.buf, tpl, code_ed.len);
    code_ed.cur = code_ed.len;
    code_ed.mod = 1;
    ed_save(&code_ed);
    focus_in = 0;
    open_window(APP_CODE);
    files_refresh();
}

static void write_sample(const char *name, const char *body)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", home, name);
    struct stat st;
    if (stat(p, &st) == 0)
        return;
    FILE *f = fopen(p, "w");
    if (f) {
        fputs(body, f);
        fclose(f);
    }
}

static void code_samples(void)
{
    ed_init(&code_ed, 1, APP_CODE);
    out_buf = calloc(1, OUT_MAX);
    char marker[512];
    snprintf(marker, sizeof marker, "%s/.samples-v2", home);
    if (access(marker, F_OK) != 0) {
        write_sample("hello.py",
            "# Welcome to Code! Press F5 (or click Run) to run this program.\n"
            "name = input(\"What is your name? \")\n"
            "print(\"Hello,\", name + \"!\")\n"
            "\n"
            "for i in range(1, 6):\n"
            "    print(i, \"squared is\", i * i)\n");
        write_sample("primes.py",
            "# Prints all prime numbers below 100\n"
            "primes = []\n"
            "for n in range(2, 100):\n"
            "    if all(n % p for p in primes):\n"
            "        primes.append(n)\n"
            "print(primes)\n");
        write_sample("guess.py",
            "# Guess the number game\n"
            "import random\n"
            "secret = random.randint(1, 20)\n"
            "tries = 0\n"
            "while True:\n"
            "    guess = int(input(\"Guess a number from 1 to 20: \"))\n"
            "    tries += 1\n"
            "    if guess < secret:\n"
            "        print(\"Too low\")\n"
            "    elif guess > secret:\n"
            "        print(\"Too high\")\n"
            "    else:\n"
            "        print(\"You got it in\", tries, \"tries!\")\n"
            "        break\n");
        FILE *f = fopen(marker, "w");
        if (f)
            fclose(f);
    }
    char path[512];
    snprintf(path, sizeof path, "%s/hello.py", home);
    ed_load(&code_ed, path);
    code_ed.status[0] = 0;
}

/* ---- drawing */
static void code_draw(int cx, int cy, int cw, int ch, int focused)
{
    struct editor *e = &code_ed;
    int tbh = BTNH + 4 * S;
    toolbar_bg(cx, cy, cw, tbh);
    int bx = cx + 4 * S;
    tb_begin(bx, cy + 2 * S);
    tb_icon(IC_RUN, "Run this program (F5)", CS_RUN, 1, 0);
    tb_icon(IC_TERMINAL, "Open the Python prompt (REPL)", CS_REPL, 1, 0);
    tb_icon(IC_SQUARE, "Stop the running program (Ctrl+C)", CS_STOP, py_pid > 0, 0);
    tb_icon(IC_SAVE, "Save (Ctrl+S)", CS_SAVE, 1, 0);
    char head[400];
    snprintf(head, sizeof head, "%.380s%s", base_name(e->path[0] ? e->path : "(no file)"), e->ro ? " (read-only)" : e->mod ? " *" : "");
    text(tbx + 4 * S, cy + (tbh - CH) / 2, head, e->mod ? C_WARN : C_DIM);

    int inh = CH + 6 * S, hdh = CH + 4 * S;
    int rest = ch - tbh;
    int edh = rest * 55 / 100;
    int outh = rest - edh - hdh - inh;
    int ay = cy + tbh;
    ed_draw(e, cx, ay, cw, edh, focused && !focus_in);
    set_clip(cx, cy, cw, ch);
    ahot_nh(cx, ay, cw, edh, CS_EDIT);

    // output pane
    int hy = ay + edh;
    fill(cx, hy, cw, hdh, C_BODY);
    fill(cx, hy, cw, S, C_TASK_LINE);
    text(cx + 4 * S, hy + 2 * S, "Output", C_DIM);
    uint32_t sc = py_pid > 0 ? C_GOOD : C_DIM;
    text(cx + cw - ((int)strlen(run_status) + 1) * CW, hy + 2 * S, run_status, sc);
    int oy = hy + hdh;
    out_y0 = oy;
    out_y1 = oy + outh;
    fill(cx, oy, cw, outh, RGB(12, 14, 20));
    set_clip(cx, oy, cw, outh);
    int cols = imax(1, (cw - 8 * S) / CW), vis = imax(1, outh / CH);
    // wrap the output into rows
    static int roff[8192], rlen[8192], rcol[8192];
    int nr = 0, i = 0;
    while (i <= out_len) {
        int en = i;
        while (en < out_len && out_buf[en] != '\n')
            en++;
        int col = 0, s = i;
        if (en > i && out_buf[i] == 1) { col = 1; s = i + 1; }
        int len = en - s;
        int pos = 0;
        do {
            int n = imin(len - pos, cols);
            if (nr == 8192) {
                memmove(roff, roff + 1, sizeof(int) * 8191);
                memmove(rlen, rlen + 1, sizeof(int) * 8191);
                memmove(rcol, rcol + 1, sizeof(int) * 8191);
                nr--;
            }
            roff[nr] = s + pos; rlen[nr] = n; rcol[nr] = col;
            nr++;
            pos += n;
        } while (pos < len);
        if (en >= out_len)
            break;
        i = en + 1;
    }
    out_scroll = clampi(out_scroll, 0, imax(0, nr - vis));
    int first = imax(0, nr - vis - out_scroll);
    for (int r = 0; r < vis && first + r < nr; r++) {
        int k = first + r;
        uint32_t cc = rcol[k] ? C_DIM : C_TEXT;
        for (int c = 0; c < rlen[k]; c++)
            draw_char(cx + 4 * S + c * CW, oy + r * CH, (unsigned char)out_buf[roff[k] + c], cc, S);
    }
    if (nr == 0 || (nr == 1 && rlen[0] == 0 && !out_len))
        text(cx + 4 * S, oy + S, "Your program's output appears here.", RGB(80, 88, 110));
    set_clip(cx, cy, cw, ch);
    ahot_nh(cx, oy, cw, outh, CS_OUT);

    // input line
    int iy = oy + outh;
    fill(cx, iy, cw, inh, C_BODY);
    fill(cx, iy, cw, S, C_TASK_LINE);
    int ibx = cx + 4 * S, ibw = cw - 8 * S;
    fill(ibx, iy + 2 * S, ibw, inh - 4 * S, C_TEXT_BG);
    if (focus_in && py_pid > 0)
        outline(ibx, iy + 2 * S, ibw, inh - 4 * S, C_SEL, S);
    text(ibx + 3 * S, iy + 3 * S, py_pid > 0 ? ">" : "-", C_GOOD);
    int maxc = imax(1, (ibw - 6 * S) / CW - 2);
    int from = imax(0, inp_len - maxc);
    text(ibx + 3 * S + 2 * CW, iy + 3 * S, inp + from, C_TEXT);
    if (py_pid > 0 && focus_in && focused && blink)
        fill(ibx + 3 * S + (2 + inp_len - from) * CW, iy + 3 * S, 2 * S, CH, C_GOOD);
    else if (py_pid <= 0)
        text(ibx + 3 * S + 2 * CW, iy + 3 * S, "(type here while a program asks for input)", RGB(80, 88, 110));
    ahot_nh(cx, iy, cw, inh, CS_IN);
}

static void code_click(int sub, int x, int y, int btn)
{
    if (btn != 1)
        return;
    switch (sub) {
    case CS_RUN: code_start(0); break;
    case CS_REPL: code_start(1); break;
    case CS_STOP: code_stop(); break;
    case CS_SAVE: ed_save(&code_ed); break;
    case CS_EDIT: focus_in = 0; ed_click(&code_ed, x, y); break;
    case CS_OUT: case CS_IN: if (py_pid > 0) focus_in = 1; break;
    }
    damage_win(APP_CODE);
}

static int code_key(int code)
{
    if (ctrl_down() && code == KEY_C) {
        code_stop();
        damage_win(APP_CODE);
        return 1;
    }
    if (code == KEY_F5) {
        code_start(0);
        return 1;
    }
    if (focus_in && py_pid > 0) {
        if (code == KEY_ENTER || code == KEY_KPENTER)
            code_send_line();
        else if (code == KEY_BACKSPACE) {
            if (inp_len > 0) inp[--inp_len] = 0;
        } else if (code == KEY_ESC) {
            focus_in = 0;
        } else if (code == KEY_PAGEUP) {
            out_scroll += 8;
        } else if (code == KEY_PAGEDOWN) {
            out_scroll -= 8;
        } else if (ctrl_down() || alt_down()) {
            return 0;
        } else {
            char c = key_char(code);
            if (!c)
                return 0;
            if (inp_len < (int)sizeof inp - 2) {
                inp[inp_len++] = c;
                inp[inp_len] = 0;
            }
        }
        damage_win(APP_CODE);
        return 1;
    }
    struct ed_snap b;
    ed_snapshot(&code_ed, &b);
    int r = ed_key(&code_ed, code);
    if (r)
        ed_damage_after(&code_ed, &b, APP_CODE, 0);
    return r;
}

static void code_wheel(int dir)
{
    if (cur_y >= out_y0 && cur_y < out_y1)
        out_scroll -= dir * 3;
    else
        ed_wheel(&code_ed, dir);
    damage_win(APP_CODE);
}

static void code_tick(long now)
{
    (void)now;
    if (py_eof && py_pid > 0) {
        int st;
        if (waitpid(py_pid, &st, WNOHANG) == py_pid)
            code_finish(st);
    }
}

static void code_close(void)
{
    code_stop();
    ed_autosave(&code_ed);
}

static void code_title(char *out, size_t n)
{
    snprintf(out, n, "Code - %s%s", base_name(code_ed.path[0] ? code_ed.path : "(no file)"), code_ed.mod ? " *" : "");
}

static const struct app app_code_def = {"Code", "Code (Python)", 760, 560, code_draw, code_click, code_key, code_wheel,
                                        code_tick, NULL, code_close, code_title, 200};
