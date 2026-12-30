// rsh - the rybikOS shell, written from scratch.
// Single binary: a command interpreter plus the core commands as builtins.
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAXARGS 64

/* ---------- parsing ---------- */

// Splits line in place into argv. Supports 'single' and "double" quotes.
static int parse(char *line, char **argv)
{
    int n = 0;
    char *p = line;
    while (*p) {
        while (isspace((unsigned char)*p))
            p++;
        if (!*p || *p == '#')
            break;
        if (n >= MAXARGS - 1)
            break;
        argv[n++] = p;
        char *w = p;
        char q = 0;
        while (*p) {
            if (q) {
                if (*p == q) { q = 0; p++; }
                else *w++ = *p++;
            } else if (*p == '"' || *p == '\'') {
                q = *p++;
            } else if (isspace((unsigned char)*p)) {
                p++;
                break;
            } else {
                *w++ = *p++;
            }
        }
        *w = 0;
    }
    argv[n] = NULL;
    return n;
}

/* ---------- helpers ---------- */

static int err(const char *cmd, const char *what)
{
    fprintf(stderr, "%s: %s: %s\n", cmd, what, strerror(errno));
    return 1;
}

static int copy_fd(int in, int out)
{
    char buf[4096];
    ssize_t r;
    while ((r = read(in, buf, sizeof buf)) > 0) {
        char *b = buf;
        while (r > 0) {
            ssize_t w = write(out, b, r);
            if (w < 0)
                return -1;
            b += w;
            r -= w;
        }
    }
    return r < 0 ? -1 : 0;
}

static int cmpstr(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int dump_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 1;
    char buf[512];
    while (fgets(buf, sizeof buf, f))
        fputs(buf, stdout);
    fclose(f);
    return 0;
}

/* ---------- builtins ---------- */

static int b_help(int argc, char **argv)
{
    (void)argc; (void)argv;
    puts("rybikOS shell - built-in commands:\n"
         "  help                 show this list\n"
         "  ls [-a] [-l] [dir]   list files\n"
         "  cd [dir]             change directory\n"
         "  pwd                  print working directory\n"
         "  cat [file...]        print files\n"
         "  echo [text...]       print text (use > file or >> file to write)\n"
         "  mkdir dir...         make directories\n"
         "  rmdir dir...         remove empty directories\n"
         "  rm file...           remove files\n"
         "  touch file...        create files\n"
         "  cp src dst           copy a file\n"
         "  mv src dst           move/rename\n"
         "  clear                clear the screen\n"
         "  uname                kernel and system info\n"
         "  uptime               time since boot\n"
         "  free                 memory usage\n"
         "  ps                   list processes\n"
         "  mount                show mounted filesystems\n"
         "  date                 current date/time (UTC)\n"
         "  sync                 flush disk buffers\n"
         "  about                about rybikOS\n"
         "  poweroff | reboot    shut down / restart\n"
         "  exit                 go back to the menu\n"
         "Redirection: cmd > file, cmd >> file, cmd < file. Programs in /bin and /usr/bin also run (python = Python).\n"
         "Files you keep under /data (your home folder) are saved on the drive.");
    return 0;
}

static int b_about(int argc, char **argv)
{
    (void)argc; (void)argv;
    puts("rybikOS 1.0\n"
         "Linux kernel with an init system and shell written from scratch.");
    return 0;
}

static int b_cd(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : getenv("HOME");
    if (!dir)
        dir = "/";
    if (chdir(dir) < 0)
        return err("cd", dir);
    return 0;
}

static int b_pwd(int argc, char **argv)
{
    (void)argc; (void)argv;
    char buf[PATH_MAX];
    if (!getcwd(buf, sizeof buf))
        return err("pwd", "getcwd");
    puts(buf);
    return 0;
}

static int b_ls(int argc, char **argv)
{
    int all = 0, lng = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
        for (char *f = argv[i] + 1; *f; f++) {
            if (*f == 'a') all = 1;
            else if (*f == 'l') lng = 1;
            else { fprintf(stderr, "ls: unknown option -%c\n", *f); return 1; }
        }
    const char *dir = i < argc ? argv[i] : ".";

    DIR *d = opendir(dir);
    if (!d)
        return err("ls", dir);
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!all && e->d_name[0] == '.')
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            names = realloc(names, cap * sizeof *names);
            if (!names) { closedir(d); return 1; }
        }
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof *names, cmpstr);

    for (size_t k = 0; k < n; k++) {
        char path[PATH_MAX];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", dir, names[k]);
        int ok = lstat(path, &st) == 0;
        char suffix = (ok && S_ISDIR(st.st_mode)) ? '/' : 0;
        if (lng && ok)
            printf("%06o %10lld  %s%c\n", (unsigned)st.st_mode, (long long)st.st_size, names[k], suffix);
        else if (suffix)
            printf("%s%c\n", names[k], suffix);
        else
            printf("%s\n", names[k]);
        free(names[k]);
    }
    free(names);
    return 0;
}

