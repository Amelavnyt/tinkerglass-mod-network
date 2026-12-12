// SPDX-License-Identifier: AGPL-3.0-or-later
/* Paths, files, commands and processes. In the host test's dry run a command prints
 * $TG_WIFI_ROOT/dry/<program> when that file exists. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_network_contract.h"

static const char *const DAEMONS[] = { "hostapd", "dnsmasq", "wpa_supplicant" };
#define NDAEMONS (sizeof DAEMONS / sizeof *DAEMONS)

static const volatile sig_atomic_t *g_stop;
/* signalled by the last daemons_stop, with their start times: they may still be in /proc, and only that instance
 * is excused, not a later process (DJI's) that got its pid */
static struct { pid_t pid; unsigned long long start; } g_stopped[NDAEMONS];
static size_t g_nstopped;

int net_fail(char *err, size_t n, const char *fmt, ...) {
    if (err && n) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, n, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static void trim(char *s) {
    size_t l = strlen(s);
    while (l && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ')) s[--l] = 0;
}

/* ---- paths and files ---------------------------------------------------------------------- */

void sys_path(char *out, size_t n, const char *fmt, ...) {
    const char *root = wifi_dry_run() ? getenv("TG_WIFI_ROOT") : NULL;
    int k = snprintf(out, n, "%s", root ? root : "");
    if (k < 0 || (size_t)k >= n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + k, n - (size_t)k, fmt, ap);
    va_end(ap);
}

void sys_run_path(char *out, size_t n, const char *name) {
    const char *dir = getenv("TG_RUN_DIR");
    if (dir && *dir) snprintf(out, n, "%s/%s", dir, name);
    else sys_path(out, n, "%s/" TG_NETWORK_MOD "/%s", TG_PATH_RUN, name);
}

int sys_read(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = read(fd, buf, n - 1);
    int e = errno;
    close(fd);
    errno = e;
    if (r < 0) return -1;
    buf[r] = 0;
    return (int)r;
}

/* O_NOFOLLOW: a symlink planted in the run dir must not redirect a write to its target */
static int write_file(const char *path, mode_t mode, const char *text, size_t len, int sync) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    int rc = write(fd, text, len) == (ssize_t)len && fchmod(fd, mode) == 0 && (!sync || fsync(fd) == 0) ? 0 : -1;
    int e = errno;
    if (close(fd) < 0 && !rc) return -1;
    errno = e;
    return rc;
}

int sys_write(const char *path, mode_t mode, const char *text, size_t len) { return write_file(path, mode, text, len, 0); }

/* State other processes read, and that must survive a power cut: written and synced under a temporary name,
 * then published whole. exclusive: link() fails with EEXIST where rename() would replace. The directory sync
 * is best effort: the file is published by then. */
int sys_publish(const char *path, mode_t mode, const char *text, size_t len, int exclusive) {
    char tmp[NET_PATH_MAX + 24], dir[NET_PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    int rc = write_file(tmp, mode, text, len, 1);
    if (rc == 0) rc = exclusive ? link(tmp, path) : rename(tmp, path);
    int e = errno;
    if (rc < 0 || exclusive) unlink(tmp);
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (rc == 0 && slash) {
        *slash = 0;
        int fd = open(*dir ? dir : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) {
            if (fsync(fd) < 0) {}
            close(fd);
        }
    }
    errno = e;
    return rc;
}

void sys_mkdirs(const char *path, mode_t mode) {
    char b[NET_PATH_MAX];
    snprintf(b, sizeof b, "%s", path);
    for (char *p = b + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(b, mode);
        *p = '/';
    }
    mkdir(b, mode);
}

/* hostapd and wpa_supplicant run as the wifi user: what they read or create must be theirs */
static int give_to_daemon(const char *path) {
    if (wifi_dry_run() || geteuid() != 0) return 0;
    return chown(path, TG_WIFI_DAEMON_UID, TG_WIFI_DAEMON_UID);
}

int sys_write_conf(const char *path, const char *text, int len, int for_daemon, char *err, size_t n) {
    if (len < 0 || len >= NET_CONF_MAX) return net_fail(err, n, "config %s too long", path);
    if (sys_write(path, 0600, text, (size_t)len) < 0) return net_fail(err, n, "cannot write %s: %s", path, strerror(errno));
    if (for_daemon && give_to_daemon(path) < 0)
        return net_fail(err, n, "cannot hand %s to the daemon user: %s", path, strerror(errno));
    return 0;
}

void sys_sockets_dir(char *out, size_t n) { sys_run_path(out, n, TG_WIFI_SOCKETS_NAME); }

/* The daemons' control sockets: our own directory in the run dir, theirs to create sockets in. Made once per
 * bring-up, and only a real directory: a symlink there would hand its target to the daemon user. */
int sys_sockets_prepare(char *err, size_t n) {
    char p[NET_PATH_MAX];
    sys_sockets_dir(p, sizeof p);
    if (mkdir(p, 0770) < 0 && errno != EEXIST) return net_fail(err, n, "cannot create %s: %s", p, strerror(errno));
    int fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return net_fail(err, n, "%s is not a directory of ours: %s", p, strerror(errno));
    int rc = wifi_dry_run() || geteuid() != 0 ? 0 : fchown(fd, TG_WIFI_DAEMON_UID, TG_WIFI_DAEMON_UID) || fchmod(fd, 0770);
    int e = errno;
    close(fd);
    return rc ? net_fail(err, n, "cannot hand %s to the daemon user: %s", p, strerror(e)) : 0;
}

/* ---- time --------------------------------------------------------------------------------- */

/* CLOCK_BOOTTIME: a DHCP lease runs on while the goggles are suspended */
long long sys_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

void sys_stop_on(const volatile sig_atomic_t *flag) { g_stop = flag; }

static int stopped(void) { return g_stop && *g_stop; }

int sys_nap(int ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
    return stopped();
}

/* Host test only: with $TG_RUN_DIR/pause.<name> present, <name>.paused appears and this waits until the pause
 * file is gone: a test holds a process at that point to set up a race deterministically. */
void sys_test_pause(const char *name) {
#ifdef TG_WIFI_HOST_TEST
    char p[NET_PATH_MAX], at[NET_PATH_MAX], file[64];
    snprintf(file, sizeof file, "pause.%s", name);
    sys_run_path(p, sizeof p, file);
    if (access(p, F_OK)) return;
    snprintf(file, sizeof file, "%s.paused", name);
    sys_run_path(at, sizeof at, file);
    sys_write(at, 0644, "", 0);
    while (access(p, F_OK) == 0) usleep(20000);
#else
    (void)name;
#endif
}

/* ---- commands ----------------------------------------------------------------------------- */

static void dry_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dry_log(const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if ((size_t)k > sizeof b - 2) k = (int)sizeof b - 2;
    b[k++] = '\n';
    int fd = open(getenv("TG_WIFI_DRY_RUN"), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (write(fd, b, (size_t)k) < 0) {}
    close(fd);
}

/* After a program ran, each file in dry/<program>.then/ replaces the one of that name in dry/: what a later
 * command answers (a channel that changed while DHCP ran, a command that fails the second time). */
static void dry_then(const char *prog) {
    char dir[NET_PATH_MAX];
    sys_path(dir, sizeof dir, "/dry/%s.then", prog);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char from[NET_PATH_MAX + 300], to[NET_PATH_MAX];
        snprintf(from, sizeof from, "%s/%s", dir, e->d_name);
        sys_path(to, sizeof to, "/dry/%s", e->d_name);
        rename(from, to);
    }
    closedir(d);
}

/* dry/<program> is its output, dry/<program>.exit its exit status (0 without one) */
static int dry_command(const char *const argv[], char *out, size_t n) {
    char line[768] = "", p[NET_PATH_MAX], code[16];
    for (int i = 0; argv[i]; i++) {
        size_t l = strlen(line);
        snprintf(line + l, sizeof line - l, "%s%s", i ? " " : "", argv[i]);
    }
    dry_log("%s", line);
    const char *prog = strrchr(argv[0], '/');
    prog = prog ? prog + 1 : argv[0];
    if (out && n) {
        sys_path(p, sizeof p, "/dry/%s", prog);
        if (sys_read(p, out, n) < 0) out[0] = 0;
        trim(out);
    }
    sys_path(p, sizeof p, "/dry/%s.exit", prog);
    int rc = sys_read(p, code, sizeof code) > 0 ? atoi(code) : 0;
    dry_then(prog);
    return rc;
}

/* A capture reads the command's output from a pipe while it runs (nothing is written to the run dir, which is
 * on flash); beyond n - 1 bytes it is read and dropped, so the command never blocks on a full pipe. One pass
 * reads at most a pipe's worth: a command that writes without pause must not keep the runner from its deadline. */
typedef struct {
    int fd;
    char *out;
    size_t n, len;
} capture_t;

#define DRAIN_MAX 65536

static void capture_drain(capture_t *c) {
    if (c->fd < 0) return;
    for (size_t got = 0; got < DRAIN_MAX;) {
        char sink[4096];
        size_t room = c->n - 1 - c->len;
        ssize_t r = room ? read(c->fd, c->out + c->len, room) : read(c->fd, sink, sizeof sink);
        if (r <= 0) return;
        if (room) c->len += (size_t)r;
        got += (size_t)r;
    }
}

/* Set in udhcpc's script: its commands stay in udhcpc's process group, so the holder's kill of a cancelled
 * DHCP run reaches an `ip addr add` the script started. */
static int g_shared_group;

void sys_share_group(void) { g_shared_group = 1; }

static void exec_child(const char *const argv[], int outfd) {
    if (!g_shared_group) setpgid(0, 0);
    int nul = open("/dev/null", O_RDONLY);
    if (nul >= 0) dup2(nul, 0);
    dup2(outfd, 1);
    dup2(outfd, 2);
    for (int fd = 3; fd < 1024; fd++) close(fd);
    execv(argv[0], (char *const *)argv);
    dprintf(2, "%s: %s", argv[0], strerror(errno));
    _exit(127);
}

#define GROUP_GONE_MS 1000

/* A process group this runner made and killed is gone before the runner returns */
static void group_gone(pid_t pid) {
    if (g_shared_group) return;
    kill(-pid, SIGKILL);
    for (long long gone = sys_ms() + GROUP_GONE_MS; kill(-pid, 0) == 0 && sys_ms() < gone;) usleep(5000);
}

/* Its exit status, or a RUN_ value once it was killed with its whole process group, also when a signal ended it
 * (its group may still run): what the caller undoes next must not be redone by a member still finishing. */
static int wait_child(pid_t pid, int ms, int stoppable, capture_t *c) {
    long long end = sys_ms() + ms;
    for (;;) {
        int st;
        capture_drain(c);
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid && WIFEXITED(st)) return WEXITSTATUS(st);
        if (r == pid) {
            group_gone(pid);
            return RUN_SIGNALED;
        }
        if (r < 0 && errno != EINTR) return RUN_FAILED;
        int why = stoppable && stopped() ? RUN_STOPPED : sys_ms() >= end ? RUN_TIMEOUT : 0;
        if (why) {
            kill(g_shared_group ? pid : -pid, SIGKILL);
            waitpid(pid, NULL, 0);
            group_gone(pid);
            return why;
        }
        usleep(5000);
    }
}

static int run(const char *const argv[], int ms, int stoppable, char *out, size_t n) {
    if (out && n) out[0] = 0;
    if (stoppable && stopped()) return RUN_STOPPED;     /* a fast command would be done before wait_child looks */
    if (wifi_dry_run()) return dry_command(argv, out, n);
    capture_t c = { .fd = -1, .out = out, .n = n };
    int pfd[2], outfd;
    /* nonblocking on the read end only (the command's stdout stays blocking); without it, no capture */
    if (out && n && pipe2(pfd, O_CLOEXEC) == 0) {
        if (fcntl(pfd[0], F_SETFL, O_NONBLOCK) == 0) {
            c.fd = pfd[0];
            outfd = pfd[1];
        } else {
            close(pfd[0]);
            close(pfd[1]);
            outfd = open("/dev/null", O_RDWR | O_CLOEXEC);
        }
    } else {
        outfd = open("/dev/null", O_RDWR | O_CLOEXEC);
    }
    pid_t pid = fork();
    if (pid == 0) exec_child(argv, outfd);
    if (outfd >= 0) close(outfd);
    if (pid < 0) {
        if (c.fd >= 0) close(c.fd);
        return RUN_FAILED;
    }
    if (!g_shared_group) setpgid(pid, pid);
    int rc = wait_child(pid, ms, stoppable, &c);
    if (c.fd >= 0) {
        capture_drain(&c);
        close(c.fd);
        out[c.len] = 0;
        trim(out);
    }
    return rc;
}

/* argv (no shell, stdin /dev/null) until it exits or ms passed; with out, its output (stdout and stderr),
 * trimmed. Its exit status, or a RUN_ value. */
int sys_run(const char *const argv[], int ms, char *out, size_t n) { return run(argv, ms, 0, out, n); }

/* the same, and a stop kills it */
int sys_run_stoppable(const char *const argv[], int ms, char *out, size_t n) { return run(argv, ms, 1, out, n); }

/* "<what> failed (<why>)[: <first line of out>]" */
int sys_failed(const char *what, int rc, int ms, const char *out, char *err, size_t n) {
    char why[48];
    if (rc > 0) snprintf(why, sizeof why, "exit %d", rc);
    else if (rc == RUN_TIMEOUT) snprintf(why, sizeof why, "timed out after %d ms", ms);
    else if (rc == RUN_SIGNALED) snprintf(why, sizeof why, "killed by a signal");
    else if (rc == RUN_STOPPED) snprintf(why, sizeof why, "interrupted");
    else snprintf(why, sizeof why, "could not run");
    int line = (int)strcspn(out, "\n");
    return net_fail(err, n, "%s failed (%s)%s%.*s", what, why, line ? ": " : "", line, out);
}

/* A command that has to succeed; its output is kept only for the message. A stop kills it: tgd kills the
 * starter soon after its SIGTERM, and the rollback (run with no stop flag set) must still get its turn. */
int sys_step(const char *what, const char *const argv[], int ms, char *err, size_t n) {
    char out[256] = "";
    int rc = run(argv, ms, 1, err ? out : NULL, sizeof out);
    return rc == 0 ? 0 : sys_failed(what, rc, ms, out, err, n);
}

/* ---- processes ---------------------------------------------------------------------------- */

static int comm_is(pid_t pid, const char *comm) {
    char p[NET_PATH_MAX], b[64];
    sys_path(p, sizeof p, "/proc/%d/comm", (int)pid);
    if (sys_read(p, b, sizeof b) < 0) return 0;
    trim(b);
    return !strcmp(b, comm);
}

/* The start time (field 22 of /proc/<pid>/stat, in clock ticks since boot) tells a process from a later one
 * that got its pid. 0 when the process is gone, a zombie included (kill(pid, 0) still succeeds for one).
 * proc is the /proc directory to read. */
unsigned long long proc_start(const char *proc, pid_t pid) {
    char p[NET_PATH_MAX], b[1024];
    snprintf(p, sizeof p, "%s/%d/stat", proc, (int)pid);
    if (sys_read(p, b, sizeof b) <= 0) return 0;
    /* comm is in parentheses and may hold spaces and parentheses: count from the last ')' */
    char *s = strrchr(b, ')');
    if (!s || s[1] != ' ' || s[2] == 'Z' || s[2] == 'X' || s[2] == 'x') return 0;
    s++;
    for (int field = 3; field < 22; field++) {
        s = strchr(s + 1, ' ');
        if (!s) return 0;
    }
    return strtoull(s, NULL, 10);
}

/* Our config path is on its command line; DJI's daemons run from DJI's own files. */
static int cmdline_has(pid_t pid, const char *comm) {
    char p[NET_PATH_MAX], conf[NET_PATH_MAX], name[40], b[1024];
    sys_path(p, sizeof p, "/proc/%d/cmdline", (int)pid);
    int n = sys_read(p, b, sizeof b - 1);
    if (n <= 0) return 0;
    snprintf(name, sizeof name, "%s.conf", comm);
    sys_run_path(conf, sizeof conf, name);
    for (int i = 0; i < n; i++)
        if (!b[i]) b[i] = ' ';
    b[n] = 0;
    return strstr(b, conf) != NULL;
}

/* The process a pidfile records is still the daemon we started: same name, same start time, our config. A
 * pid that someone else (DJI's own hostapd) has since been given is not ours to signal. */
static int alive(pid_t pid, unsigned long long start, const char *comm) {
    char proc[NET_PATH_MAX];
    sys_path(proc, sizeof proc, "/proc");
    return pid > 1 && start && comm_is(pid, comm) && proc_start(proc, pid) == start && cmdline_has(pid, comm) && (wifi_dry_run() || kill(pid, 0) == 0);
}

static int was_stopped(pid_t pid, unsigned long long start) {
    for (size_t i = 0; i < g_nstopped; i++)
        if (g_stopped[i].pid == pid && g_stopped[i].start == start) return 1;
    return 0;
}

/* a live process named comm (with ours, one with our config on its command line), other than the daemons we
 * just stopped; 0 if none. A zombie keeps its name but owns nothing. */
static pid_t proc_scan(const char *comm, int ours) {
    char p[NET_PATH_MAX];
    sys_path(p, sizeof p, "/proc");
    DIR *d = opendir(p);
    if (!d) return 0;
    pid_t found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (e->d_name[0] < '0' || e->d_name[0] > '9' || *end || pid <= 1) continue;
        unsigned long long start = comm_is((pid_t)pid, comm) ? proc_start(p, (pid_t)pid) : 0;
        if (start && !was_stopped((pid_t)pid, start) && (!ours || cmdline_has((pid_t)pid, comm))) found = (pid_t)pid;
    }
    closedir(d);
    return found;
}

