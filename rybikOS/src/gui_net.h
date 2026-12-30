// gui_net.h - Network app: Wi-Fi scan / connect, status of every network device, and a log for diagnosing problems.
// Included by rgui.c (single translation unit). Talks to wpa_supplicant through its control socket
// and reads the state file written by the rnet daemon.
#include <sys/klog.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/un.h>

#ifdef RGUI_TEST
#define WPA_DIR (getenv("RGUI_WPA_DIR") ? getenv("RGUI_WPA_DIR") : "/run/wpa_supplicant")
#define RNET_DIR (getenv("RGUI_RNET_DIR") ? getenv("RGUI_RNET_DIR") : "/run/rnet")
#else
#define WPA_DIR "/run/wpa_supplicant"
#define RNET_DIR "/run/rnet"
#endif

#ifdef RGUI_TEST
#define SYSROOT (getenv("RGUI_SYSROOT") ? getenv("RGUI_SYSROOT") : "")
#else
#define SYSROOT ""
#endif

struct wnet {
    char ssid[100];      /* as printed by wpa_supplicant (non-ASCII bytes appear as \xNN) */
    int sig;             /* dBm */
    char flags[120];
    int saved, nid, cur, tempdis;
};
#define MAX_WNETS 64
static struct wnet wnets[MAX_WNETS];
static int nwnets, wsel, wscroll;

struct nstate { char name[32], kind[8], st[12], ip[40], gw[40], dns[120], mac[24]; };
static struct nstate nst[8];
static int nnst, rf_hard;

static long wdiag_t;
static void net_diag(void);
static char wifi_if[40];            /* wpa_supplicant control socket found for this interface */
static char wpa_state[40], wpa_ssid[100], wpa_ip[40];
static int wview;                   /* 0 = networks, 1 = log */
static int wprompt, wshow, wplen;   /* password prompt */
static char wpw[100];
static char wmsg[220];
static long wlast_scan;
static char wsnap[4096];            /* summary of what is on screen: repaint only when it changes */
static char wlog[24000];
static int wlog_scroll, wlog_lines;
enum { NS_SCAN = 1, NS_CONNECT, NS_DISCONNECT, NS_FORGET, NS_LOG, NS_ROW = 100 };

static void wmsg_set(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void wmsg_set(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(wmsg, sizeof wmsg, fmt, ap);
    va_end(ap);
}

/* ---- wpa_supplicant control interface: one datagram out, one datagram back */
static int wpa_cmd(const char *cmd, char *out, size_t on, int to_ms)
{
    if (out && on)
        out[0] = 0;
    if (!wifi_if[0])
        return -1;
    char peer[300], me[100];
    snprintf(peer, sizeof peer, "%.200s/%.39s", WPA_DIR, wifi_if);
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(me, sizeof me, "/tmp/rgui-wpa-%d", (int)getpid());
    snprintf(a.sun_path, sizeof a.sun_path, "%s", me);
    unlink(me);
    int ok = -1;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
        struct sockaddr_un b;
        memset(&b, 0, sizeof b);
        b.sun_family = AF_UNIX;
        snprintf(b.sun_path, sizeof b.sun_path, "%.60s/%.30s", WPA_DIR, wifi_if);
        (void)peer;
        if (connect(s, (struct sockaddr *)&b, sizeof b) == 0 && send(s, cmd, strlen(cmd), 0) >= 0) {
            struct pollfd pf = {s, POLLIN, 0};
            if (poll(&pf, 1, to_ms) > 0) {
                char buf[16384];
                ssize_t n = recv(s, buf, sizeof buf - 1, 0);
                if (n >= 0) {
                    buf[n] = 0;
                    if (out && on) {
                        snprintf(out, on, "%s", buf);
                    }
                    ok = 0;
                }
            }
        }
    }
    close(s);
    unlink(me);
    return ok;
}

static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

/* turns wpa_supplicant's \xNN escapes back into bytes; returns length */
static int ssid_decode(const char *in, unsigned char *out, int max)
{
    int n = 0;
    for (; *in && n < max; in++) {
        if (in[0] == '\\' && in[1] == 'x' && isxdigit((unsigned char)in[2]) && isxdigit((unsigned char)in[3])) {
            char h[3] = {in[2], in[3], 0};
            out[n++] = (unsigned char)strtol(h, NULL, 16);
            in += 3;
        } else if (in[0] == '\\' && (in[1] == '\\' || in[1] == '"')) {
            out[n++] = (unsigned char)in[1];
            in++;
        } else
            out[n++] = (unsigned char)*in;
    }
    return n;
}

static void find_wpa_socket(void)
{
    wifi_if[0] = 0;
    DIR *d = opendir(WPA_DIR);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') {
            snprintf(wifi_if, sizeof wifi_if, "%.39s", e->d_name);
            break;
        }
    closedir(d);
}

static void read_nstate(void)
{
    nnst = 0;
    rf_hard = 0;
    char p[300];
    snprintf(p, sizeof p, "%.200s/state", RNET_DIR);
    FILE *f = fopen(p, "r");
    if (!f)
        return;
    char l[400];
    while (fgets(l, sizeof l, f) && nnst < 8) {
        if (l[0] == '#')
            continue;
        if (starts(l, "!rfkill hard")) {
            rf_hard = 1;
            continue;
        }
        struct nstate *n = &nst[nnst];
        if (sscanf(l, "%31s %7s %11s %39s %39s %119s %23s", n->name, n->kind, n->st, n->ip, n->gw, n->dns, n->mac) >= 7)
            nnst++;
    }
    fclose(f);
}

