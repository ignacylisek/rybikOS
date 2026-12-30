// rmenu - the rybikOS main menu, written from scratch.
// A numbered menu on the console: shell, notes (saved to disk), system info, power.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <linux/kd.h>

static struct termios saved_tio;
static int have_tio;

// Where the programs live (/bin; overridable so the menu can be tested off-device).
static const char *bin_path(const char *name)
{
    static char buf[256];
    const char *dir = getenv("RYBIKOS_BINDIR");
    snprintf(buf, sizeof buf, "%s/%s", (dir && *dir) ? dir : "/bin", name);
    return buf;
}

// After the desktop ends, even if it crashed: back to text mode and a sane terminal.
static void restore_console(void)
{
    int fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        ioctl(fd, KDSETMODE, KD_TEXT);
        close(fd);
    }
    if (have_tio)
        tcsetattr(0, TCSANOW, &saved_tio);
    tcflush(0, TCIFLUSH);
}

static int persistent(void)
{
    const char *p = getenv("RYBIKOS_PERSIST");
    return p && p[0] == '1';
}

static const char *home(void)
{
    const char *h = getenv("HOME");
    return (h && *h) ? h : "/";
}

static void notes_path(char *out, size_t n)
{
    snprintf(out, n, "%s/notes.txt", home());
}

// Reads one line (without the newline). Returns 0 on end of input.
static int read_line(char *buf, size_t n)
{
    if (!fgets(buf, (int)n, stdin))
        return 0;
    buf[strcspn(buf, "\n")] = 0;
    return 1;
}

static void wait_enter(void)
{
    char tmp[64];
    printf("\nPress Enter to go back to the menu...");
    fflush(stdout);
    read_line(tmp, sizeof tmp);
}

static void draw_menu(void)
{
    printf("\033[H\033[2J");
    printf("\n  rybikOS 2.0\n  ===========\n\n"
           "  1) Desktop (graphical)\n"
           "  2) Shell\n"
           "  3) Write a note\n"
           "  4) Read notes\n"
           "  5) System info\n"
           "  6) Reboot\n"
           "  7) Power off\n\n");
    if (persistent())
        printf("  Saving: ON  - your files in /data are kept.\n");
    else
        printf("  Saving: OFF - no data partition found, files are lost at shutdown.\n");
    printf("\n  Choose 1-7: ");
    fflush(stdout);
}

static void run_shell(void)
{
    printf("\033[H\033[2J");
    printf("rybikOS shell. Type 'help' for commands, 'exit' to return to the menu.\n\n");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        wait_enter();
        return;
    }
    if (pid == 0) {
        if (chdir(home()) < 0 && chdir("/") < 0)
            _exit(1);
        execl(bin_path("rsh"), "rsh", (char *)NULL);
        perror("cannot start rsh");
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
}

static void write_note(void)
{
    char path[512];
    notes_path(path, sizeof path);
    printf("\033[H\033[2J");
    FILE *f = fopen(path, "a");
    if (!f) {
        printf("Cannot open %s: %s\n", path, strerror(errno));
        wait_enter();
        return;
    }
    printf("Write your note. Finish with an empty line.\n\n");
    char line[512];
    int lines = 0;
    for (;;) {
        printf("> ");
        fflush(stdout);
        if (!read_line(line, sizeof line) || !line[0])
            break;
        fprintf(f, "%s\n", line);
        lines++;
    }
    if (lines)
        fprintf(f, "----\n");
    int bad = fflush(f) != 0;
    if (!bad)
        bad = fsync(fileno(f)) != 0;
    if (fclose(f) != 0)
        bad = 1;

    if (!lines)
        printf("\nNothing written.\n");
    else if (bad)
        printf("\nCould not save the note: %s\n", strerror(errno));
    else if (persistent())
        printf("\nSaved to %s\n", path);
    else
        printf("\nSaved to %s, but only until shutdown (no data partition).\n", path);
    wait_enter();
}