pid_t proc_find(const char *comm) { return proc_scan(comm, 0); }

void daemon_pidfile(char *out, size_t n, const char *comm) {
    char name[32];
    snprintf(name, sizeof name, "%s.pid", comm);
    sys_run_path(out, n, name);
}

/* "<pid> <start time>"; the start time is 0 for a pidfile that has none */
static pid_t pidfile_pid(const char *comm, unsigned long long *start) {
    char p[NET_PATH_MAX], b[64];
    daemon_pidfile(p, sizeof p, comm);
    *start = 0;
    if (sys_read(p, b, sizeof b) < 0) return 0;
    char *rest;
    long pid = strtol(b, &rest, 10);
    *start = strtoull(rest, NULL, 10);
    return pid > 1 ? (pid_t)pid : 0;
}

/* the pid of our daemon comm, or 0 when the pidfile names nothing of ours */
static pid_t owned_pid(const char *comm) {
    unsigned long long start;
    pid_t pid = pidfile_pid(comm, &start);
    return alive(pid, start, comm) ? pid : 0;
}

int daemon_alive(const char *comm) { return owned_pid(comm) != 0; }

/* Records our daemon with its start time: the pidfile's pid (dnsmasq writes its own, a bare pid) or the
 * process of that name started with our config (hostapd and wpa_supplicant run as the wifi user and cannot
 * write a pidfile in our run dir). Teardown finds only what is recorded: when the record cannot be written the
 * daemon is stopped here, and it is -1 with the reason. */