static int cmp_wnet(const void *a, const void *b)
{
    const struct wnet *x = a, *y = b;
    if (x->cur != y->cur)
        return y->cur - x->cur;
    return y->sig - x->sig;
}

/* SSID as readable ASCII for the screen (accents dropped, odd bytes shown as ?) */
static void wnet_display(const struct wnet *n, char *out, size_t on)
{
    unsigned char raw[100];
    int rl = ssid_decode(n->ssid, raw, 99);
    raw[rl] = 0;
    utf8_ascii((char *)raw, out, on);
}

static int wnet_secured(const struct wnet *n) { return strstr(n->flags, "WPA") || strstr(n->flags, "RSN") || strstr(n->flags, "SAE") || strstr(n->flags, "WEP"); }
static int wnet_eap(const struct wnet *n) { return strstr(n->flags, "EAP") != NULL; }

static const char *wnet_sec_name(const struct wnet *n)
{
    if (strstr(n->flags, "EAP")) return "Enterprise";
    if (strstr(n->flags, "SAE")) return strstr(n->flags, "PSK") ? "WPA2/3" : "WPA3";
    if (strstr(n->flags, "WPA2") || strstr(n->flags, "RSN")) return "WPA2";
    if (strstr(n->flags, "WPA")) return "WPA";
    if (strstr(n->flags, "WEP")) return "WEP";
    if (strstr(n->flags, "OWE")) return "OWE";
    return "Open";
}

/* Reads everything from the system: devices, status, scan results, saved networks. */
static void net_refresh(int force_scan)
{
    read_nstate();
    find_wpa_socket();
    wpa_state[0] = wpa_ssid[0] = wpa_ip[0] = 0;
    long now = now_ms();
    struct wnet old[MAX_WNETS];
    int nold = nwnets;
    memcpy(old, wnets, sizeof old);
    char selssid[100] = "";
    if (wsel >= 0 && wsel < nwnets)
        snprintf(selssid, sizeof selssid, "%s", wnets[wsel].ssid);
    nwnets = 0;
    (void)nold; (void)old;
    if (wifi_if[0]) {
        static char buf[16384];
        if (wpa_cmd("STATUS", buf, sizeof buf, 300) == 0) {
            for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n")) {
                if (starts(l, "wpa_state=")) snprintf(wpa_state, sizeof wpa_state, "%s", l + 10);
                else if (starts(l, "ssid=")) snprintf(wpa_ssid, sizeof wpa_ssid, "%s", l + 5);
                else if (starts(l, "ip_address=")) snprintf(wpa_ip, sizeof wpa_ip, "%s", l + 11);
            }
        }
        if (force_scan || now - wlast_scan > 10000) {
            wpa_cmd("SCAN", buf, sizeof buf, 300);
            wlast_scan = now;
        }
        if (wpa_cmd("SCAN_RESULTS", buf, sizeof buf, 400) == 0) {
            int first = 1;
            for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n")) {
                if (first) { first = 0; continue; }   /* header line */
                char *f[5] = {0};
                int k = 0;
                char *p = l;
                while (k < 5) {
                    f[k++] = p;
                    char *t = strchr(p, '\t');
                    if (!t || k == 5)
                        break;
                    *t = 0;
                    p = t + 1;
                }
                if (k < 5 || !f[4][0] || starts(f[4], "\\x00"))
                    continue;   /* hidden network */
                int dup = -1;
                for (int i = 0; i < nwnets; i++)
                    if (!strcmp(wnets[i].ssid, f[4])) { dup = i; break; }
                int sig = atoi(f[2]);
                if (dup >= 0) {
                    if (sig > wnets[dup].sig) {
                        wnets[dup].sig = sig;
                        snprintf(wnets[dup].flags, sizeof wnets[dup].flags, "%s", f[3]);
                    }
                    continue;
                }
                if (nwnets >= MAX_WNETS)
                    continue;
                struct wnet *n = &wnets[nwnets++];
                memset(n, 0, sizeof *n);
                snprintf(n->ssid, sizeof n->ssid, "%s", f[4]);
                snprintf(n->flags, sizeof n->flags, "%s", f[3]);
                n->sig = sig;
                n->nid = -1;
            }
        }
        if (wpa_cmd("LIST_NETWORKS", buf, sizeof buf, 300) == 0) {
            int first = 1;
            for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n")) {
                if (first) { first = 0; continue; }
                char *id = l, *ssid = strchr(l, '\t');
                if (!ssid) continue;
                *ssid++ = 0;
                char *bssid = strchr(ssid, '\t');
                if (!bssid) continue;
                *bssid++ = 0;
                char *flags = strchr(bssid, '\t');
                flags = flags ? flags + 1 : (char *)"";
                for (int i = 0; i < nwnets; i++)
                    if (!strcmp(wnets[i].ssid, ssid)) {
                        wnets[i].saved = 1;
                        wnets[i].nid = atoi(id);
                        wnets[i].cur = strstr(flags, "[CURRENT]") != NULL;
                        wnets[i].tempdis = strstr(flags, "TEMP-DISABLED") != NULL;
                    }
            }
        }
        qsort(wnets, (size_t)nwnets, sizeof wnets[0], cmp_wnet);
        wsel = 0;
        for (int i = 0; i < nwnets; i++)
            if (!strcmp(wnets[i].ssid, selssid)) { wsel = i; break; }
    }
    wsel = clampi(wsel, 0, nwnets ? nwnets - 1 : 0);
    if (!wifi_if[0]) {
        if (force_scan || now - wdiag_t > 3000 || !wdiag_t) {
            net_diag();
            wdiag_t = now;
        }
    }
    if (!strcmp(wpa_state, "COMPLETED") && starts(wmsg, "Connecting"))
        wmsg[0] = 0;
}