static int b_cat(int argc, char **argv)
{
    if (argc == 1)
        return copy_fd(0, 1) < 0;
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0) { rc = err("cat", argv[i]); continue; }
        if (copy_fd(fd, 1) < 0) rc = err("cat", argv[i]);
        close(fd);
    }
    return rc;
}

static int b_echo(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        printf("%s%s", i > 1 ? " " : "", argv[i]);
    putchar('\n');
    return 0;
}

static int b_mkdir(int argc, char **argv)
{
    int rc = 0;
    if (argc < 2) { fputs("usage: mkdir dir...\n", stderr); return 1; }
    for (int i = 1; i < argc; i++)
        if (mkdir(argv[i], 0755) < 0) rc = err("mkdir", argv[i]);
    return rc;
}

static int b_rmdir(int argc, char **argv)
{
    int rc = 0;
    if (argc < 2) { fputs("usage: rmdir dir...\n", stderr); return 1; }
    for (int i = 1; i < argc; i++)
        if (rmdir(argv[i]) < 0) rc = err("rmdir", argv[i]);
    return rc;
}

static int b_rm(int argc, char **argv)
{
    int rc = 0;
    if (argc < 2) { fputs("usage: rm file...\n", stderr); return 1; }
    for (int i = 1; i < argc; i++)
        if (unlink(argv[i]) < 0) rc = err("rm", argv[i]);
    return rc;
}

static int b_touch(int argc, char **argv)
{
    int rc = 0;
    if (argc < 2) { fputs("usage: touch file...\n", stderr); return 1; }
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
        if (fd < 0) { rc = err("touch", argv[i]); continue; }
        close(fd);
    }
    return rc;
}

static int b_cp(int argc, char **argv)
{
    if (argc != 3) { fputs("usage: cp src dst\n", stderr); return 1; }
    int in = open(argv[1], O_RDONLY);
    if (in < 0)
        return err("cp", argv[1]);
    int out = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { close(in); return err("cp", argv[2]); }
    int rc = copy_fd(in, out) < 0 ? err("cp", "copy failed") : 0;
    close(in);
    close(out);
    return rc;
}

static int b_mv(int argc, char **argv)
{
    if (argc != 3) { fputs("usage: mv src dst\n", stderr); return 1; }
    if (rename(argv[1], argv[2]) < 0)
        return err("mv", argv[1]);
    return 0;
}

static int b_clear(int argc, char **argv)
{
    (void)argc; (void)argv;
    fputs("\033[H\033[2J", stdout);
    return 0;
}

static int b_uname(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct utsname u;
    if (uname(&u) < 0)
        return err("uname", "uname");
    printf("rybikOS %s %s %s\n", u.nodename, u.release, u.machine);
    return 0;
}

static int b_uptime(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct sysinfo si;
    if (sysinfo(&si) < 0)
        return err("uptime", "sysinfo");
    long s = si.uptime;
    printf("up %ldh %ldm %lds\n", s / 3600, (s % 3600) / 60, s % 60);
    return 0;
}

static int b_free(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct sysinfo si;
    if (sysinfo(&si) < 0)
        return err("free", "sysinfo");
    unsigned long unit = si.mem_unit ? si.mem_unit : 1;
    unsigned long total = si.totalram * unit / 1024;
    unsigned long freer = si.freeram * unit / 1024;
    printf("total: %lu KiB\nused:  %lu KiB\nfree:  %lu KiB\n", total, total - freer, freer);
    return 0;
}

static int b_ps(int argc, char **argv)
{
    (void)argc; (void)argv;
    DIR *d = opendir("/proc");
    if (!d)
        return err("ps", "/proc");
    printf("%6s  %s\n", "PID", "NAME");
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        char path[300], name[256] = "?";
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        FILE *f = fopen(path, "r");
        if (f) {
            if (fgets(name, sizeof name, f))
                name[strcspn(name, "\n")] = 0;
            fclose(f);
        }
        printf("%6s  %s\n", e->d_name, name);
    }
    closedir(d);
    return 0;
}

static int b_mount(int argc, char **argv)
{
    (void)argc; (void)argv;
    if (dump_file("/proc/mounts"))
        return err("mount", "/proc/mounts");
    return 0;
}

static int b_date(int argc, char **argv)
{
    (void)argc; (void)argv;
    time_t t = time(NULL);
    char buf[64];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S UTC", gmtime(&t));
    puts(buf);
    return 0;
}

static int b_sync(int argc, char **argv)
{
    (void)argc; (void)argv;
    sync();
    return 0;
}

static int b_poweroff(int argc, char **argv)
{
    (void)argc; (void)argv;
    puts("Powering off...");
    sync();
    reboot(RB_POWER_OFF);
    return err("poweroff", "reboot");
}

static int b_reboot(int argc, char **argv)
{
    (void)argc; (void)argv;
    puts("Rebooting...");
    sync();
    reboot(RB_AUTOBOOT);
    return err("reboot", "reboot");
}

