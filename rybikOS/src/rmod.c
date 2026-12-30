// rmod - rybikOS kernel module loader, written from scratch.
//
//   rmod watch                  load the drivers for every device that exists now and for every device that
//                               appears later (USB plug-in...). Runs in the background from init.
//                               Until it gets SIGUSR1 it skips network drivers (their firmware lives on the
//                               data partition, which is not mounted yet); SIGUSR1 releases them.
//   rmod coldplug [early]       one pass over the devices that exist now
//   rmod load NAME [params]     load one module (a name or an alias) and what it needs
//   modprobe [-q] NAME [params] same as "rmod load"; /sbin/modprobe is a link to this program, so the
//                               kernel's own module requests (crypto algorithms...) work too
//
// Modules are the Ubuntu kernel's signed .ko.zst files; finit_module() decompresses them itself.
// Testing: RMOD_ROOT=/prefix RMOD_REL=6.8.0-x RMOD_SYS=/fake/sys RMOD_DRY=1 prints what would be loaded.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#ifndef MODULE_INIT_COMPRESSED_FILE
#define MODULE_INIT_COMPRESSED_FILE 4
#endif

typedef struct {
    char *path;         // relative to the modules directory, e.g. kernel/net/wireless/cfg80211.ko.zst
    char name[96];      // module name, '-' turned into '_'
    int *deps;
    int ndeps;
    int state;          // 0 untried, 1 loaded or already there, -1 failed
} mod_t;

typedef struct {
    char *pattern;
    char *module;
} alias_t;

static mod_t *mods;
static int nmods;
static alias_t *aliases;
static int naliases;
static char **builtin;          // names of modules that are built into the kernel
static int nbuiltin;
static char moddir[512];
static const char *sysdir = "/sys";
static int dry, quiet, early_only = 1;
static volatile sig_atomic_t got_usr1;
static FILE *logfp;

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
    va_list ap;
    if (!logfp)
        return;
    va_start(ap, fmt);
    vfprintf(logfp, fmt, ap);
    va_end(ap);
    fputc('\n', logfp);
    fflush(logfp);
}

static char *slurp(const char *path, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    size_t cap = 1 << 16, n = 0;
    char *buf = malloc(cap + 1);
    while (buf) {
        if (n == cap) {
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
        }
        ssize_t r = read(fd, buf + n, cap - n);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            buf = NULL;
            break;
        }
        if (r == 0)
            break;
        n += (size_t)r;
    }
    close(fd);
    if (!buf)
        return NULL;
    buf[n] = 0;
    if (len)
        *len = n;
    return buf;
}

// "kernel/x/foo-bar.ko.zst" -> "foo_bar"
static void module_name(const char *path, char *out, size_t cap)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    size_t i = 0;
    for (; b[i] && i + 1 < cap; i++) {
        if (b[i] == '.' && b[i + 1] == 'k' && b[i + 2] == 'o')
            break;
        out[i] = b[i] == '-' ? '_' : b[i];
    }
    out[i] = 0;
}

static int find_path(const char *path)
{
    for (int i = 0; i < nmods; i++)
        if (!strcmp(mods[i].path, path))
            return i;
    return -1;
}

static int find_name(const char *name)
{
    char norm[96];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof norm; i++)
        norm[i] = name[i] == '-' ? '_' : name[i];
    norm[i] = 0;
    for (int k = 0; k < nmods; k++)
        if (!strcmp(mods[k].name, norm))
            return k;
    return -1;
}

static int is_builtin(const char *name)
{
    char norm[96];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof norm; i++)
        norm[i] = name[i] == '-' ? '_' : name[i];
    norm[i] = 0;
    for (int k = 0; k < nbuiltin; k++)
        if (!strcmp(builtin[k], norm))
            return 1;
    return 0;
}