/* ---- diagnostics log: our own daemon's log + kernel messages about network hardware */
static int log_interesting(const char *l)
{
    static const char *const k[] = {"wlan", "wifi", "wi-fi", "iwl", "ath1", "ath9", "ath5", "ath1", "rtw", "rtl8", "rtl_", "brcm", "mt76", "mt79",
                                    "firmware", "cfg80211", "ieee80211", "80211", "rfkill", "e1000", "r8169", "igb", "igc", "virtio_net",
                                    "eth0", "eth1", "wpa", "regulatory", "cdc_", "rndis", "r8152", "asix", NULL};
    char low[400];
    size_t n = strlen(l);
    if (n >= sizeof low) n = sizeof low - 1;
    for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)l[i]);
    low[n] = 0;
    for (int i = 0; k[i]; i++)
        if (strstr(low, k[i]))
            return 1;
    return 0;
}

static void load_log(void)
{
    static char kb[1 << 17];
    int n = 0;
    wlog[0] = 0;
    size_t used = 0;
    // 1. rnet's own log
    char p[300];
    snprintf(p, sizeof p, "%.200s/log", RNET_DIR);
    FILE *f = fopen(p, "r");
    if (f) {
        char l[300];
        char tail[40][300];
        int nt = 0;
        while (fgets(l, sizeof l, f)) {
            snprintf(tail[nt % 40], sizeof tail[0], "%s", l);
            nt++;
        }
        fclose(f);
        used += (size_t)snprintf(wlog + used, sizeof wlog - used, "-- network daemon --\n");
        for (int i = imax(0, nt - 40); i < nt; i++)
            used += (size_t)snprintf(wlog + used, sizeof wlog - used, "%s", tail[i % 40]);
    }
    // 2. kernel messages about network hardware
#ifdef RGUI_TEST
    if (getenv("RGUI_KMSG")) {
        FILE *kf = fopen(getenv("RGUI_KMSG"), "r");
        n = kf ? (int)fread(kb, 1, sizeof kb - 1, kf) : 0;
        if (kf) fclose(kf);
    } else
#endif
        n = klogctl(3, kb, (int)sizeof kb - 1);
    used += (size_t)snprintf(wlog + used, sizeof wlog - used, "-- kernel messages about network and Wi-Fi --\n");
    if (n > 0) {
        kb[n] = 0;
        char *lines[600];
        int nl = 0;
        for (char *l = strtok(kb, "\n"); l && nl < 600; l = strtok(NULL, "\n"))
            if (log_interesting(l))
                lines[nl++] = l;
        for (int i = imax(0, nl - 150); i < nl && used < sizeof wlog - 400; i++) {
            char *t = lines[i];
            if (t[0] == '<' && strchr(t, '>'))
                t = strchr(t, '>') + 1;
            used += (size_t)snprintf(wlog + used, sizeof wlog - used, "%.230s\n", t);
        }
        if (!nl)
            used += (size_t)snprintf(wlog + used, sizeof wlog - used, "(no messages: the kernel found no network hardware it knows)\n");
    } else
        used += (size_t)snprintf(wlog + used, sizeof wlog - used, "(cannot read kernel messages)\n");
}


/* ---- "no Wi-Fi adapter": find out why and say it on screen */
#define MAXDIAG 24
static char wdiag[MAXDIAG][140];
static int wdiag_lvl[MAXDIAG];   /* 0 plain, 1 problem, 2 good */
static int nwdiag;

