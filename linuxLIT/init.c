/*
 * linuxLIT/init.c — PID 1: the C door into the Python world.
 *
 * init is C.  It mounts the pseudo filesystems, performs the early
 * switch-root, and then enters Python:
 *
 *   install mode  -> Python install.py controls the disk install
 *   system mode   -> Python world (world.py) on the console
 *
 * The LIT engine is C (`/usr/bin/litc`, `lit_core.h`); Python can call
 * it whenever the world wants LIT computation.  There is no Python
 * LIT interface in init, no QEMU, and no guest VM.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#define SYSROOT "/sysroot"
#define PYTHON  "/opt/miniconda3/bin/python"
#define INSTALL "/opt/lit/install.py"
#define WORLD   "/opt/lit/world.py"
#define BUILD   "/opt/lit/build-target.sh"

static char cmdline[4096];

static void say(const char *msg)
{
    printf("lit-init: %s\n", msg);
    fflush(stdout);
}

static void mount_pseudo(void)
{
    mkdir("/proc", 0555);
    mkdir("/sys", 0555);
    mkdir("/dev", 0755);
    mkdir("/dev/pts", 0755);
    mkdir("/dev/shm", 01777);
    mkdir("/run", 0755);
    mkdir("/tmp", 01777);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mount("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777");
    mount("tmpfs", "/run", "tmpfs", 0, "mode=755");
    mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777");
}

static void mount_efivars(void)
{
    struct stat st;
    if (stat("/sys/firmware/efi", &st) == 0 && S_ISDIR(st.st_mode)) {
        mkdir("/sys/firmware/efi/efivars", 0755);
        mount("efivarfs", "/sys/firmware/efi/efivars", "efivarfs", 0, NULL);
    }
}

static void read_cmdline(void)
{
    int fd = open("/proc/cmdline", O_RDONLY);
    ssize_t n = -1;

    if (fd >= 0) {
        n = read(fd, cmdline, sizeof(cmdline) - 1);
        close(fd);
    }
    if (n < 0) {
        n = 0;
    }
    cmdline[n] = '\0';
    {
        size_t len = strlen(cmdline);
        while (len > 0 &&
               (cmdline[len - 1] == '\n' || cmdline[len - 1] == '\r')) {
            cmdline[--len] = '\0';
        }
    }
}

static int karg(const char *key, char *out, size_t outlen)
{
    size_t klen = strlen(key);
    const char *p = cmdline;

    while (*p) {
        while (*p == ' ') {
            p++;
        }
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *e = v;
            size_t n;
            while (*e && *e != ' ') {
                e++;
            }
            n = (size_t)(e - v);
            if (n >= outlen) {
                n = outlen - 1;
            }
            memcpy(out, v, n);
            out[n] = '\0';
            return 1;
        }
        while (*p && *p != ' ') {
            p++;
        }
    }
    return 0;
}

static int read_file(const char *path, char *buf, size_t len)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    return 0;
}

/* The kernel's ip=dhcp writes the lease (and nameservers) to
 * /proc/net/pnp; glibc and Hermes want /etc/resolv.conf.  Do it here,
 * before Python, so the very first agent call can resolve. */
static void write_resolv(void)
{
    char buf[4096];
    char *save = NULL;
    int out;

    if (read_file("/proc/net/pnp", buf, sizeof(buf)) != 0) {
        return;
    }
    out = open("/etc/resolv.conf", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        return;
    }
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "nameserver ", 11) == 0) {
            dprintf(out, "nameserver %s\n", line + 11);
        }
    }
    close(out);
}

/* root=PARTUUID=... -> /dev/... via the block uevent. */
static int resolve_root(const char *spec, char *out, size_t outlen)
{
    if (strncmp(spec, "/dev/", 5) == 0) {
        snprintf(out, outlen, "%s", spec);
        return 0;
    }
    if (strncmp(spec, "PARTUUID=", 9) == 0) {
        const char *want = spec + 9;
        DIR *dir = opendir("/sys/class/block");
        struct dirent *de;

        if (!dir) {
            return -1;
        }
        while ((de = readdir(dir)) != NULL) {
            char path[512], buf[1024];

            if (de->d_name[0] == '.') {
                continue;
            }
            snprintf(path, sizeof(path), "/sys/class/block/%s/uevent",
                     de->d_name);
            if (read_file(path, buf, sizeof(buf)) != 0) {
                continue;
            }
            {
                char needle[600];
                snprintf(needle, sizeof(needle), "PARTUUID=%s", want);
                if (strstr(buf, needle)) {
                    snprintf(out, outlen, "/dev/%s", de->d_name);
                    closedir(dir);
                    return 0;
                }
            }
        }
        closedir(dir);
    }
    return -1;
}

static int wait_node(const char *path, int tenths)
{
    for (int i = 0; i < tenths; i++) {
        if (access(path, F_OK) == 0) {
            return 0;
        }
        usleep(100000);
    }
    return access(path, F_OK) == 0 ? 0 : -1;
}

static void exec_init_again(void)
{
    setenv("LIT_ROOTED", "1", 1);
    execl("/init", "/init", NULL);
    perror("lit-init: exec /init");
    _exit(127);
}

