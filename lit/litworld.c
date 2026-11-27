/*
 * litworld — the LIT C loop that hosts the Python world.
 *
 * The boot chain is C init -> this C loop -> Python -> Hermes.  Python
 * is embedded with libpython; no separate host Python process is
 * started, and Hermes runs inside this process.
 *
 * Before Python starts, the loop builds a private mount namespace and
 * pivot_roots into a view that contains only:
 *
 *   - BusyBox (the one shell/toolbox),
 *   - Dropbear (the SSH wire),
 *   - the Python runtime and Hermes,
 *   - /opt/lit (the LIT userland), and the minimum /dev, /proc, /etc.
 *
 * The real filesystem, block devices, pacman/apt and the host userland
 * are not mounted in the view, so Hermes cannot see or execute them.
 */
#define _GNU_SOURCE
#include <Python.h>

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#define VIEW "/run/lit-view"

static void warnx_(const char *what)
{
    fprintf(stderr, "litworld: %s: %s\n", what, strerror(errno));
}

static void mkdir_p(const char *path)
{
    char buf[512];
    size_t len = strlen(path);

    if (len >= sizeof(buf)) {
        return;
    }
    memcpy(buf, path, len + 1);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0755);
            *p = '/';
        }
    }
    mkdir(buf, 0755);
}

static void make_link(const char *target, const char *path)
{
    if (symlink(target, path) != 0 && errno != EEXIST) {
        warnx_(path);
    }
}

/* Bind a file or directory into the view (creating the mountpoint). */
static void bind_path(const char *src, const char *dst)
{
    struct stat st;

    if (stat(src, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        mkdir_p(dst);
        if (mount(src, dst, NULL, MS_BIND | MS_REC, NULL) != 0) {
            warnx_(dst);
        }
    } else {
        int fd;
        mkdir_p(dst);
        fd = open(dst, O_CREAT | O_WRONLY, 0644);
        if (fd >= 0) {
            close(fd);
        }
        if (mount(src, dst, NULL, MS_BIND, NULL) != 0) {
            warnx_(dst);
        }
    }
}

static void mount_tmpfs(const char *dst, const char *opts)
{
    mkdir_p(dst);
    if (mount("tmpfs", dst, "tmpfs", 0, opts) != 0) {
        warnx_(dst);
    }
}

static void make_dev(void)
{
    const struct {
        const char *name;
        mode_t mode;
        unsigned maj, min;
    } nodes[] = {
        { "null",    S_IFCHR | 0666, 1, 3 },
        { "zero",    S_IFCHR | 0666, 1, 5 },
        { "full",    S_IFCHR | 0666, 1, 7 },
        { "random",  S_IFCHR | 0666, 1, 8 },
        { "urandom", S_IFCHR | 0666, 1, 9 },
        { "tty",     S_IFCHR | 0666, 5, 0 },
        { "console", S_IFCHR | 0600, 5, 1 },
        { "ptmx",    S_IFCHR | 0666, 5, 2 },
    };
    char path[256];

    mount_tmpfs(VIEW "/dev", "size=16m");
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        snprintf(path, sizeof(path), VIEW "/dev/%s", nodes[i].name);
        if (mknod(path, nodes[i].mode,
                  makedev(nodes[i].maj, nodes[i].min)) != 0) {
            warnx_(path);
        }
    }
    mkdir_p(VIEW "/dev/pts");
    if (mount("devpts", VIEW "/dev/pts", "devpts", 0,
              "newinstance,ptmxmode=0666,mode=0620") != 0) {
        warnx_("devpts");
    }
    make_link("/proc/self/fd", VIEW "/dev/fd");
    make_link("/proc/self/fd/0", VIEW "/dev/stdin");
    make_link("/proc/self/fd/1", VIEW "/dev/stdout");
    make_link("/proc/self/fd/2", VIEW "/dev/stderr");
}