static void diag_add(int lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void diag_add(int lvl, const char *fmt, ...)
{
    if (nwdiag >= MAXDIAG)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(wdiag[nwdiag], sizeof wdiag[0], fmt, ap);
    va_end(ap);
    wdiag_lvl[nwdiag++] = lvl;
}

static int sys_read(const char *rel, char *out, size_t n)
{
    char p[400];
    snprintf(p, sizeof p, "%s%s", SYSROOT, rel);
    FILE *f = fopen(p, "r");
    if (!f) { out[0] = 0; return -1; }
    size_t r = fread(out, 1, n - 1, f);
    fclose(f);
    out[r] = 0;
    while (r && (out[r - 1] == '\n' || out[r - 1] == ' ')) out[--r] = 0;
    return 0;
}

static int sys_exists(const char *rel)
{
    char p[400];
    snprintf(p, sizeof p, "%s%s", SYSROOT, rel);
    return access(p, F_OK) == 0;
}

static const char *vendor_name(const char *id)
{
    static const struct { const char *id, *name; } v[] = {
        {"8086", "Intel"}, {"10ec", "Realtek"}, {"168c", "Qualcomm Atheros"}, {"17cb", "Qualcomm"}, {"14c3", "MediaTek"},
        {"14e4", "Broadcom"}, {"1814", "Ralink"}, {"0bda", "Realtek"}, {"0cf3", "Atheros"}, {"148f", "Ralink"},
        {"0489", "Foxconn"}, {"13b1", "Linksys"}, {"2357", "TP-Link"}, {"0846", "Netgear"}, {"1737", "Linksys"},
        {"1b4b", "Marvell"}, {"1969", "Qualcomm Atheros"}, {"11ab", "Marvell"}, {"1022", "AMD"}, {NULL, NULL}};
    for (int i = 0; v[i].id; i++)
        if (!strcasecmp(v[i].id, id))
            return v[i].name;
    return "";
}

static void net_diag(void)
{
    nwdiag = 0;
    char b[200], p[400];
    int cfg = sys_exists("/sys/class/ieee80211");
    int modular = sys_exists("/lib/modules");   /* Ubuntu kernel: drivers are loaded modules, cfg80211 appears with the first Wi-Fi driver */
    if (!cfg && modular)
        diag_add(1, "No Wi-Fi driver is loaded yet (no Wi-Fi hardware it knows was found)");
    else if (!cfg)
        diag_add(1, "The kernel has no Wi-Fi support (cfg80211 is missing). Rebuild the kernel (./build.sh all)");
    else
        diag_add(2, "Kernel Wi-Fi support: present");
    snprintf(p, sizeof p, "%.150s/state", RNET_DIR);
    if (access(p, F_OK) != 0)
        diag_add(1, "The network service (rnet) is not running");

    /* radios the kernel knows */
    int nphy = 0;
    char phys[80] = "";
    {
        char dp[400];
        snprintf(dp, sizeof dp, "%s/sys/class/ieee80211", SYSROOT);
        DIR *d = opendir(dp);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)))
                if (e->d_name[0] != '.') {
                    nphy++;
                    { size_t pl = strlen(phys); if (pl < 60) snprintf(phys + pl, sizeof phys - pl, "%s%.12s", pl ? " " : "", e->d_name); }
                }
            closedir(d);
        }
    }
    int wl_if = 0;
    for (int i = 0; i < nnst; i++)
        if (!strcmp(nst[i].kind, "wifi")) wl_if++;
    if (nphy && !wl_if)
        diag_add(1, "The kernel found a Wi-Fi radio (%s) but no network interface for it", phys);
    else if (wl_if)
        diag_add(1, "Wi-Fi interface found, but wpa_supplicant is not running: see Log");
    else if (cfg)
        diag_add(1, "The kernel has not set up any Wi-Fi radio");

    /* network cards on the PCI bus */
    {
        char dp[400];
        snprintf(dp, sizeof dp, "%s/sys/bus/pci/devices", SYSROOT);
        DIR *d = opendir(dp);
        int shown = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) && shown < 4) {
                if (e->d_name[0] == '.') continue;
                char cl[32], ven[16], dev[16];
                snprintf(p, sizeof p, "/sys/bus/pci/devices/%.60s/class", e->d_name);
                if (sys_read(p, cl, sizeof cl) != 0 || strncmp(cl, "0x02", 4) != 0) continue;
                snprintf(p, sizeof p, "/sys/bus/pci/devices/%.60s/vendor", e->d_name);
                sys_read(p, ven, sizeof ven);
                snprintf(p, sizeof p, "/sys/bus/pci/devices/%.60s/device", e->d_name);
                sys_read(p, dev, sizeof dev);
                char drv[64] = "";
                snprintf(p, sizeof p, "%s/sys/bus/pci/devices/%.60s/driver", SYSROOT, e->d_name);
                ssize_t r = readlink(p, b, sizeof b - 1);
                if (r > 0) {
                    b[r] = 0;
                    const char *sl = strrchr(b, '/');
                    snprintf(drv, sizeof drv, "%.40s", sl ? sl + 1 : b);
                }
                const char *v = vendor_name(ven + (strncmp(ven, "0x", 2) ? 0 : 2));
                int wifi = !strncmp(cl, "0x0280", 6);
                diag_add(drv[0] ? 0 : (wifi ? 1 : 0), "%s card %s:%s %s - %s", wifi ? "Wi-Fi" : "Network",
                         ven + (strncmp(ven, "0x", 2) ? 0 : 2), dev + (strncmp(dev, "0x", 2) ? 0 : 2), v,
                         drv[0] ? drv : "NO DRIVER took it");
                shown++;
            }
            closedir(d);
        }
        if (!shown)
            diag_add(0, "No network card found on the PCI bus (a USB adapter would show below)");
    }
    /* USB adapters (wireless controller class e0, or vendor specific ff) */
    {
        char dp[400];
        snprintf(dp, sizeof dp, "%s/sys/bus/usb/devices", SYSROOT);
        DIR *d = opendir(dp);
        int shown = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) && shown < 3) {
                if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
                char cl[16], vid[16], pid[16];
                snprintf(p, sizeof p, "/sys/bus/usb/devices/%.60s/bDeviceClass", e->d_name);
                if (sys_read(p, cl, sizeof cl) != 0 || (strcmp(cl, "e0") && strcmp(cl, "ff"))) continue;
                snprintf(p, sizeof p, "/sys/bus/usb/devices/%.60s/idVendor", e->d_name);
                sys_read(p, vid, sizeof vid);
                snprintf(p, sizeof p, "/sys/bus/usb/devices/%.60s/idProduct", e->d_name);
                sys_read(p, pid, sizeof pid);
                diag_add(0, "USB device %s:%s %s (wireless or vendor specific)", vid, pid, vendor_name(vid));
                shown++;
            }
            closedir(d);
        }
    }
    /* firmware */
    {
        char dp[400];
        snprintf(dp, sizeof dp, "%s/data/firmware", SYSROOT);
        DIR *d = opendir(dp);
        if (!d) {
            diag_add(1, "/data/firmware is missing: this image has no Wi-Fi firmware (see README)");
        } else {
            int cnt = 0;
            struct dirent *e;
            while ((e = readdir(d)))
                if (e->d_name[0] != '.') cnt++;
            closedir(d);
            diag_add(cnt ? 2 : 1, cnt ? "/data/firmware: %d entries" : "/data/firmware is empty: no Wi-Fi firmware", cnt);
        }
    }
    /* driver loader (rmod): the last two drivers that could not be loaded */
    if (modular) {
        static char rb[16384];
        if (sys_read("/run/rmod.log", rb, sizeof rb) == 0) {
            char *last[2] = {0};
            int nl = 0;
            for (char *l = strtok(rb, "\n"); l; l = strtok(NULL, "\n"))
                if (strstr(l, "failed") || strstr(l, "cannot") || strstr(l, "no module tables")) {
                    last[nl % 2] = l;
                    nl++;
                }
            for (int i = imax(0, nl - 2); i < nl; i++)
                diag_add(1, "driver loader: %s", last[i % 2]);
        } else
            diag_add(1, "The driver loader (rmod) has not run");
    }
    /* last interesting kernel lines */
    {
        static char kb[1 << 17];
        int n;
#ifdef RGUI_TEST
        if (getenv("RGUI_KMSG")) {
            FILE *kf = fopen(getenv("RGUI_KMSG"), "r");
            n = kf ? (int)fread(kb, 1, sizeof kb - 1, kf) : 0;
            if (kf) fclose(kf);
        } else
#endif
            n = klogctl(3, kb, (int)sizeof kb - 1);
        if (n > 0) {
            kb[n] = 0;
            char *last[3] = {0};
            int nl = 0;
            for (char *l = strtok(kb, "\n"); l; l = strtok(NULL, "\n"))
                if (log_interesting(l)) {
                    last[nl % 3] = l;
                    nl++;
                }
            for (int i = imax(0, nl - 3); i < nl; i++) {
                char *t = last[i % 3];
                if (t[0] == '<' && strchr(t, '>')) t = strchr(t, '>') + 1;
                diag_add(0, "kernel: %s", t);
            }
        }
    }
}

