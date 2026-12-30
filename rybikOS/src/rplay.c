// rplay - the rybikOS media player process, written from scratch.
//
// It sits between the desktop (rgui) and ffmpeg: it starts ffmpeg to decode a video/audio file or stream, plays the
// sound itself (straight to the kernel's ALSA sound device, no libraries), and sends the video frames to the desktop at the
// right moments so picture and sound stay together.
//
//   rplay [-ss SEC] [-w W -h H] [--novideo] [--noaudio] [--fps N] [--vol PERCENT] URL
//
// stdout (to rgui): messages "RPL1", type, a, b + payload:
//   1 INFO   a = duration in ms (0 unknown), b = flags (1 has video, 2 has audio, 4 sound device works)
//   2 FRAME  a = position in ms, b = payload size (W*H*4 bytes, B G R A like the desktop's pixels)
//   3 POS    a = position in ms (about 4 times a second)
//   4 END    the end of the media was reached
//   5 ERROR  b = length of the text that follows
//   6 STATUS b = length of the text that follows ("buffering")
// stdin (from rgui): lines "vol N" (0-100) and "quit".
//
// Testing: RPLAY_FFMPEG=path to ffmpeg, RPLAY_AUDIOFILE=file (play into a file at real-time speed instead of a sound card),
//          RPLAY_AUDIO=none (no sound at all).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

#define MAGIC 0x314C5052u   /* "RPL1" little endian */
enum { M_INFO = 1, M_FRAME, M_POS, M_END, M_ERROR, M_STATUS };

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* ================================================================== output to rgui (never blocks) */
static uint8_t *obuf;
static size_t olen, ooff, ocap;

static void out_flush(void)
{
    while (ooff < olen) {
        ssize_t w = write(1, obuf + ooff, olen - ooff);
        if (w > 0) { ooff += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) return;
        _exit(0);      /* the desktop went away */
    }
    olen = ooff = 0;
}

static int out_busy(void) { return ooff < olen; }

static void out_msg(uint32_t type, uint32_t a, uint32_t b, const void *payload, size_t plen)
{
    size_t need = olen + 16 + plen;
    if (need > ocap) {
        ocap = need + (1u << 20);
        obuf = realloc(obuf, ocap);
        if (!obuf) _exit(1);
    }
    uint32_t h[4] = {MAGIC, type, a, b};
    memcpy(obuf + olen, h, 16);
    olen += 16;
    if (plen) { memcpy(obuf + olen, payload, plen); olen += plen; }
    out_flush();
}

static void out_text(uint32_t type, const char *s)
{
    out_msg(type, 0, (uint32_t)strlen(s), s, strlen(s));
}

/* ================================================================== sound: ALSA without libasound */
static int pcm_fd = -1, pcm_is_file;
static int pcm_rate = 48000, pcm_ch = 2;
static unsigned pcm_period = 1024, pcm_buffer = 4096;
static int pcm_card = -1;
static long pcm_file_t0, pcm_file_frames;     /* for the test sink */

static struct snd_mask *hw_mask(struct snd_pcm_hw_params *p, int param) { return &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK]; }
static struct snd_interval *hw_int(struct snd_pcm_hw_params *p, int param) { return &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]; }

static void hw_init(struct snd_pcm_hw_params *p)
{
    memset(p, 0, sizeof *p);
    for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
        memset(p->masks[i].bits, 0xFF, sizeof p->masks[i].bits);
    for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) {
        p->intervals[i].min = 0;
        p->intervals[i].max = ~0u;
    }
    p->rmask = ~0u;
    p->cmask = 0;
    p->info = ~0u;
}

static void hw_set_mask(struct snd_pcm_hw_params *p, int param, unsigned v)
{
    struct snd_mask *m = hw_mask(p, param);
    memset(m->bits, 0, sizeof m->bits);
    m->bits[v >> 5] |= 1u << (v & 31);
}

static void hw_set_val(struct snd_pcm_hw_params *p, int param, unsigned v)
{
    struct snd_interval *i = hw_int(p, param);
    i->min = i->max = v;
    i->integer = 1;
    i->openmin = i->openmax = 0;
}