static void make_view(void)
{
    static const char *applets[] = {
        "sh", "ash", "ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir",
        "ln", "chmod", "chown", "grep", "sed", "awk", "find", "xargs",
        "sort", "uniq", "tr", "cut", "wc", "head", "tail", "tee",
        "env", "ip", "ifconfig", "route", "ping", "ps", "kill",
        "sleep", "date", "dmesg", "mount", "umount", "mknod", "dd",
        "sync", "tar", "gzip", "gunzip", "zcat", "less", "vi",
        "echo", "printf", "test", "true", "false", "basename",
        "dirname", "touch", "stat", "du", "df", "free", "uname",
        "hostname", "id", "whoami", "netstat", "nc", "wget",
        "modprobe", "insmod", "rmmod", "losetup", "blkid", "hexdump",
        "od", "cmp", "diff", "patch", NULL
    };
    static const char *etc_files[] = {
        "passwd", "group", "shadow", "hosts", "resolv.conf",
        "nsswitch.conf", "shells", "localtime", "ld.so.cache", NULL
    };
    const char *busybox = "/bin/busybox";
    struct stat st;
    char path[256];

    if (unshare(CLONE_NEWNS) != 0) {
        warnx_("unshare");
    }
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    mount_tmpfs(VIEW, "size=64m");

    mkdir_p(VIEW "/bin");
    mkdir_p(VIEW "/sbin");
    mkdir_p(VIEW "/usr/bin");
    mkdir_p(VIEW "/usr/sbin");
    mkdir_p(VIEW "/usr/lib");
    mkdir_p(VIEW "/etc");
    mkdir_p(VIEW "/opt");
    mkdir_p(VIEW "/root");
    mkdir_p(VIEW "/run");
    mkdir_p(VIEW "/tmp");
    mkdir_p(VIEW "/var");
    mkdir_p(VIEW "/proc");

    if (stat(busybox, &st) != 0) {
        busybox = "/usr/bin/busybox";
    }
    bind_path(busybox, VIEW "/bin/busybox");
    for (size_t i = 0; applets[i]; i++) {
        snprintf(path, sizeof(path), VIEW "/bin/%s", applets[i]);
        make_link("busybox", path);
    }
    make_link("/bin/busybox", VIEW "/usr/bin/env");
    make_link("bin", VIEW "/sbin");

    /* The Python runtime needs the system shared libraries; expose the
     * library directory (not the host command set) at /usr/lib, /lib
     * and /lib64. */
    bind_path("/usr/lib", VIEW "/usr/lib");
    mkdir_p(VIEW "/lib");
    bind_path("/usr/lib", VIEW "/lib");
    mkdir_p(VIEW "/lib64");
    bind_path("/usr/lib", VIEW "/lib64");

    /* The LIT userland, the Python runtime, and Hermes. */
    bind_path("/opt/miniconda3", VIEW "/opt/miniconda3");
    bind_path("/opt/hermes", VIEW "/opt/hermes");
    bind_path("/opt/lit", VIEW "/opt/lit");

    /* Dropbear, the SSH wire, and the LIT runners. */
    mkdir_p(VIEW "/usr/sbin");
    bind_path("/usr/sbin/dropbear", VIEW "/usr/sbin/dropbear");
    bind_path("/usr/bin/litclock", VIEW "/usr/bin/litclock");
    bind_path("/usr/bin/litc", VIEW "/usr/bin/litc");

    /* Minimum /etc.  Host keys live in the view's own /etc/dropbear. */
    for (size_t i = 0; etc_files[i]; i++) {
        char src[256], dst[256];
        snprintf(src, sizeof(src), "/etc/%s", etc_files[i]);
        snprintf(dst, sizeof(dst), VIEW "/etc/%s", etc_files[i]);
        bind_path(src, dst);
    }
    bind_path("/etc/ssl", VIEW "/etc/ssl");
    /* TUI/terminfo and timezone data are visible; the host command set
     * is not. */
    bind_path("/usr/share/terminfo", VIEW "/usr/share/terminfo");
    bind_path("/usr/share/zoneinfo", VIEW "/usr/share/zoneinfo");
    bind_path("/usr/share/locale", VIEW "/usr/share/locale");
    mkdir_p(VIEW "/etc/dropbear");
    chmod(VIEW "/etc/dropbear", 0700);
    make_link("/proc/mounts", VIEW "/etc/mtab");

    bind_path("/root", VIEW "/root");

    mkdir_p(VIEW "/proc");
    if (mount("proc", VIEW "/proc", "proc", 0, NULL) != 0) {
        warnx_("proc");
    }

    make_dev();

    mount_tmpfs(VIEW "/run", "size=16m");
    mount_tmpfs(VIEW "/tmp", "size=256m");
    chmod(VIEW "/tmp", 01777);
    mount_tmpfs(VIEW "/var", "size=64m");

    mkdir_p(VIEW "/oldroot");
    if (chdir(VIEW) != 0) {
        warnx_("chdir view");
    }
    if (syscall(SYS_pivot_root, VIEW, VIEW "/oldroot") == 0) {
        chdir("/");
        umount2("/oldroot", MNT_DETACH);
        rmdir("/oldroot");
    } else {
        warnx_("pivot_root");
        if (chroot(VIEW) != 0) {
            warnx_("chroot");
        }
        chdir("/");
    }
    fprintf(stderr, "litworld: view isolated (busybox + ssh + runtime)\n");
}