/* ---- actions */
static void wifi_forget(void)
{
    if (wsel < 0 || wsel >= nwnets || !wnets[wsel].saved)
        return;
    char cmd[64];
    snprintf(cmd, sizeof cmd, "REMOVE_NETWORK %d", wnets[wsel].nid);
    wpa_cmd(cmd, NULL, 0, 400);
    wpa_cmd("SAVE_CONFIG", NULL, 0, 800);
    { char dn[100]; wnet_display(&wnets[wsel], dn, sizeof dn); wmsg_set("Forgot %s", dn); }
    net_refresh(0);
}

static void wifi_disconnect(void)
{
    wpa_cmd("DISCONNECT", NULL, 0, 400);
    wmsg_set("Disconnected.");
    net_refresh(0);
}

static int wpa_expect_ok(const char *cmd)
{
    char r[200];
    if (wpa_cmd(cmd, r, sizeof r, 800) != 0 || !starts(r, "OK")) {
        wmsg_set("Wi-Fi service did not accept that (%.60s)", r[0] ? r : "no answer");
        return -1;
    }
    return 0;
}

/* Joins the selected network. pw may be NULL for open or already saved networks. */
static void wifi_join(struct wnet *n, const char *pw)
{
    char cmd[512], r[200];
    if (wnet_eap(n)) { wmsg_set("Enterprise (school/work) networks are not supported yet."); return; }
    if (strstr(n->flags, "WEP")) { wmsg_set("WEP networks are too old and insecure: not supported."); return; }
    if (strstr(n->flags, "OWE")) { wmsg_set("This 'enhanced open' network type is not supported yet."); return; }
    if (n->saved && !pw) {
        snprintf(cmd, sizeof cmd, "SELECT_NETWORK %d", n->nid);
        if (wpa_expect_ok(cmd) == 0) { char dn[100]; wnet_display(n, dn, sizeof dn); wmsg_set("Connecting to %s ...", dn); }
        return;
    }
    if (wnet_secured(n)) {
        size_t pl = strlen(pw ? pw : "");
        if (pl < 8 || pl > 63) { wmsg_set("A Wi-Fi password has 8 to 63 characters."); return; }
    }
    if (n->saved) {   /* replacing a saved entry (password changed) */
        snprintf(cmd, sizeof cmd, "REMOVE_NETWORK %d", n->nid);
        wpa_cmd(cmd, r, sizeof r, 400);
    }
    if (wpa_cmd("ADD_NETWORK", r, sizeof r, 800) != 0 || !isdigit((unsigned char)r[0])) {
        wmsg_set("Wi-Fi service is not answering.");
        return;
    }
    int id = atoi(r);
    unsigned char raw[64];
    int rl = ssid_decode(n->ssid, raw, 32);
    char hex[140];
    for (int i = 0; i < rl; i++)
        snprintf(hex + i * 2, 3, "%02x", raw[i]);
    hex[rl * 2] = 0;
    snprintf(cmd, sizeof cmd, "SET_NETWORK %d ssid %s", id, hex);
    if (wpa_expect_ok(cmd) != 0) return;
    if (wnet_secured(n)) {
        snprintf(cmd, sizeof cmd, "SET_NETWORK %d psk \"%.63s\"", id, pw);
        if (wpa_expect_ok(cmd) != 0) return;
        snprintf(cmd, sizeof cmd, "SET_NETWORK %d key_mgmt %s", id, strstr(n->flags, "SAE") ? "WPA-PSK SAE" : "WPA-PSK");
        if (wpa_expect_ok(cmd) != 0) return;
        if (strstr(n->flags, "SAE")) {
            snprintf(cmd, sizeof cmd, "SET_NETWORK %d ieee80211w 1", id);
            wpa_cmd(cmd, NULL, 0, 400);
        }
    } else {
        snprintf(cmd, sizeof cmd, "SET_NETWORK %d key_mgmt NONE", id);
        if (wpa_expect_ok(cmd) != 0) return;
    }
    snprintf(cmd, sizeof cmd, "SELECT_NETWORK %d", id);
    if (wpa_expect_ok(cmd) != 0) return;
    wpa_cmd("SAVE_CONFIG", NULL, 0, 800);
    { char dn[100]; wnet_display(n, dn, sizeof dn); wmsg_set("Connecting to %s ...", dn); }
    net_refresh(0);
}