static int b_exit(int argc, char **argv)
{
    (void)argc; (void)argv;
    exit(0);
}

typedef int (*builtin_fn)(int, char **);
static const struct { const char *name; builtin_fn fn; } builtins[] = {
    {"help", b_help}, {"about", b_about}, {"cd", b_cd}, {"pwd", b_pwd},
    {"ls", b_ls}, {"cat", b_cat}, {"echo", b_echo}, {"mkdir", b_mkdir},
    {"rmdir", b_rmdir}, {"rm", b_rm}, {"touch", b_touch}, {"cp", b_cp},
    {"mv", b_mv}, {"clear", b_clear}, {"uname", b_uname}, {"uptime", b_uptime},
    {"free", b_free}, {"ps", b_ps}, {"mount", b_mount}, {"date", b_date},
    {"sync", b_sync}, {"poweroff", b_poweroff}, {"reboot", b_reboot},
    {"exit", b_exit}, {NULL, NULL},
};

/* ---------- execution ---------- */

// Pulls "<", ">", ">>" and their filenames out of argv and opens them.
// Returns 0 on success; fills in_fd/out_fd (-1 if not redirected).
static int extract_redirects(int *argc, char **argv, int *in_fd, int *out_fd)
{
    *in_fd = *out_fd = -1;
    int w = 0;
    for (int i = 0; i < *argc; i++) {
        int is_in = !strcmp(argv[i], "<");
        int is_out = !strcmp(argv[i], ">");
        int is_app = !strcmp(argv[i], ">>");
        if (!is_in && !is_out && !is_app) {
            argv[w++] = argv[i];
            continue;
        }
        if (i + 1 >= *argc) {
            fputs("rsh: missing filename after redirection\n", stderr);
            return -1;
        }
        const char *file = argv[++i];
        int fd;
        if (is_in) {
            fd = open(file, O_RDONLY);
            if (fd >= 0) { if (*in_fd >= 0) close(*in_fd); *in_fd = fd; }
        } else {
            fd = open(file, O_WRONLY | O_CREAT | (is_app ? O_APPEND : O_TRUNC), 0644);
            if (fd >= 0) { if (*out_fd >= 0) close(*out_fd); *out_fd = fd; }
        }
        if (fd < 0) {
            fprintf(stderr, "rsh: %s: %s\n", file, strerror(errno));
            return -1;
        }
    }
    argv[w] = NULL;
    *argc = w;
    return 0;
}

static int run_external(char **argv)
{
    char path[PATH_MAX];
    if (strchr(argv[0], '/'))
        snprintf(path, sizeof path, "%s", argv[0]);
    else {
        // programs live in /bin (ours) and /usr/bin (Python); "python" is short for python3
        const char *name = !strcmp(argv[0], "python") ? "python3" : argv[0];
        snprintf(path, sizeof path, "/bin/%s", name);
        if (access(path, X_OK) != 0)
            snprintf(path, sizeof path, "/usr/bin/%s", name);
    }

    pid_t pid = fork();
    if (pid < 0)
        return err("rsh", "fork");
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);   // Ctrl-C stops the program, not the shell
        execv(path, argv);
        fprintf(stderr, "rsh: %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static int execute(int argc, char **argv)
{
    int in_fd, out_fd;
    if (extract_redirects(&argc, argv, &in_fd, &out_fd) < 0) {
        if (in_fd >= 0) close(in_fd);
        if (out_fd >= 0) close(out_fd);
        return 1;
    }
    if (argc == 0)
        return 0;

    // Temporarily redirect our own stdio so builtins and children both see it.
    int save_in = -1, save_out = -1;
    fflush(stdout);
    if (in_fd >= 0) { save_in = dup(0); dup2(in_fd, 0); close(in_fd); }
    if (out_fd >= 0) { save_out = dup(1); dup2(out_fd, 1); close(out_fd); }

    int rc = -1;
    for (int i = 0; builtins[i].name; i++)
        if (!strcmp(argv[0], builtins[i].name)) {
            rc = builtins[i].fn(argc, argv);
            break;
        }
    if (rc < 0)
        rc = run_external(argv);

    fflush(stdout);
    if (save_in >= 0) { dup2(save_in, 0); close(save_in); }
    if (save_out >= 0) { dup2(save_out, 1); close(save_out); }
    return rc;
}

int main(void)
{
    char line[1024];
    char cwd[PATH_MAX];
    int tty = isatty(0);

    signal(SIGINT, SIG_IGN);

    for (;;) {
        if (tty) {
            if (!getcwd(cwd, sizeof cwd))
                strcpy(cwd, "?");
            printf("rybikOS:%s# ", cwd);
            fflush(stdout);
        }
        if (!fgets(line, sizeof line, stdin)) {
            if (tty)
                putchar('\n');
            return 0;
        }
        char *argv[MAXARGS];
        int argc = parse(line, argv);
        if (argc == 0)
            continue;
        execute(argc, argv);
    }
}