/* Early stage: mount LITROOT, move the pseudo filesystems, pivot_root. */
static void switch_root(const char *spec)
{
    char dev[512];
    const char *subs[] = {"/proc", "/sys", "/dev", "/run", "/tmp"};

    if (resolve_root(spec, dev, sizeof(dev)) != 0) {
        printf("lit-init: cannot resolve root=%s\n", spec);
        fflush(stdout);
        _exit(1);
    }
    say(dev);
    if (wait_node(dev, 150) != 0) {
        printf("lit-init: root device never appeared: %s\n", dev);
        fflush(stdout);
        _exit(1);
    }
    mkdir(SYSROOT, 0755);
    if (mount(dev, SYSROOT, "ext4", 0, NULL) != 0) {
        printf("lit-init: cannot mount %s: %s\n", dev, strerror(errno));
        fflush(stdout);
        _exit(1);
    }
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        char target[512];
        snprintf(target, sizeof(target), "%s%s", SYSROOT, subs[i]);
        mkdir(target, 0755);
        if (mount(subs[i], target, NULL, MS_MOVE, NULL) != 0) {
            printf("lit-init: move %s: %s\n", subs[i], strerror(errno));
            fflush(stdout);
        }
    }
    mkdir(SYSROOT "/oldroot", 0755);
    if (syscall(SYS_pivot_root, SYSROOT, SYSROOT "/oldroot") == 0) {
        chdir("/");
        umount2("/oldroot", MNT_DETACH);
        rmdir("/oldroot");
        exec_init_again();
    }
    /* pivot_root can be unavailable; chroot keeps the initramfs. */
    printf("lit-init: pivot_root failed (%s); using chroot\n", strerror(errno));
    fflush(stdout);
    if (chroot(SYSROOT) != 0) {
        printf("lit-init: chroot: %s\n", strerror(errno));
        fflush(stdout);
        _exit(1);
    }
    chdir("/");
    exec_init_again();
}

/* Install mode: Python controls the disk install. */
static void exec_installer(const char *target)
{
    mount_efivars();
    setenv("PYTHONPATH", "/opt/lit", 1);
    execl(PYTHON, "python", "-c",
          "import sys; sys.path.insert(0, '/opt/lit'); "
          "import install; install.run(sys.argv[1])",
          target, NULL);
    printf("lit-init: cannot exec the Python installer: %s\n",
           strerror(errno));
    fflush(stdout);
    _exit(127);
}

/* System mode: enter the LIT C loop, which hosts the Python world.
 * Python is embedded in the loop; Hermes runs inside it in-process. */
static void exec_world(void)
{
    execl("/usr/bin/litworld", "litworld", NULL);
    /* Fallback only: the old host-Python path. */
    setenv("PYTHONPATH", "/opt/lit", 1);
    execl(PYTHON, "python", WORLD, NULL);
    execl(PYTHON, "python", "-i", NULL);
    printf("lit-init: cannot enter the LIT world: %s\n", strerror(errno));
    fflush(stdout);
    _exit(127);
}

/* Build mode: this machine scans itself, compiles its own kernel, then
 * installs the result on P1/P2 and reboots into it. */
static void exec_build(void)
{
    setenv("LIT_BUILD", "1", 1);
    execl("/bin/sh", "sh", BUILD, NULL);
    printf("lit-init: cannot exec the on-target build: %s\n",
           strerror(errno));
    fflush(stdout);
    _exit(127);
}

/* Optional: run the C engine directly with a bytecode program. */
static void exec_c_engine(const char *prog, int python_code)
{
    if (python_code) {
        execl("/lit", "lit", "bytecode", "--python", prog, NULL);
    } else {
        execl("/lit", "lit", "bytecode", prog, NULL);
    }
    printf("lit-init: cannot exec the C engine: %s\n", strerror(errno));
    fflush(stdout);
    _exit(127);
}

int main(void)
{
    char target[256], root[512], prog[512], build[16];

    setenv("PATH",
           "/opt/miniconda3/bin:/opt/hermes/hermes-agent:"
           "/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("SHELL", "/bin/sh", 1);
    setenv("HOME", "/root", 1);
    setenv("TERM", "linux", 1);
    setenv("LANG", "C.UTF-8", 1);
    setenv("LC_ALL", "C.UTF-8", 1);
    setenv("PYTHONUTF8", "1", 1);
    setenv("PYTHONIOENCODING", "utf-8", 1);
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1);

    mount_pseudo();
    read_cmdline();
    sethostname("lit", 3);
    write_resolv();

    if (karg("lit.install", target, sizeof(target))) {
        say("install mode: Python controls the disk install");
        exec_installer(target);
    }

    if (karg("lit.build", build, sizeof(build))) {
        say("build mode: scan this machine, compile its kernel, install, reboot");
        exec_build();
    }

    if (!getenv("LIT_ROOTED") &&
        (karg("root", root, sizeof(root)) ||
         karg("lit.root", root, sizeof(root)))) {
        say("early mode: switching to LITROOT");
        switch_root(root);
    }

    if (karg("lit.program", prog, sizeof(prog))) {
        char py[8];
        int python_code = karg("lit.python", py, sizeof(py)) &&
                          strcmp(py, "1") == 0;
        say("C engine mode: lit bytecode");
        exec_c_engine(prog, python_code);
    }

    say("system mode: entering the Python world");
    exec_world();
    return 0;
}