PyMODINIT_FUNC PyInit_litabi(void);

/* Never let PID 1 exit: a failed world drops to the view's BusyBox
 * shell, where the actual traceback can be read and the box stays up. */
static void drop_to_shell(const char *why)
{
    fprintf(stderr, "litworld: %s; dropping to the view's BusyBox shell\n",
            why);
    fflush(stderr);
    execl("/bin/sh", "sh", NULL);
    warnx_("/bin/sh");
    for (;;) {
        pause();
    }
}

static const char *WORLD =
    "import sys\n"
    "sys.path.insert(0, '/opt/lit')\n"
    "sys.path.insert(0, '/opt/hermes/hermes-agent')\n"
    "import world\n"
    "world.enter_hermes()\n";

int main(int argc, char **argv)
{
    PyStatus status;
    PyConfig config;
    int rc;

    (void)argc;
    (void)argv;

    make_view();
    fprintf(stderr, "litworld: view ready\n");
    fflush(stderr);

    /* A frozen program: advance the LITF state on every clock edge; no
     * opcode interpreter loop.  Without one, run the embedded Python
     * world so Hermes remains available. */
    if (access("/opt/lit/world.litf", R_OK) == 0) {
        execl("/usr/bin/litclock", "litclock", "--hz", "1000",
              "/opt/lit/world.litf", NULL);
        warnx_("litclock");
    }

    /* The LIT ABI must be importable as `litabi`; it carries the
     * quartz clock and the top-level code-unit runner. */
    if (PyImport_AppendInittab("litabi", PyInit_litabi) < 0) {
        fprintf(stderr, "litworld: cannot register litabi\n");
    }

    PyConfig_InitPythonConfig(&config);
    config.parse_argv = 0;
    PyConfig_SetBytesString(&config, &config.program_name,
                            "/usr/bin/litworld");
    PyConfig_SetBytesString(&config, &config.home, "/opt/miniconda3");
    PyConfig_SetBytesString(&config, &config.prefix, "/opt/miniconda3");
    PyConfig_SetBytesString(&config, &config.exec_prefix, "/opt/miniconda3");

    status = Py_InitializeFromConfig(&config);
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) {
        fprintf(stderr, "litworld: python init failed: %s\n",
                status.err_msg ? status.err_msg : "unknown");
        drop_to_shell("python init failed");
    }

    fprintf(stderr, "litworld: python ready\n");
    fflush(stderr);
    rc = PyRun_SimpleString(WORLD);
    if (rc != 0) {
        PyErr_Print();
        drop_to_shell("the Python world raised");
    }
    Py_FinalizeEx();
    drop_to_shell("the Python world finished");
    return 0;
}