static void wifi_connect_selected(void)
{
    if (wsel < 0 || wsel >= nwnets)
        return;
    struct wnet *n = &wnets[wsel];
    if (n->cur) {
        { char dn[100]; wnet_display(n, dn, sizeof dn); wmsg_set("Already connected to %s.", dn); }
        return;
    }
    if (wnet_secured(n) && (!n->saved || n->tempdis) && !wnet_eap(n) && !strstr(n->flags, "WEP")) {
        wprompt = 1;
        wplen = 0;
        wpw[0] = 0;
        wmsg[0] = 0;
        return;
    }
    wifi_join(n, NULL);
}

/* ---- app glue */
static void net_open(void)
{
    wmsg[0] = 0;
    wprompt = 0;
    net_refresh(1);
    wsnap[0] = 0;
    damage_win(APP_NET);
}

static void net_summary(char *out, size_t n)
{
    size_t u = (size_t)snprintf(out, n, "%s|%s|%s|%s|%d|%d|%d|%d|%s|", wifi_if, wpa_state, wpa_ssid, wpa_ip, rf_hard, wview, wprompt, wsel, wmsg);
    for (int i = 0; i < nnst && u < n; i++)
        u += (size_t)snprintf(out + u, n - u, "%s,%s,%s,%s;", nst[i].name, nst[i].st, nst[i].ip, nst[i].kind);
    if (!wifi_if[0])
        for (int i = 0; i < nwdiag && u + 160 < n; i++)
            u += (size_t)snprintf(out + u, n - u, "%.130s~", wdiag[i]);
    for (int i = 0; i < nwnets && u + 200 < n; i++)
        u += (size_t)snprintf(out + u, n - u, "%s,%d,%d,%d,%d;", wnets[i].ssid, wnets[i].sig / 4, wnets[i].saved, wnets[i].cur, wnets[i].tempdis);
}

static void net_tick(long now)
{
    (void)now;
    if (wview == 1) {
        char old[sizeof wlog];
        memcpy(old, wlog, sizeof wlog);
        load_log();
        if (memcmp(old, wlog, sizeof wlog) != 0)
            damage_content(APP_NET);
        return;
    }
    net_refresh(0);
    char snap[sizeof wsnap];
    net_summary(snap, sizeof snap);
    if (strcmp(snap, wsnap) != 0) {
        memcpy(wsnap, snap, sizeof wsnap);
        damage_content(APP_NET);
    }
}

static void net_click(int sub, int x, int y, int btn)
{
    (void)x; (void)y;
    if (btn != 1)
        return;
    if (sub >= NS_ROW) {
        wsel = sub - NS_ROW;
        wprompt = 0;
        damage_win(APP_NET);
        return;
    }
    switch (sub) {
    case NS_SCAN: wprompt = 0; wmsg_set("Scanning ..."); net_refresh(1); break;
    case NS_CONNECT: wifi_connect_selected(); break;
    case NS_DISCONNECT: wifi_disconnect(); break;
    case NS_FORGET: wifi_forget(); break;
    case NS_LOG: wview = !wview; wprompt = 0; wlog_scroll = 0; if (wview) load_log(); break;
    }
    damage_win(APP_NET);
}

static int net_key(int code)
{
    if (wprompt) {
        if (code == KEY_ENTER || code == KEY_KPENTER) {
            if (wplen < 8) {   /* stay in the prompt so the password can be corrected */
                wmsg_set("A Wi-Fi password has 8 to 63 characters.");
            } else {
                wprompt = 0;
                wmsg[0] = 0;
                if (wsel < nwnets) wifi_join(&wnets[wsel], wpw);
                memset(wpw, 0, sizeof wpw);
                wplen = 0;
            }
        } else if (code == KEY_ESC) {
            wprompt = 0;
            memset(wpw, 0, sizeof wpw);
        } else if (code == KEY_TAB) {
            wshow = !wshow;
        } else if (code == KEY_BACKSPACE) {
            wmsg[0] = 0;
            if (wplen > 0) wpw[--wplen] = 0;
        } else if (!ctrl_down() && !alt_down()) {
            char c = key_char(code);
            if (!c) return 0;
            wmsg[0] = 0;
            if (wplen < 63) { wpw[wplen++] = c; wpw[wplen] = 0; }
        } else
            return 0;
        damage_win(APP_NET);
        return 1;
    }
    if (wview == 1) {
        if (code == KEY_PAGEUP || code == KEY_UP) wlog_scroll += code == KEY_UP ? 1 : 10;
        else if (code == KEY_PAGEDOWN || code == KEY_DOWN) wlog_scroll -= code == KEY_DOWN ? 1 : 10;
        else if (code == KEY_ESC || code == KEY_L) wview = 0;
        else return 0;
        damage_win(APP_NET);
        return 1;
    }
    switch (code) {
    case KEY_UP: if (wsel > 0) wsel--; break;
    case KEY_DOWN: if (wsel < nwnets - 1) wsel++; break;
    case KEY_ENTER: case KEY_KPENTER: wifi_connect_selected(); break;
    case KEY_F5: case KEY_S: wmsg_set("Scanning ..."); net_refresh(1); break;
    case KEY_DELETE: wifi_forget(); break;
    case KEY_L: wview = 1; load_log(); wlog_scroll = 0; break;
    default: return 0;
    }
    damage_win(APP_NET);
    return 1;
}