static int try_hw(int fd, int rate, int ch, unsigned period, unsigned periods)
{
    struct snd_pcm_hw_params p;
    hw_init(&p);
    hw_set_mask(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    hw_set_mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    hw_set_mask(&p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    hw_set_val(&p, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 16);
    hw_set_val(&p, SNDRV_PCM_HW_PARAM_FRAME_BITS, (unsigned)(16 * ch));
    hw_set_val(&p, SNDRV_PCM_HW_PARAM_CHANNELS, (unsigned)ch);
    hw_set_val(&p, SNDRV_PCM_HW_PARAM_RATE, (unsigned)rate);
    if (period) {
        hw_set_val(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
        hw_set_val(&p, SNDRV_PCM_HW_PARAM_PERIODS, periods);
    }
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0)
        return -1;
    pcm_period = hw_int(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
    pcm_buffer = hw_int(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;
    if (!pcm_period) pcm_period = 1024;
    if (!pcm_buffer) pcm_buffer = pcm_period * 4;
    struct snd_pcm_sw_params s;
    memset(&s, 0, sizeof s);
    s.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    s.period_step = 1;
    s.avail_min = 1;
    s.xfer_align = 1;
    s.start_threshold = 1;                 /* start playing at the first written sample */
    s.stop_threshold = pcm_buffer;
    s.silence_threshold = 0;
    s.silence_size = 0;
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s) < 0)
        return -1;
    if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0)
        return -1;
    return 0;
}

static int card_is_hdmi(int card)
{
    char p[100], id[80] = "";
    snprintf(p, sizeof p, "/proc/asound/card%d/id", card);
    FILE *f = fopen(p, "r");
    if (f) { if (!fgets(id, sizeof id, f)) id[0] = 0; fclose(f); }
    for (char *c = id; *c; c++) *c = (char)(*c | 0x20);
    return strstr(id, "hdmi") || strstr(id, "nvidia") || strstr(id, "ati") || strstr(id, "radeon") || strstr(id, "amdgpu");
}

static int open_pcm_card(int card)
{
    char dev[64];
    snprintf(dev, sizeof dev, "/dev/snd/pcmC%dD0p", card);
    int fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    static const int rates[] = {48000, 44100, 96000, 32000, 22050};
    for (unsigned r = 0; r < sizeof rates / sizeof *rates; r++)
        for (int pass = 0; pass < 2; pass++) {
            if (try_hw(fd, rates[r], 2, pass ? 0 : 1024, pass ? 0 : 4) == 0) {
                pcm_rate = rates[r];
                pcm_ch = 2;
                pcm_card = card;
                return fd;
            }
            /* a failed attempt leaves the device unusable until it is re-opened */
            close(fd);
            fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) return -1;
        }
    close(fd);
    return -1;
}

/* Sound cards start muted on many PCs: switch the playback switches on and set the volumes. */
static void mixer_unmute(int card)
{
    char dev[64];
    snprintf(dev, sizeof dev, "/dev/snd/controlC%d", card);
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    struct snd_ctl_elem_list el;
    memset(&el, 0, sizeof el);
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &el) < 0 || el.count == 0 || el.count > 4096) { close(fd); return; }
    struct snd_ctl_elem_id *ids = calloc(el.count, sizeof *ids);
    if (!ids) { close(fd); return; }
    el.offset = 0;
    el.space = el.count;
    el.pids = ids;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &el) < 0) { free(ids); close(fd); return; }
    static const char *const want[] = {"Master", "Speaker", "Headphone", "PCM", "Front", "Line Out", "Bass Speaker", "Surround", "Center", "LFE", "Mono", "Digital", NULL};
    for (unsigned i = 0; i < el.used && i < el.count; i++) {
        struct snd_ctl_elem_info info;
        memset(&info, 0, sizeof info);
        info.id = ids[i];
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0) continue;
        if (info.id.iface != SNDRV_CTL_ELEM_IFACE_MIXER || !(info.access & SNDRV_CTL_ELEM_ACCESS_WRITE)) continue;
        const char *name = (const char *)info.id.name;
        int ok = 0;
        for (int k = 0; want[k]; k++)
            if (!strncmp(name, want[k], strlen(want[k]))) ok = 1;
        if (!ok || strstr(name, "Capture") || strstr(name, "Mic") || strstr(name, "Beep") || strstr(name, "Boost")) continue;
        size_t nl = strlen(name);
        int is_sw = nl >= 15 && !strcmp(name + nl - 15, "Playback Switch");
        int is_vol = nl >= 15 && !strcmp(name + nl - 15, "Playback Volume");
        if (!is_sw && !is_vol) continue;
        struct snd_ctl_elem_value v;
        memset(&v, 0, sizeof v);
        v.id = info.id;
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &v) < 0) continue;
        if (is_sw && info.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
            for (unsigned c = 0; c < info.count && c < 128; c++) v.value.integer.value[c] = 1;
        } else if (is_vol && info.type == SNDRV_CTL_ELEM_TYPE_INTEGER) {
            long mn = info.value.integer.min, mx = info.value.integer.max;
            if (mx <= mn) continue;
            long target = mn + (mx - mn) * 85 / 100;
            for (unsigned c = 0; c < info.count && c < 128; c++) v.value.integer.value[c] = target;
        } else
            continue;
        ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v);
    }
    free(ids);
    close(fd);
}