static int load_tables(void)
{
    char p[600];
    size_t len;
    snprintf(p, sizeof p, "%s/modules.dep", moddir);
    char *dep = slurp(p, &len);
    if (!dep)
        return -1;

    // pass 1: the module list
    int lines = 0;
    for (char *s = dep; *s; s++)
        if (*s == '\n')
            lines++;
    mods = calloc((size_t)lines + 1, sizeof *mods);
    if (!mods)
        return -1;
    char *save = NULL;
    char *copy = strdup(dep);
    for (char *ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(ln, ':');
        if (!colon)
            continue;
        *colon = 0;
        mods[nmods].path = strdup(ln);
        module_name(ln, mods[nmods].name, sizeof mods[nmods].name);
        nmods++;
    }
    free(copy);
    // pass 2: the dependencies
    save = NULL;
    int idx = 0;
    for (char *ln = strtok_r(dep, "\n", &save); ln && idx < nmods; ln = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(ln, ':');
        if (!colon)
            continue;
        char *rest = colon + 1;
        int cnt = 0;
        for (char *q = rest; *q; q++)
            if (*q != ' ' && (q == rest || q[-1] == ' '))
                cnt++;
        mods[idx].deps = calloc((size_t)cnt + 1, sizeof(int));
        char *sv2 = NULL;
        for (char *d = strtok_r(rest, " ", &sv2); d; d = strtok_r(NULL, " ", &sv2)) {
            int k = find_path(d);
            if (k >= 0 && mods[idx].deps)
                mods[idx].deps[mods[idx].ndeps++] = k;
        }
        idx++;
    }
    free(dep);

    snprintf(p, sizeof p, "%s/modules.alias", moddir);
    char *al = slurp(p, &len);
    if (al) {
        int n = 0;
        for (char *s = al; *s; s++)
            if (*s == '\n')
                n++;
        aliases = calloc((size_t)n + 1, sizeof *aliases);
        char *sv = NULL;
        for (char *ln = strtok_r(al, "\n", &sv); ln && aliases; ln = strtok_r(NULL, "\n", &sv)) {
            if (strncmp(ln, "alias ", 6) != 0)
                continue;
            char *pat = ln + 6;
            char *sp = strchr(pat, ' ');
            if (!sp)
                continue;
            *sp = 0;
            aliases[naliases].pattern = pat;
            aliases[naliases].module = sp + 1;
            naliases++;
        }
        // (al is kept: the alias strings point into it)
    }

    snprintf(p, sizeof p, "%s/modules.builtin", moddir);
    char *bi = slurp(p, &len);
    if (bi) {
        int n = 0;
        for (char *s = bi; *s; s++)
            if (*s == '\n')
                n++;
        builtin = calloc((size_t)n + 1, sizeof *builtin);
        char *sv = NULL;
        for (char *ln = strtok_r(bi, "\n", &sv); ln && builtin; ln = strtok_r(NULL, "\n", &sv)) {
            char nm[96];
            module_name(ln, nm, sizeof nm);
            builtin[nbuiltin++] = strdup(nm);
        }
        free(bi);
    }
    return 0;
}

static int has_suffix(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

static int load_idx(int i, const char *params, int depth)
{
    if (mods[i].state)
        return mods[i].state > 0 ? 0 : -1;
    mods[i].state = 1;      // set first: a dependency loop cannot recurse forever
    if (depth < 16)
        for (int d = 0; d < mods[i].ndeps; d++)
            load_idx(mods[i].deps[d], "", depth + 1);

    if (dry) {
        printf("load %s%s%s\n", mods[i].path, params && *params ? " " : "", params ? params : "");
        return 0;
    }
    char full[1100];
    snprintf(full, sizeof full, "%s/%s", moddir, mods[i].path);
    int fd = open(full, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        mods[i].state = -1;
        logmsg("%s: cannot open: %s", mods[i].name, strerror(errno));
        return -1;
    }
    int flags = (has_suffix(full, ".zst") || has_suffix(full, ".xz") || has_suffix(full, ".gz")) ? MODULE_INIT_COMPRESSED_FILE : 0;
    long r = syscall(SYS_finit_module, fd, params ? params : "", flags);
    int e = errno;
    close(fd);
    if (r < 0 && e != EEXIST) {
        mods[i].state = -1;
        logmsg("%s: failed: %s", mods[i].name, strerror(e));
        return -1;
    }
    if (r == 0)
        logmsg("%s: loaded", mods[i].name);
    return 0;
}

// Loads every module whose alias matches the modalias string. Returns how many matched.
static int load_modalias(const char *ma, int defer_net)
{
    int hits = 0;
    size_t pre = 0;
    while (ma[pre] && ma[pre] != ':')
        pre++;
    for (int a = 0; a < naliases; a++) {
        const char *pat = aliases[a].pattern;
        if (pre && strncmp(pat, ma, pre + 1) != 0)      // different bus: skip quickly
            continue;
        if (fnmatch(pat, ma, 0) != 0)
            continue;
        int i = find_name(aliases[a].module);
        if (i < 0 || mods[i].state)
            continue;
        if (defer_net && !strncmp(mods[i].path, "kernel/drivers/net/", 19))
            continue;       // needs firmware from the data partition: later
        hits++;
        load_idx(i, "", 0);
    }
    return hits;
}

static void walk(const char *dir, int depth, int defer_net, int *count)
{
    if (depth > 14)
        return;
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2])))
            continue;
        char sub[1024];
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        unsigned char t = e->d_type;
        if (t == DT_UNKNOWN) {
            struct stat st;
            if (lstat(sub, &st) == 0)
                t = S_ISDIR(st.st_mode) ? DT_DIR : S_ISREG(st.st_mode) ? DT_REG : 0;
        }
        if (t == DT_DIR) {
            walk(sub, depth + 1, defer_net, count);
        } else if (t == DT_REG && !strcmp(e->d_name, "modalias")) {
            char buf[1024];
            int fd = open(sub, O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                continue;
            ssize_t r = read(fd, buf, sizeof buf - 1);
            close(fd);
            if (r <= 0)
                continue;
            buf[r] = 0;
            char *nl = strchr(buf, '\n');
            if (nl)
                *nl = 0;
            (*count)++;
            load_modalias(buf, defer_net);
        }
    }
    closedir(d);
}