static int daemon_record(const char *comm, char *err, size_t n) {
    unsigned long long start;
    pid_t pid = pidfile_pid(comm, &start);
    if (!pid || !comm_is(pid, comm) || !cmdline_has(pid, comm)) pid = proc_scan(comm, 1);
    if (!pid) return 0;
    char proc[NET_PATH_MAX], p[NET_PATH_MAX], b[48];
    sys_path(proc, sizeof proc, "/proc");
    daemon_pidfile(p, sizeof p, comm);
    start = proc_start(proc, pid);
    int k = snprintf(b, sizeof b, "%d %llu\n", (int)pid, start);
    if (sys_write(p, 0644, b, (size_t)k) == 0) return 0;
    int e = errno;
    if (wifi_dry_run()) dry_log("kill %s %d", comm, (int)pid);
    else {
        kill(pid, SIGTERM);
        for (long long end = sys_ms() + TG_WIFI_DOWN_MS; alive(pid, start, comm) && sys_ms() < end;) usleep(20000);
        if (alive(pid, start, comm)) kill(pid, SIGKILL);
    }
    return net_fail(err, n, "cannot record %s (pid %d) in %s: %s", comm, (int)pid, p, strerror(e));
}

/* "starting <comm>" as a step, then recorded also when the step failed or was stopped: a daemon it left
 * running is then found by the rollback, not refused as DJI's by the next up */