static int audio_open(void)
{
    const char *mode = getenv("RPLAY_AUDIO");
    if (mode && !strcmp(mode, "none")) return -1;
    const char *af = getenv("RPLAY_AUDIOFILE");
    if (af) {
        pcm_fd = open(af, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (pcm_fd < 0) return -1;
        pcm_is_file = 1;
        pcm_rate = 48000;
        pcm_ch = 2;
        pcm_buffer = 8192;
        return 0;
    }
    int order[16], n = 0;
    DIR *d = opendir("/dev/snd");
    if (!d) return -1;
    struct dirent *e;
    int seen[16] = {0};
    while ((e = readdir(d))) {
        int c, dv;
        char t;
        if (sscanf(e->d_name, "pcmC%dD%d%c", &c, &dv, &t) == 3 && t == 'p' && c >= 0 && c < 16) seen[c] = 1;
    }
    closedir(d);
    for (int pass = 0; pass < 2; pass++)           /* sound cards that are not HDMI first */
        for (int c = 0; c < 16; c++)
            if (seen[c] && card_is_hdmi(c) == pass && n < 16) order[n++] = c;
    for (int i = 0; i < n; i++) {
        int fd = open_pcm_card(order[i]);
        if (fd >= 0) {
            pcm_fd = fd;
            mixer_unmute(order[i]);
            return 0;
        }
    }
    return -1;
}

/* ================================================================== the player */
static int opt_w, opt_h, opt_novideo, opt_noaudio, opt_fps = 30, opt_vol = 100;
static double opt_ss;
static const char *opt_url;

static pid_t ff_pid;
static int fd_v = -1, fd_a = -1, fd_e = -1;
static size_t frame_bytes;

/* video frame queue */
struct vf { uint8_t *data; long k; int full; };
static struct vf *vq;
static int vq_n, vq_head, vq_count;        /* head = oldest queued frame */
static size_t vfill;                       /* bytes of the frame being read */
static int vslot_reading = -1;
static long vframes_read;
static int v_eof, a_eof;

/* audio ring */
static uint8_t *aring;
static size_t acap, ar_r, ar_w, ar_n;       /* read, write, fill */
static long a_frames_written;

/* clock */
enum { ST_PREBUF, ST_PLAY, ST_STALL, ST_DONE };
static int state = ST_PREBUF;
static long t0, stall_t0, prebuf_t0;
static int has_video, has_audio, audio_ok;
static long last_pos_msg;
static long duration_ms;
static char errline[300];
static int info_sent, probing;

static char ebuf[8192];
static size_t elen;

static void parse_stderr_line(const char *l)
{
    int h, m;
    double s;
    const char *p = strstr(l, "Duration: ");
    if (p && sscanf(p + 10, "%d:%d:%lf", &h, &m, &s) == 3 && duration_ms == 0)
        duration_ms = (long)((h * 3600 + m * 60 + s) * 1000);
    if (probing) {
        if (strstr(l, "Stream #0:") && strstr(l, ": Video:") && !strstr(l, "attached pic")) has_video = 1;
        else if (strstr(l, "Stream #0:") && strstr(l, ": Audio:")) has_audio = 1;
    }
    if (l[0] && !strstr(l, "Stream") && !strstr(l, "Metadata") && !strstr(l, "Duration") && !strstr(l, "At least one output")
        && strncmp(l, "  ", 2) != 0 && strncmp(l, "Input #", 7) != 0)
        snprintf(errline, sizeof errline, "%.299s", l);
}

static void read_stderr(void)
{
    char tmp[2048];
    ssize_t r = read(fd_e, tmp, sizeof tmp);
    if (r <= 0) {
        if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
        close(fd_e);
        fd_e = -1;
        return;
    }
    if (elen + (size_t)r >= sizeof ebuf) elen = 0;
    memcpy(ebuf + elen, tmp, (size_t)r);
    elen += (size_t)r;
    char *start = ebuf;
    for (;;) {
        char *nl = memchr(start, '\n', elen - (size_t)(start - ebuf));
        if (!nl) break;
        *nl = 0;
        char *cr = strchr(start, '\r');
        if (cr) *cr = 0;
        parse_stderr_line(start);
        start = nl + 1;
    }
    size_t rest = elen - (size_t)(start - ebuf);
    memmove(ebuf, start, rest);
    elen = rest;
}

static int add_net_opts(const char **argv, int n)
{
    int http = !strncasecmp(opt_url, "http://", 7) || !strncasecmp(opt_url, "https://", 8);
    int https = !strncasecmp(opt_url, "https://", 8);
    if (http) {
        argv[n++] = "-user_agent"; argv[n++] = "Mozilla/5.0 (X11; rybikOS) AppleWebKit/537.36 (KHTML, like Gecko) rybikOS-Browser";
        argv[n++] = "-reconnect"; argv[n++] = "1";
        argv[n++] = "-reconnect_streamed"; argv[n++] = "1";
        argv[n++] = "-reconnect_delay_max"; argv[n++] = "4";
        argv[n++] = "-rw_timeout"; argv[n++] = "15000000";
    }
    if (https) {
        argv[n++] = "-tls_verify"; argv[n++] = "1";
        argv[n++] = "-ca_file"; argv[n++] = "/etc/ssl/certs/ca-certificates.crt";
    }
    return n;
}

/* Asks ffmpeg what is in the file (streams, length) without decoding anything. */
static void run_probe(void)
{
    int pe[2];
    if (pipe(pe) < 0) return;
    const char *ff = getenv("RPLAY_FFMPEG");
    if (!ff) ff = "/bin/ffmpeg";
    const char *argv[40];
    int n = 0;
    argv[n++] = "ffmpeg"; argv[n++] = "-nostdin"; argv[n++] = "-hide_banner"; argv[n++] = "-loglevel"; argv[n++] = "info";
    n = add_net_opts(argv, n);
    argv[n++] = "-i"; argv[n++] = opt_url;
    argv[n] = NULL;
    pid_t pid = fork();
    if (pid < 0) { close(pe[0]); close(pe[1]); return; }
    if (pid == 0) {
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDWR);
        dup2(dn, 0); dup2(dn, 1);
        dup2(pe[1], 2);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execv(ff, (char *const *)argv);
        _exit(127);
    }
    close(pe[1]);
    fd_e = pe[0];
    fcntl(fd_e, F_SETFL, O_NONBLOCK);
    probing = 1;
    long start = now_ms();
    while (fd_e >= 0 && now_ms() - start < 20000) {
        struct pollfd pf = {.fd = fd_e, .events = POLLIN};
        if (poll(&pf, 1, 200) > 0) read_stderr();
        struct pollfd in = {.fd = 0, .events = POLLIN};
        if (poll(&in, 1, 0) > 0 && (in.revents & POLLHUP)) { kill(-pid, SIGKILL); kill(pid, SIGKILL); waitpid(pid, NULL, 0); _exit(0); }
    }
    if (fd_e >= 0) { close(fd_e); fd_e = -1; }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    probing = 0;
    elen = 0;
}