static void read_notes(void)
{
    char path[512];
    notes_path(path, sizeof path);
    printf("\033[H\033[2J");
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("No notes yet. Choose 'Write a note' to make one.\n");
    } else {
        printf("Your notes (%s):\n\n", path);
        char line[512];
        int any = 0;
        while (fgets(line, sizeof line, f)) {
            fputs(line, stdout);
            any = 1;
        }
        if (!any)
            printf("(empty)\n");
        fclose(f);
    }
    wait_enter();
}

static void system_info(void)
{
    printf("\033[H\033[2J");
    struct utsname u;
    struct sysinfo si;
    if (uname(&u) == 0)
        printf("rybikOS 2.0\nKernel:   Linux %s (%s)\nHostname: %s\n", u.release, u.machine, u.nodename);
    if (sysinfo(&si) == 0) {
        unsigned long unit = si.mem_unit ? si.mem_unit : 1;
        printf("Memory:   %lu MiB total, %lu MiB free\n",
               si.totalram * unit / 1048576, si.freeram * unit / 1048576);
        printf("Uptime:   %ldh %ldm\n", si.uptime / 3600, (si.uptime % 3600) / 60);
    }
    struct statvfs sv;
    if (statvfs("/data", &sv) == 0) {
        unsigned long long total = (unsigned long long)sv.f_blocks * sv.f_frsize / 1048576;
        unsigned long long avail = (unsigned long long)sv.f_bavail * sv.f_frsize / 1048576;
        printf("Storage:  %llu MiB free of %llu MiB (%s)\n", avail, total,
               persistent() ? "saved on the drive" : "RAM only, NOT saved");
    }
    wait_enter();
}

static void power(int do_reboot)
{
    printf("\033[H\033[2J%s...\n", do_reboot ? "Rebooting" : "Powering off");
    fflush(stdout);
    sync();
    umount2("/data", 0);   // clean unmount so the drive is left consistent
    sync();
    reboot(do_reboot ? RB_AUTOBOOT : RB_POWER_OFF);
    perror("reboot");
    sleep(2);
}

// Exit codes of rgui: 0 back to menu, 2 no framebuffer, 10 reboot, 11 power off, 12 text shell.
static void run_desktop(void)
{
    printf("\033[H\033[2J");
    printf("Starting the desktop...\n");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        wait_enter();
        return;
    }
    if (pid == 0) {
        execl(bin_path("rgui"), "rgui", (char *)NULL);
        perror("cannot start rgui");
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    restore_console();
    printf("\033[H\033[2J");
    if (!WIFEXITED(status)) {
        printf("The desktop crashed (signal %d). Back to the text menu.\n", WTERMSIG(status));
        wait_enter();
        return;
    }
    switch (WEXITSTATUS(status)) {
    case 0: return;
    case 10: power(1); return;
    case 11: power(0); return;
    case 12: run_shell(); return;
    case 2:
        printf("The desktop needs a graphics framebuffer (/dev/fb0) and none was found.\n"
               "The text menu and shell still work. Use the verbose boot entry to see kernel messages.\n");
        break;
    default:
        printf("The desktop stopped with an error (code %d).\n", WEXITSTATUS(status));
        break;
    }
    wait_enter();
}

int main(int argc, char **argv)
{
    signal(SIGINT, SIG_IGN);   // Ctrl-C must not kill the menu (the shell resets it for its programs)
    if (tcgetattr(0, &saved_tio) == 0)
        have_tio = 1;
    char buf[64];
    if (argc > 1 && !strcmp(argv[1], "--gui"))
        run_desktop();   // boot straight into the desktop; the text menu is behind "Exit to text menu"
    for (;;) {
        draw_menu();
        if (!read_line(buf, sizeof buf))
            return 0;
        switch (buf[0]) {
        case '1': run_desktop(); break;
        case '2': run_shell(); break;
        case '3': write_note(); break;
        case '4': read_notes(); break;
        case '5': system_info(); break;
        case '6': power(1); break;
        case '7': power(0); break;
        default: break;   // anything else just redraws the menu
        }
    }
}