static void net_wheel(int dir)
{
    if (wview == 1)
        wlog_scroll -= dir * 3;
    else
        wscroll = clampi(wscroll + dir * 2, 0, imax(0, nwnets - 1));
    damage_win(APP_NET);
}

static void draw_bars(int x, int y, int sig_dbm)
{
    int bars = sig_dbm >= -55 ? 4 : sig_dbm >= -65 ? 3 : sig_dbm >= -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        int h = (3 + i * 3) * S;
        fill(x + i * 4 * S, y + 14 * S - h, 3 * S, h, i < bars ? C_GOOD : RGB(60, 66, 84));
    }
}

static void net_draw(int cx, int cy, int cw, int ch, int focused)
{
    int tbh = BTNH + 4 * S;
    toolbar_bg(cx, cy, cw, tbh);
    int bx = cx + 4 * S, by = cy + 2 * S;
    int have = nwnets > 0 && wsel < nwnets;
    int is_cur = have && wnets[wsel].cur;
    tb_begin(bx, by);
    tb_icon(IC_SCAN, "Search for Wi-Fi networks", NS_SCAN, wifi_if[0] != 0, 0);
    tb_icon(IC_PLUG, "Connect to the selected network", NS_CONNECT, have && !is_cur, 0);
    tb_icon(IC_UNPLUG, "Disconnect from this network", NS_DISCONNECT, wifi_if[0] && wpa_ssid[0], 0);
    tb_icon(IC_TRASH, "Forget the selected network (remove its saved password)", NS_FORGET, have && wnets[wsel].saved, 0);
    tb_sep();
    tb_icon(wview ? IC_WIFI : IC_LOG, wview ? "Show the list of networks" : "Show what the network program is doing (log)", NS_LOG, 1, !wview);

    int y = cy + tbh;
    int statush = (CH + S) * (imax(1, nnst) + 1) + 6 * S;
    fill(cx, y, cw, statush, RGB(20, 23, 32));
    int ty = y + 3 * S;
    text(cx + 6 * S, ty, "Connections", C_DIM);
    ty += CH + S;
    if (!nnst)
        text(cx + 6 * S, ty, "No network device found.", C_WARN);
    for (int i = 0; i < nnst; i++, ty += CH + S) {
        char l[300];
        const char *lab = !strcmp(nst[i].st, "up") ? "connected" : !strcmp(nst[i].st, "dhcp") ? "getting an address ..." :
                          !strcmp(nst[i].st, "failed") ? "no address from the network (DHCP failed)" :
                          !strcmp(nst[i].kind, "wifi") ? "not connected" : "no cable";
        if (!strcmp(nst[i].kind, "wifi") && !strcmp(nst[i].st, "up") && wpa_ssid[0])
            snprintf(l, sizeof l, "%.31s  Wi-Fi: %.40s   %.39s", nst[i].name, wpa_ssid, nst[i].ip);
        else if (!strcmp(nst[i].st, "up"))
            snprintf(l, sizeof l, "%.31s  %s: %.60s   %.39s", nst[i].name, !strcmp(nst[i].kind, "wifi") ? "Wi-Fi" : "Ethernet", lab, nst[i].ip);
        else
            snprintf(l, sizeof l, "%.31s  %s: %.60s", nst[i].name, !strcmp(nst[i].kind, "wifi") ? "Wi-Fi" : "Ethernet", lab);
        text(cx + 6 * S, ty, l, !strcmp(nst[i].st, "up") ? C_GOOD : C_TEXT);
    }
    y += statush;

    int bottom_h = CH + 4 * S;
    int ay = y, ah = ch - (y - cy) - bottom_h;
    fill(cx, ay, cw, ah, C_TEXT_BG);
    set_clip(cx, ay, cw, ah);
    if (wview == 1) {
        int cols = imax(10, (cw - 12 * S) / CW), vis = imax(1, ah / CH);
        static char *rows[2000];
        int nr = 0;
        static char tmp[sizeof wlog + 4096];
        // wrap lines into rows (in place copy)
        size_t u = 0;
        for (char *l = wlog; *l && nr < 1990;) {
            char *e = strchr(l, '\n');
            size_t len = e ? (size_t)(e - l) : strlen(l);
            size_t pos = 0;
            do {
                size_t n = len - pos > (size_t)cols ? (size_t)cols : len - pos;
                if (u + n + 1 >= sizeof tmp) break;
                memcpy(tmp + u, l + pos, n);
                tmp[u + n] = 0;
                rows[nr++] = tmp + u;
                u += n + 1;
                pos += n;
            } while (pos < len && nr < 1990);
            if (!e) break;
            l = e + 1;
        }
        wlog_lines = nr;
        wlog_scroll = clampi(wlog_scroll, 0, imax(0, nr - vis));
        int first = imax(0, nr - vis - wlog_scroll);
        for (int r = 0; r < vis && first + r < nr; r++) {
            const char *l = rows[first + r];
            uint32_t col = starts(l, "--") ? C_GOOD : C_TEXT;
            text(cx + 6 * S, ay + r * CH, l, col);
        }
    } else if (!wifi_if[0]) {
        int ly = ay + 6 * S, lw = cw - 16 * S;
        text(cx + 8 * S, ly, "No Wi-Fi adapter is available.", C_WARN);
        ly += CH + S;
        if (rf_hard) {
            text_fit(cx + 8 * S, ly, lw, "Wi-Fi is switched OFF by a hardware switch or the Fn key (airplane mode key).", C_WARN);
            ly += CH + S;
        }
        text(cx + 8 * S, ly, "What rybikOS found:", C_DIM);
        ly += CH + S;
        for (int i = 0; i < nwdiag && ly + CH <= ay + ah - CH - S; i++, ly += CH + S) {
            uint32_t col = wdiag_lvl[i] == 1 ? C_WARN : wdiag_lvl[i] == 2 ? C_GOOD : C_TEXT;
            text_fit(cx + 8 * S, ly, lw, wdiag[i], col);
        }
        text_fit(cx + 8 * S, ay + ah - CH - S, lw, "Log shows more. Ethernet or phone USB tethering work without Wi-Fi.", C_DIM);
    } else {
        int rowh = CH + 6 * S, rows = imax(1, ah / rowh);
        if (wsel < wscroll) wscroll = wsel;
        if (wsel >= wscroll + rows) wscroll = wsel - rows + 1;
        for (int r = 0; r < rows && wscroll + r < nwnets; r++) {
            int i = wscroll + r, ry = ay + r * rowh;
            struct wnet *n = &wnets[i];
            if (i == wsel)
                fill(cx, ry, cw, rowh, C_SEL);
            else if (is_hover(cx, ry, cw, rowh))
                fill(cx, ry, cw, rowh, RGB(34, 38, 52));
            draw_bars(cx + 8 * S, ry + (rowh - 14 * S) / 2, n->sig);
            char nm[100];
            wnet_display(n, nm, sizeof nm);
            text(cx + 32 * S, ry + 3 * S, nm, n->cur ? C_GOOD : C_TEXT);
            char tag[80];
            snprintf(tag, sizeof tag, "%s%s%s", n->cur ? "connected  " : n->tempdis ? "wrong password?  " : n->saved ? "saved  " : "", wnet_sec_name(n), "");
            text(cx + cw - ((int)strlen(tag) + 1) * CW, ry + 3 * S, tag, n->tempdis ? C_WARN : i == wsel ? C_TEXT : C_DIM);
            ahot(cx, ry, cw, rowh, NS_ROW + i);
        }
        if (!nwnets)
            text(cx + 8 * S, ay + 8 * S, "Looking for networks ... (click Scan if nothing shows up)", C_DIM);
    }
    set_clip(cx, cy, cw, ch);

    int sy = ay + ah;
    fill(cx, sy, cw, bottom_h, C_BODY);
    if (wprompt && wsel < nwnets) {
        fill(cx + 2 * S, sy + S, cw - 4 * S, CH + 2 * S, C_TEXT_BG);
        outline(cx + 2 * S, sy + S, cw - 4 * S, CH + 2 * S, C_SEL, S);
        char lab[140];
        { char nm[100]; wnet_display(&wnets[wsel], nm, sizeof nm); snprintf(lab, sizeof lab, "Password for %.40s: ", nm); }
        int lx = text(cx + 4 * S, sy + 2 * S, lab, C_DIM);
        char shown[100];
        if (wshow) snprintf(shown, sizeof shown, "%s", wpw);
        else { memset(shown, '*', (size_t)wplen); shown[wplen] = 0; }
        lx = text(lx, sy + 2 * S, shown, C_TEXT);
        if (blink && focused)
            fill(lx, sy + 2 * S, 2 * S, CH, C_GOOD);
        const char *hint = wmsg[0] ? wmsg : "Tab: show";
        text(cx + cw - ((int)strlen(hint) + 1) * CW, sy + 2 * S, hint, wmsg[0] ? C_WARN : C_DIM);
    } else if (wmsg[0]) {
        text(cx + 4 * S, sy + 2 * S, wmsg, C_WARN);
    } else if (wifi_if[0]) {
        char st[200];
        const char *s = wpa_state[0] ? wpa_state : "unknown";
        snprintf(st, sizeof st, "Wi-Fi state: %s", !strcmp(s, "COMPLETED") ? "connected" : !strcmp(s, "SCANNING") ? "scanning" :
                 !strcmp(s, "DISCONNECTED") ? "disconnected" : !strcmp(s, "ASSOCIATING") || !strcmp(s, "ASSOCIATED") || !strcmp(s, "AUTHENTICATING") ? "connecting ..." :
                 !strcmp(s, "4WAY_HANDSHAKE") || !strcmp(s, "GROUP_HANDSHAKE") ? "checking the password ..." : s);
        text(cx + 4 * S, sy + 2 * S, st, C_DIM);
    } else {
        text(cx + 4 * S, sy + 2 * S, "Click Log if Wi-Fi does not show up.", C_DIM);
    }
}

static const struct app app_net_def = {"Network", "Network (Wi-Fi)", 600, 440, net_draw, net_click, net_key, net_wheel,
                                       net_tick, net_open, NULL, NULL, 1000};