static void start_ffmpeg(void)
{
    int pv[2], pa[2], pe[2];
    if (pipe(pv) < 0 || pipe(pa) < 0 || pipe(pe) < 0) { out_text(M_ERROR, "pipe failed"); _exit(1); }
    const char *ff = getenv("RPLAY_FFMPEG");
    if (!ff) ff = "/bin/ffmpeg";
    char vf[300], af[100], ss[32], wh[32], rate[16];
    snprintf(vf, sizeof vf, "fps=%d,scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:(ow-iw)/2:(oh-ih)/2:black,setsar=1,format=bgra",
             opt_fps, opt_w, opt_h, opt_w, opt_h);
    snprintf(af, sizeof af, "aresample=%d", pcm_rate);
    snprintf(ss, sizeof ss, "%.3f", opt_ss);
    snprintf(wh, sizeof wh, "%d", pcm_ch);
    snprintf(rate, sizeof rate, "%d", pcm_rate);
    const char *argv[64];
    int n = 0;
    argv[n++] = "ffmpeg";
    argv[n++] = "-nostdin"; argv[n++] = "-nostats"; argv[n++] = "-hide_banner";
    argv[n++] = "-loglevel"; argv[n++] = "info";
    n = add_net_opts(argv, n);
    if (opt_ss > 0.05) { argv[n++] = "-ss"; argv[n++] = ss; }
    argv[n++] = "-i"; argv[n++] = opt_url;
    if (has_video && !opt_novideo) {
        argv[n++] = "-map"; argv[n++] = "0:v:0";
        argv[n++] = "-vf"; argv[n++] = vf;
        argv[n++] = "-f"; argv[n++] = "rawvideo"; argv[n++] = "pipe:3";
    }
    if (has_audio && !opt_noaudio && audio_ok) {
        argv[n++] = "-map"; argv[n++] = "0:a:0";
        argv[n++] = "-af"; argv[n++] = af;
        argv[n++] = "-ac"; argv[n++] = wh;
        argv[n++] = "-ar"; argv[n++] = rate;
        argv[n++] = "-f"; argv[n++] = "s16le"; argv[n++] = "pipe:4";
    }
    argv[n] = NULL;
    pid_t pid = fork();
    if (pid < 0) { out_text(M_ERROR, "fork failed"); _exit(1); }
    if (pid == 0) {
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDWR);
        dup2(dn, 0);
        dup2(dn, 1);
        dup2(pe[1], 2);
        dup2(pv[1], 3);
        dup2(pa[1], 4);
        for (int fd = 5; fd < 64; fd++) close(fd);
        execv(ff, (char *const *)argv);
        _exit(127);
    }
    ff_pid = pid;
    close(pv[1]); close(pa[1]); close(pe[1]);
    fd_v = pv[0]; fd_a = pa[0]; fd_e = pe[0];
    fcntl(fd_v, F_SETFL, O_NONBLOCK);
    fcntl(fd_a, F_SETFL, O_NONBLOCK);
    fcntl(fd_e, F_SETFL, O_NONBLOCK);
    fcntl(fd_v, F_SETPIPE_SZ, 1 << 20);
    fcntl(fd_a, F_SETPIPE_SZ, 1 << 18);
    if (!(has_video && !opt_novideo)) { close(fd_v); fd_v = -1; v_eof = 1; }
    if (!(has_audio && !opt_noaudio && audio_ok)) { close(fd_a); fd_a = -1; a_eof = 1; }
}