int daemon_start(const char *comm, const char *const argv[], char *err, size_t n) {
    char what[48];
    snprintf(what, sizeof what, "starting %s", comm);
    int rc = sys_step(what, argv, TG_WIFI_CMD_MS, err, n);
    return daemon_record(comm, rc ? NULL : err, rc ? 0 : n) || rc ? -1 : 0;
}

static void pidfile_remove(const char *comm) {
    char p[NET_PATH_MAX];
    daemon_pidfile(p, sizeof p, comm);
    unlink(p);
}

/* Our daemons, by pidfile: SIGTERM, SIGKILL after ms. A pidfile whose process is not the daemon it recorded
 * (gone, or the pid reused) is removed and its process left alone; one whose daemon outlived even SIGKILL is
 * kept, so the next teardown still finds it. Returns how many daemons were ours. */
int daemons_stop(int ms) {
    pid_t pids[NDAEMONS] = { 0 };
    unsigned long long starts[NDAEMONS] = { 0 };
    int ours = 0;
    g_nstopped = 0;
    for (size_t i = 0; i < NDAEMONS; i++) {
        pid_t pid = pidfile_pid(DAEMONS[i], &starts[i]);
        if (!alive(pid, starts[i], DAEMONS[i])) {
            pidfile_remove(DAEMONS[i]);
            continue;
        }
        pids[i] = pid;
        g_stopped[g_nstopped].pid = pid;
        g_stopped[g_nstopped++].start = starts[i];
        ours++;
        if (wifi_dry_run()) {
            dry_log("kill %s %d", DAEMONS[i], (int)pid);
            pidfile_remove(DAEMONS[i]);
        } else {
            kill(pid, SIGTERM);
        }
    }
    if (wifi_dry_run()) return ours;
    long long end = sys_ms() + ms;
    for (;;) {
        int left = 0;
        for (size_t i = 0; i < NDAEMONS; i++) left += pids[i] && alive(pids[i], starts[i], DAEMONS[i]);
        if (!left || sys_ms() >= end) break;
        usleep(20000);
    }
    int killed = 0;
    for (size_t i = 0; i < NDAEMONS; i++)
        if (pids[i] && alive(pids[i], starts[i], DAEMONS[i])) {
            kill(pids[i], SIGKILL);
            killed = 1;
        }
    if (killed) usleep(100000);
    for (size_t i = 0; i < NDAEMONS; i++)
        if (pids[i] && !alive(pids[i], starts[i], DAEMONS[i])) pidfile_remove(DAEMONS[i]);
    return ours;
}