static void coldplug(int defer_net)
{
    char root[600];
    int count = 0;
    snprintf(root, sizeof root, "%s/devices", sysdir);
    walk(root, 0, defer_net, &count);
}

// "load NAME": a module name first, then an alias.
static int load_named(const char *name, const char *params)
{
    int i = find_name(name);
    if (i >= 0)
        return load_idx(i, params, 0);
    int hits = 0;
    for (int a = 0; a < naliases; a++) {
        if (fnmatch(aliases[a].pattern, name, 0) != 0)
            continue;
        int k = find_name(aliases[a].module);
        if (k >= 0) {
            hits++;
            load_idx(k, params, 0);
        }
    }
    if (hits)
        return 0;
    if (is_builtin(name))
        return 0;
    if (!quiet)
        fprintf(stderr, "modprobe: module %s not found\n", name);
    return 1;
}

static void on_usr1(int sig)
{
    (void)sig;
    got_usr1 = 1;
}

static void handle_uevent(char *msg, ssize_t n)
{
    if (strncmp(msg, "add@", 4) != 0)
        return;
    for (char *p = msg; p < msg + n;) {
        if (!strncmp(p, "MODALIAS=", 9)) {
            load_modalias(p + 9, early_only);
            return;
        }
        p += strlen(p) + 1;
    }
}

static int watch(void)
{
    int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (s >= 0) {
        struct sockaddr_nl sa;
        memset(&sa, 0, sizeof sa);
        sa.nl_family = AF_NETLINK;
        sa.nl_groups = 1;
        int sz = 1 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
        if (bind(s, (struct sockaddr *)&sa, sizeof sa) < 0) {
            close(s);
            s = -1;
        }
    }
    coldplug(early_only);
    // USB devices show up a moment after their controller's driver is there: look again a few times
    for (int k = 0; k < 4; k++) {
        usleep(400000);
        coldplug(early_only);
    }
    for (;;) {
        if (got_usr1) {
            got_usr1 = 0;
            early_only = 0;
            coldplug(0);
            usleep(500000);
            coldplug(0);
        }
        if (s < 0) {            // no uevent socket: poll the devices every 2 seconds instead
            sleep(2);
            coldplug(early_only);
            continue;
        }
        struct pollfd pf = { .fd = s, .events = POLLIN };
        int r = poll(&pf, 1, 5000);
        if (r > 0 && (pf.revents & POLLIN)) {
            char buf[8192];
            ssize_t n = recv(s, buf, sizeof buf - 1, 0);
            if (n > 0) {
                buf[n] = 0;
                handle_uevent(buf, n);
            }
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *self = strrchr(argv[0], '/');
    self = self ? self + 1 : argv[0];
    const char *root = getenv("RMOD_ROOT");
    const char *rel = getenv("RMOD_REL");
    struct utsname u;
    if (!rel) {
        if (uname(&u) != 0)
            return 1;
        rel = u.release;
    }
    if (getenv("RMOD_SYS"))
        sysdir = getenv("RMOD_SYS");
    dry = getenv("RMOD_DRY") != NULL;
    signal(SIGUSR1, on_usr1);       // init sends this once the data partition (and the firmware) is there
    snprintf(moddir, sizeof moddir, "%s/lib/modules/%s", root ? root : "", rel);

    int a = 1;
    const char *cmd = NULL;
    if (!strcmp(self, "modprobe")) {
        cmd = "load";
        while (a < argc && argv[a][0] == '-') {
            if (!strcmp(argv[a], "--"))
                { a++; break; }
            if (strchr(argv[a], 'q'))
                quiet = 1;
            if (strchr(argv[a], 'r'))       // removing modules is not supported (and never needed)
                return 0;
            a++;
        }
        if (a < argc && !strcmp(argv[a], "--"))
            a++;
    } else {
        if (argc < 2) {
            fprintf(stderr, "usage: rmod watch | coldplug [early] | load NAME [params]\n");
            return 2;
        }
        cmd = argv[a++];
    }

    logfp = dry ? NULL : fopen("/run/rmod.log", "a");

    if (load_tables() < 0) {
        if (!quiet)
            fprintf(stderr, "%s: no module tables in %s\n", self, moddir);
        logmsg("no module tables in %s", moddir);
        return 1;
    }

    if (!strcmp(cmd, "watch"))
        return watch();
    if (!strcmp(cmd, "coldplug")) {
        coldplug(a < argc && !strcmp(argv[a], "early"));
        return 0;
    }
    if (!strcmp(cmd, "match")) {        // test helper: rmod match MODALIAS...
        for (; a < argc; a++)
            load_modalias(argv[a], 0);
        return 0;
    }
    if (!strcmp(cmd, "load")) {
        if (a >= argc)
            return 2;
        char params[1024] = "";
        for (int k = a + 1; k < argc; k++) {
            size_t l = strlen(params);
            snprintf(params + l, sizeof params - l, "%s%s", l ? " " : "", argv[k]);
        }
        return load_named(argv[a], params);
    }
    fprintf(stderr, "rmod: unknown command %s\n", cmd);
    return 2;
}