static void stop_ffmpeg(void)
{
    if (ff_pid > 0) {
        kill(-ff_pid, SIGKILL);
        kill(ff_pid, SIGKILL);
        int st;
        waitpid(ff_pid, &st, 0);
        ff_pid = 0;
    }
}

static void on_term(int s) { (void)s; stop_ffmpeg(); _exit(0); }

static void read_video(void)
{
    for (;;) {
        if (vslot_reading < 0) {
            if (vq_count >= vq_n) return;            /* queue full: let ffmpeg wait */
            vslot_reading = (vq_head + vq_count) % vq_n;
            vfill = 0;
        }
        ssize_t r = read(fd_v, vq[vslot_reading].data + vfill, frame_bytes - vfill);
        if (r > 0) {
            vfill += (size_t)r;
            if (vfill == frame_bytes) {
                vq[vslot_reading].k = vframes_read++;
                vq_count++;
                vslot_reading = -1;
            }
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
        close(fd_v);
        fd_v = -1;
        v_eof = 1;
        return;
    }
}

static void read_audio(void)
{
    for (;;) {
        if (ar_n >= acap) return;
        size_t room = acap - ar_n;
        size_t chunk = acap - ar_w;
        if (chunk > room) chunk = room;
        ssize_t r = read(fd_a, aring + ar_w, chunk);
        if (r > 0) {
            ar_w = (ar_w + (size_t)r) % acap;
            ar_n += (size_t)r;
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
        close(fd_a);
        fd_a = -1;
        a_eof = 1;
        return;
    }
}

static void apply_vol(int16_t *s, size_t n)
{
    if (opt_vol >= 100) return;
    for (size_t i = 0; i < n; i++) s[i] = (int16_t)((int)s[i] * opt_vol / 100);
}

/* how many frames the sound device can take right now */
static long pcm_room_frames(void)
{
    if (pcm_is_file) {
        long el = now_ms() - pcm_file_t0;
        long played = el * pcm_rate / 1000;
        long queued = pcm_file_frames - played;
        if (queued < 0) queued = 0;
        long room = (long)pcm_buffer - queued;
        return room > 0 ? room : 0;
    }
    return (long)pcm_buffer;                  /* the write itself says "full" with EAGAIN */
}

static void write_audio(void)
{
    if (pcm_fd < 0 || state == ST_PREBUF || state == ST_STALL) return;
    size_t fb = (size_t)pcm_ch * 2;
    while (ar_n >= fb) {
        long room = pcm_room_frames();
        if (room <= 0) return;
        size_t frames = ar_n / fb;
        if ((long)frames > room) frames = (size_t)room;
        size_t chunk = acap - ar_r;
        if (frames * fb > chunk) frames = chunk / fb;
        if (frames == 0) return;
        if (frames > 1024) frames = 1024;
        static int16_t tmp[1024 * 8];
        memcpy(tmp, aring + ar_r, frames * fb);
        apply_vol(tmp, frames * (size_t)pcm_ch);
        ssize_t w;
        if (pcm_is_file) {
            if (pcm_file_frames == 0) pcm_file_t0 = now_ms();
            w = write(pcm_fd, tmp, frames * fb);
            if (w > 0) pcm_file_frames += (long)w / (long)fb;
        } else {
            w = write(pcm_fd, tmp, frames * fb);
        }
        if (w > 0) {
            size_t used = (size_t)w - (size_t)w % fb;
            ar_r = (ar_r + used) % acap;
            ar_n -= used;
            a_frames_written += (long)(used / fb);
            if ((size_t)w < frames * fb) return;
            continue;
        }
        if (w < 0 && errno == EAGAIN) return;
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EPIPE || errno == ESTRPIPE)) {      /* the sound device ran dry: start it again */
            ioctl(pcm_fd, SNDRV_PCM_IOCTL_PREPARE);
            continue;
        }
        return;
    }
}

