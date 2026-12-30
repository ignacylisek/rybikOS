// rybikOS init (PID 1) - written from scratch.
// Mounts the virtual filesystems, finds and mounts the data partition (so files
// are saved), then keeps the menu running on the console.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define DATA_LABEL "rybikos-data"

static void mnt(const char *src, const char *target, const char *type)
{
    mkdir(target, 0755);
    if (mount(src, target, type, 0, NULL) < 0 && errno != EBUSY)
        fprintf(stderr, "init: cannot mount %s on %s: %s\n", type, target, strerror(errno));
}

// Reads the volume label of an ext2/3/4 filesystem straight from its superblock.
// Returns 1 and fills label (17 bytes) if dev holds an ext filesystem.
static int read_label(const char *dev, char *label)
{
    unsigned char sb[256];
    int fd = open(dev, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t r = pread(fd, sb, sizeof sb, 1024);   // superblock starts at byte 1024
    close(fd);
    if (r < 0x88)
        return 0;
    if (sb[0x38] != 0x53 || sb[0x39] != 0xEF)       // magic 0xEF53, little endian
        return 0;
    memcpy(label, sb + 0x78, 16);                   // s_volume_name
    label[16] = 0;
    return 1;
}

// Looks at every block device and mounts the one labeled DATA_LABEL on /data.
static int find_and_mount_data(void)
{
    DIR *d = opendir("/sys/class/block");
    if (!d)
        return 0;
    int ok = 0;
    struct dirent *e;
    while (!ok && (e = readdir(d))) {
        const char *n = e->d_name;
        if (n[0] == '.' || !strncmp(n, "loop", 4) || !strncmp(n, "ram", 3) || !strncmp(n, "sr", 2))
            continue;
        char dev[300], label[17];
        snprintf(dev, sizeof dev, "/dev/%s", n);
        if (!read_label(dev, label) || strcmp(label, DATA_LABEL) != 0)
            continue;
        if (mount(dev, "/data", "ext4", MS_NOATIME, NULL) == 0)
            ok = 1;
        else
            fprintf(stderr, "init: cannot mount %s: %s\n", dev, strerror(errno));
    }
    closedir(d);
    return ok;
}

static pid_t start_rnet(void)
{
    if (access("/bin/rnet", X_OK) != 0)
        return 0;
    pid_t p = fork();
    if (p == 0) {
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execl("/bin/rnet", "rnet", "daemon", (char *)NULL);
        _exit(127);
    }
    return p > 0 ? p : 0;
}

// The module loader (only present with the Ubuntu kernel, whose drivers are modules). It loads the drivers for
// the devices that exist and for those that appear later; network drivers wait until the firmware is ready.
static pid_t start_rmod(void)
{
    struct utsname u;
    char tables[300];
    if (uname(&u) != 0)
        return 0;
    snprintf(tables, sizeof tables, "/lib/modules/%s/modules.dep", u.release);
    if (access("/bin/rmod", X_OK) != 0 || access(tables, R_OK) != 0)
        return 0;
    pid_t p = fork();
    if (p == 0) {
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execl("/bin/rmod", "rmod", "watch", (char *)NULL);
        _exit(127);
    }
    return p > 0 ? p : 0;
}

// Tells the kernel where the Wi-Fi firmware is (on the data partition).
static void set_firmware_path(void)
{
    if (access("/data/firmware", R_OK) != 0)
        return;
    int fd = open("/sys/module/firmware_class/parameters/path", O_WRONLY);
    if (fd >= 0) {
        if (write(fd, "/data/firmware", 14) < 0)
            perror("init: firmware path");
        close(fd);
    }
}

int main(void)
{
    if (getpid() != 1) {
        fprintf(stderr, "rybikOS init must run as PID 1\n");
        return 1;
    }

    mnt("proc", "/proc", "proc");
    mnt("sysfs", "/sys", "sysfs");
    mnt("devtmpfs", "/dev", "devtmpfs");
    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mnt("tmpfs", "/tmp", "tmpfs");
    mnt("tmpfs", "/run", "tmpfs");

    if (sethostname("rybikos", 7) < 0)
        perror("init: sethostname");
    setenv("PATH", "/usr/bin:/bin", 1);
    setenv("TERM", "linux", 1);
    setenv("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt", 1);   // Python and the browser check HTTPS certificates with this

    // Make sure stdio points at the console even if the kernel didn't set it up.
    int fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
    }

    // Drivers first (Ubuntu kernel): USB and storage drivers are modules that must be loaded before the stick shows up.
    pid_t rmod_pid = start_rmod();

    // Find the data partition. USB drives can take a few seconds to show up (a bit longer when the
    // drivers still have to be loaded), so retry for up to ~12 seconds (~40 with the module loader).
    mkdir("/data", 0755);
    printf("\nrybikOS: looking for the data partition");
    fflush(stdout);
    int persistent = 0;
    int tries = rmod_pid ? 80 : 24;
    for (int i = 0; i < tries && !persistent; i++) {
        persistent = find_and_mount_data();
        if (!persistent) {
            putchar('.');
            fflush(stdout);
            usleep(500000);
        }
    }
    putchar('\n');
    if (!persistent) {
        // Fall back to RAM so everything still works, but nothing survives shutdown.
        mount("tmpfs", "/data", "tmpfs", 0, "size=64m");
        printf("No data partition found: files will NOT be saved.\n");
        sleep(2);
    }
    mkdir("/data/home", 0755);
    set_firmware_path();
    if (rmod_pid)
        kill(rmod_pid, SIGUSR1);   // now the network drivers may load: their firmware is reachable
    setenv("HOME", "/data/home", 1);
    setenv("RYBIKOS_PERSIST", persistent ? "1" : "0", 1);

    // The network daemon: Ethernet, Wi-Fi, DHCP. It runs in the background so booting never waits for it.
    pid_t rnet_pid = start_rnet();

    // Boot straight into the desktop unless the kernel command line says rybikos.text
    int want_gui = 1;
    {
        char cmd[1024] = "";
        int cfd = open("/proc/cmdline", O_RDONLY);
        if (cfd >= 0) {
            ssize_t n = read(cfd, cmd, sizeof cmd - 1);
            close(cfd);
            cmd[n > 0 ? n : 0] = 0;
        }
        if (strstr(cmd, "rybikos.text"))
            want_gui = 0;
    }

    for (;;) {
        pid_t menu = fork();
        if (menu < 0) {
            perror("init: fork");
            sleep(1);
            continue;
        }
        if (menu == 0) {
            setsid();
            ioctl(0, TIOCSCTTY, 1);
            if (want_gui)
                execl("/bin/rmenu", "rmenu", "--gui", (char *)NULL);
            else
                execl("/bin/rmenu", "rmenu", (char *)NULL);
            perror("init: cannot start /bin/rmenu");
            _exit(127);
        }

        // As PID 1 we must reap every orphaned child, not only the menu.
        for (;;) {
            int status;
            pid_t w = wait(&status);
            if (rnet_pid && w == rnet_pid) {   // the network daemon died: start it again
                sleep(2);
                rnet_pid = start_rnet();
                continue;
            }
            if (rmod_pid && w == rmod_pid) {   // the module loader died: start it again
                sleep(2);
                rmod_pid = start_rmod();
                if (rmod_pid) {
                    usleep(300000);   // let it install its signal handler first
                    kill(rmod_pid, SIGUSR1);
                }
                continue;
            }
            if (w == menu || (w < 0 && errno != EINTR))
                break;
        }
        printf("\n[init] menu exited, restarting...\n");
        want_gui = 0;   // never loop into a desktop that keeps failing
        sleep(1);
    }
}