static void handle_stdin(void)
{
    static char cmd[256];
    static size_t cl;
    char tmp[128];
    ssize_t r = read(0, tmp, sizeof tmp);
    if (r == 0) { stop_ffmpeg(); _exit(0); }
    if (r < 0) return;
    for (ssize_t i = 0; i < r; i++) {
        if (tmp[i] == '\n') {
            cmd[cl] = 0;
            cl = 0;
            if (!strncmp(cmd, "vol ", 4)) { opt_vol = atoi(cmd + 4); if (opt_vol < 0) opt_vol = 0; if (opt_vol > 100) opt_vol = 100; }
            else if (!strcmp(cmd, "quit")) { stop_ffmpeg(); _exit(0); }
        } else if (cl + 1 < sizeof cmd)
            cmd[cl++] = tmp[i];
    }
}

static long pos_ms(long now)
{
    if (state == ST_PREBUF) return (long)(opt_ss * 1000);
    long base = state == ST_STALL ? stall_t0 : now;
    return (long)(opt_ss * 1000) + (base - t0);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-ss") && i + 1 < argc) opt_ss = atof(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) opt_w = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") && i + 1 < argc) opt_h = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc) opt_fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--vol") && i + 1 < argc) opt_vol = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--novideo")) opt_novideo = 1;
        else if (!strcmp(argv[i], "--noaudio")) opt_noaudio = 1;
        else opt_url = argv[i];
    }
    if (!opt_url || (!opt_novideo && (opt_w < 16 || opt_h < 16 || opt_w > 4096 || opt_h > 4096))) {
        fprintf(stderr, "usage: rplay [-ss SEC] -w W -h H | --novideo [--noaudio] URL\n");
        return 2;
    }
    if (opt_fps < 5 || opt_fps > 60) opt_fps = 30;
    if (opt_vol < 0 || opt_vol > 100) opt_vol = 100;
    fcntl(1, F_SETFL, fcntl(1, F_GETFL) | O_NONBLOCK);
    fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);

    if (!opt_noaudio)
        audio_ok = audio_open() == 0;
    frame_bytes = opt_novideo ? 0 : (size_t)opt_w * (size_t)opt_h * 4;
    if (!opt_novideo) {
        vq_n = (int)(48u * 1024 * 1024 / frame_bytes);
        if (vq_n < 4) vq_n = 4;
        if (vq_n > 24) vq_n = 24;
        vq = calloc((size_t)vq_n, sizeof *vq);
        for (int i = 0; i < vq_n; i++) {
            vq[i].data = malloc(frame_bytes);
            if (!vq[i].data) { out_text(M_ERROR, "out of memory"); return 1; }
        }
    }
    acap = (size_t)pcm_rate * (size_t)pcm_ch * 2 * 2;
    aring = malloc(acap);
    if (!aring) return 1;

    run_probe();
    if (!has_video && !has_audio) {
        out_text(M_ERROR, errline[0] ? errline : "Could not open this file.");
        for (int k = 0; k < 200 && out_busy(); k++) { out_flush(); usleep(5000); }
        return 1;
    }
    out_msg(M_INFO, (uint32_t)duration_ms, (uint32_t)((has_video ? 1 : 0) | (has_audio ? 2 : 0) | (audio_ok ? 4 : 0)), NULL, 0);
    info_sent = 1;
    errline[0] = 0;
    start_ffmpeg();
    prebuf_t0 = now_ms();
    int ended_sent = 0;
    for (;;) {
        long now = now_ms();
        struct pollfd pf[5];
        int np = 0, i_in = -1, i_v = -1, i_a = -1, i_e = -1, i_pcm = -1;
        pf[np] = (struct pollfd){.fd = 0, .events = POLLIN}; i_in = np++;
        if (fd_e >= 0) { pf[np] = (struct pollfd){.fd = fd_e, .events = POLLIN}; i_e = np++; }
        if (fd_v >= 0 && vq_count < vq_n) { pf[np] = (struct pollfd){.fd = fd_v, .events = POLLIN}; i_v = np++; }
        if (fd_a >= 0 && ar_n < acap) { pf[np] = (struct pollfd){.fd = fd_a, .events = POLLIN}; i_a = np++; }
        (void)i_pcm;
        long wait = 20;
        if (out_busy()) wait = 5;
        int r = poll(pf, (nfds_t)np, (int)wait);
        if (r > 0) {
            if (i_in >= 0 && (pf[i_in].revents & (POLLIN | POLLHUP))) handle_stdin();
            if (i_e >= 0 && (pf[i_e].revents & (POLLIN | POLLHUP))) read_stderr();
            if (i_v >= 0 && (pf[i_v].revents & (POLLIN | POLLHUP))) read_video();
            if (i_a >= 0 && (pf[i_a].revents & (POLLIN | POLLHUP))) read_audio();
        }
        if (fd_v >= 0 && vq_count < vq_n && !(i_v >= 0)) read_video();
        now = now_ms();
        out_flush();

        int expect_video = has_video && !opt_novideo;
        int expect_audio = has_audio && !opt_noaudio && audio_ok;
        long a_have_ms = (long)(ar_n / ((size_t)pcm_ch * 2)) * 1000 / pcm_rate;

        if (state == ST_PREBUF) {
            int v_ready = !expect_video || vq_count > 0 || v_eof;
            int a_ready = !expect_audio || a_have_ms >= 250 || a_eof;
            if ((v_ready && a_ready) || now - prebuf_t0 > 6000) {
                if (vq_count > 0 || ar_n > 0 || v_eof || a_eof) {
                    state = ST_PLAY;
                    t0 = now;
                    last_pos_msg = now;
                }
            }
        } else if (state == ST_PLAY) {
            /* sound starved but more is coming: wait for it, the picture waits too */
            if (expect_audio && !a_eof && ar_n < (size_t)pcm_ch * 2 * (size_t)pcm_rate / 50) {
                state = ST_STALL;
                stall_t0 = now;
                out_text(M_STATUS, "buffering");
            } else if (expect_video && !v_eof && vq_count == 0 && !expect_audio && now - t0 > 500) {
                /* picture only: slow download, the clock keeps running and frames are dropped to catch up */
            }
        } else if (state == ST_STALL) {
            if (a_have_ms >= 250 || a_eof) {
                t0 += now - stall_t0;
                state = ST_PLAY;
                out_text(M_STATUS, "");
            }
        }

        if (state == ST_PLAY || state == ST_STALL) {
            write_audio();
            /* video: show the newest frame that is due, drop the older ones we are late for */
            if (expect_video && state == ST_PLAY) {
                long elapsed = now - t0;
                while (vq_count > 0) {
                    struct vf *f = &vq[vq_head];
                    long due = f->k * 1000L / opt_fps;
                    if (due > elapsed) break;
                    int newer_due = vq_count > 1 && vq[(vq_head + 1) % vq_n].k * 1000L / opt_fps <= elapsed;
                    if (!newer_due && !out_busy())
                        out_msg(M_FRAME, (uint32_t)((long)(opt_ss * 1000) + due), (uint32_t)frame_bytes, f->data, frame_bytes);
                    vq_head = (vq_head + 1) % vq_n;
                    vq_count--;
                }
            }
            if (now - last_pos_msg >= 250 && state == ST_PLAY) {
                last_pos_msg = now;
                out_msg(M_POS, (uint32_t)pos_ms(now), 0, NULL, 0);
            }
            /* the end: ffmpeg is done and everything queued has been played */
            if ((v_eof || !expect_video) && (a_eof || !expect_audio) && vq_count == 0 && ar_n < (size_t)pcm_ch * 2 && !ended_sent) {
                int ff_done = 0, st;
                if (ff_pid > 0 && waitpid(ff_pid, &st, WNOHANG) == ff_pid) { ff_done = 1; ff_pid = 0; }
                else if (ff_pid <= 0) ff_done = 1;
                if (ff_done || now - t0 > 1000) {
                    if (vframes_read == 0 && a_frames_written == 0) {
                        out_text(M_ERROR, errline[0] ? errline : "Could not play this file.");
                    } else {
                        /* let the sound card play out what it still holds */
                        if (pcm_fd >= 0 && !pcm_is_file) usleep(250000);
                        else if (pcm_is_file) usleep((useconds_t)((long)pcm_buffer * 1000000L / pcm_rate));
                        out_msg(M_END, (uint32_t)pos_ms(now_ms()), 0, NULL, 0);
                    }
                    ended_sent = 1;
                    break;
                }
            }
        } else if (state == ST_PREBUF) {
            /* nothing arrived at all */
            if (v_eof && a_eof && vq_count == 0 && ar_n == 0) {
                int st;
                if (ff_pid > 0) waitpid(ff_pid, &st, 0);
                ff_pid = 0;
                out_text(M_ERROR, errline[0] ? errline : "Could not play this file.");
                break;
            }
        }
        out_flush();
    }
    /* flush pending output before leaving */
    for (int k = 0; k < 200 && out_busy(); k++) { out_flush(); usleep(5000); }
    stop_ffmpeg();
    return 0;
}
