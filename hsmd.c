/* hsmd - hackable service manager, the supervising daemon.
 *
 * A service is a subdirectory of the service directory (svdir in config.h)
 * containing an executable ./run script that runs the daemon in the
 * foreground.  hsmd starts every service, reaps it when it dies and restarts
 * it, throttled so a crashing service cannot spin.  A service directory
 * containing a file named "down" is not started at boot; an executable
 * ./finish, if present, runs after every exit and holds the restart until
 * it is done (runit's contract).
 *
 * Unlike runit there is no process per service: one poll loop supervises
 * everything.  Signals arrive over a signalfd, commands arrive as text lines
 * over a unix socket ("up foo\n", "status\n", ...) written by the hsm client.
 * Each service runs in its own session/process group so stopping a service
 * signals its whole tree: SIGTERM first, SIGKILL killwait seconds later.
 *
 * hsmd runs in the foreground and logs to stderr.  Started by a user it
 * supervises that user's session services (svdir under $HOME).  Started by
 * root it supervises the system (sys_svdir, /var/service like runit), so
 * it can stand in for runsvdir as runit's stage 2.  As pid 1 it is the init
 * system: it runs bootscript, supervises, and on "hsm poweroff|reboot|halt"
 * (or ctrl-alt-del) stops everything, runs shutdownscript and calls
 * reboot(2).  Service stdout/stderr flow through a pipe into hsmd and land
 * in a rotated "log" file inside the service directory - or under
 * sys_logdir for the system, whose service dirs are read-only package
 * files (see log.c).
 *
 * hsmd also speaks runit's on-disk protocols, so runit's own tools work
 * against it unchanged: each service gets a supervise/ directory with
 * runsv's 20-byte status file, the "ok" fifo sv(8) probes to see that a
 * supervisor is alive, and the "control" fifo it writes one-letter
 * commands to (u/d/t/k/p/c...).  As pid 1 it honours runit-init's
 * shutdown request: stopit made executable, then SIGCONT.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "log.h"

/* run state: stopped, running, SIGTERM sent, ./finish running */
enum { SDOWN, SUP, STERM, SFINISH };
enum { WANTDOWN, WANTUP }; /* what the user asked for */

typedef struct {
    char name[NAMEMAX];
    pid_t pid; /* 0 when not running (the ./finish pid while SFINISH) */
    int state;
    int want;
    int seen;      /* directory still exists (scratch flag for scan) */
    long started;  /* monotonic seconds at last exec */
    long deadline; /* when to act next: restart a throttled service (SDOWN)
                    * or escalate to SIGKILL (STERM/SFINISH); 0 = now/none */
    int outfd;     /* read end of the service's stdout/stderr pipe, -1 = none */
    int infd;      /* write end; we keep it too so the pipe survives restarts
                    * (no EOF handling, grandchild output still lands here) */
    Log log;       /* rotated <servicedir>/log fed from outfd, see log.c */
    int paused;    /* SIGSTOPped through supervise/control ('p') */
    int okfd;      /* supervise/ok held open for reading: sv's liveness probe */
    int ctlfd;     /* supervise/control, read end; -1 = no supervise dir */
    int ctlwfd;    /* ...and a write end so it never reads EOF */
    unsigned char status[20]; /* supervise/status as last written */
} Service;

static Service sv[MAXSV];
static int nsv;
static char svroot[PATH_MAX];
static char sockfile[PATH_MAX];
static char logroot[PATH_MAX]; /* logs live under here; "" = service dir */
static int sigfd = -1, lsock = -1;
static int pid1;         /* we are init: boot/shutdown scripts, reboot(2) */
static int shuttingdown; /* every service wants down, exit when all dead */
static int rebootcmd;    /* what reboot(2) does afterwards, pid 1 only */

static long now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void unblocksignals(void) {
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
}

static void die(const char *msg) {
    fprintf(stderr, "hsmd: %s: %s\n", msg, strerror(errno));
    if (pid1) { /* pid 1 exiting panics the kernel: leave a shell instead */
        fprintf(stderr, "hsmd: cannot go on as init, starting a rescue "
                        "shell\n");
        unblocksignals();
        execl("/bin/sh", "sh", (char *)NULL);
    }
    exit(1);
}

/* expand a config.h path: absolute stays, anything else is $HOME-relative */
static void homepath(char *dst, size_t len, const char *p) {
    const char *home = getenv("HOME");
    if (p[0] == '/')
        snprintf(dst, len, "%s", p);
    else
        snprintf(dst, len, "%s/%s", home ? home : ".", p);
}

/* path inside a service directory; file == NULL gives the directory itself.
 * Returns a static buffer: use the result before the next call. */
static const char *svpath(const char *name, const char *file) {
    static char buf[PATH_MAX];
    int n;
    if (file)
        n = snprintf(buf, sizeof(buf), "%s/%s/%s", svroot, name, file);
    else
        n = snprintf(buf, sizeof(buf), "%s/%s", svroot, name);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        fprintf(stderr, "hsmd: path too long for %s\n", name);
        buf[0] = '\0';
    }
    return buf;
}

static void mkpath(const char *path) {
    char tmp[PATH_MAX], *p;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    mkdir(tmp, 0755);
}

static int executable(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & S_IXUSR);
}

static Service *findsv(const char *name) {
    int i;
    for (i = 0; i < nsv; i++)
        if (!strcmp(sv[i].name, name))
            return &sv[i];
    return NULL;
}

/* runit's supervise/ directory for a service: sv(8) opens "ok" for writing
 * to see that a supervisor holds its read end, reads "status" and writes
 * commands into "control".  Void's packages point supervise at a symlink
 * into /run, so a dangling link is followed and its target created. */
static void opensupervise(Service *s) {
    char dir[PATH_MAX], target[PATH_MAX], path[PATH_MAX + 16];
    struct stat st;
    ssize_t n;

    s->okfd = s->ctlfd = s->ctlwfd = -1;
    snprintf(dir, sizeof(dir), "%s", svpath(s->name, "supervise"));
    if (stat(dir, &st) < 0) {
        if ((n = readlink(dir, target, sizeof(target) - 1)) > 0) {
            target[n] = '\0';
            mkpath(target);
        } else {
            mkpath(dir);
        }
    }
    snprintf(path, sizeof(path), "%s/ok", dir);
    if (mkfifo(path, 0600) < 0 && errno != EEXIST)
        goto fail;
    if ((s->okfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
        goto fail;
    snprintf(path, sizeof(path), "%s/control", dir);
    if (mkfifo(path, 0600) < 0 && errno != EEXIST)
        goto fail;
    if ((s->ctlfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0 ||
        (s->ctlwfd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
        goto fail;
    return;
fail:
    fprintf(stderr, "hsmd: %s: no supervise dir (%s), sv will not see it\n",
            s->name, strerror(errno));
    if (s->okfd >= 0)
        close(s->okfd);
    if (s->ctlfd >= 0)
        close(s->ctlfd);
    s->okfd = s->ctlfd = -1;
}

static void closesupervise(Service *s) {
    if (s->okfd >= 0)
        close(s->okfd);
    if (s->ctlfd >= 0) {
        close(s->ctlfd);
        close(s->ctlwfd);
    }
    s->okfd = s->ctlfd = s->ctlwfd = -1;
}

/* write a small file atomically: NAME.new, then rename over NAME */
static void putfile(const char *dir, const char *name, const void *buf,
                    size_t len) {
    char tmp[PATH_MAX], path[PATH_MAX];
    int fd;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    snprintf(tmp, sizeof(tmp), "%s/%s.new", dir, name);
    if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0)
        return;
    if (write(fd, buf, len) == (ssize_t)len)
        rename(tmp, path);
    close(fd);
}

/* keep supervise/status (runsv's format: TAI64N stamp of the last state
 * change, pid little-endian, paused, want, got-TERM, state), the text
 * "stat" and "pid" files in step with the service; a no-op until something
 * changed.  The stamp moves only when pid or state do, like runsv's. */
static void writestatus(Service *s) {
    unsigned char st[20];
    char dir[PATH_MAX], text[64], pid[16];
    struct timespec ts;
    unsigned long long tai;
    unsigned long p = (unsigned long)s->pid;
    int i, n;

    if (s->okfd < 0)
        return;
    memcpy(st, s->status, sizeof(st));
    for (i = 12; i < 16; i++, p >>= 8)
        st[i] = p & 0xff;
    st[16] = s->paused != 0;
    st[17] = s->want == WANTUP ? 'u' : 'd';
    st[18] = s->state == STERM;
    st[19] = s->state == SFINISH ? 2 : s->state == SDOWN ? 0 : 1;
    if (!memcmp(st, s->status, sizeof(st)))
        return;
    if (memcmp(st + 12, s->status + 12, 4) || st[19] != s->status[19] ||
        !s->status[0]) { /* a real stamp starts with 0x40: first write */
        clock_gettime(CLOCK_REALTIME, &ts);
        tai = 4611686018427387914ULL + (unsigned long long)ts.tv_sec;
        for (i = 7; i >= 0; i--, tai >>= 8)
            st[i] = tai & 0xff;
        p = (unsigned long)ts.tv_nsec;
        for (i = 11; i >= 8; i--, p >>= 8)
            st[i] = p & 0xff;
    }
    memcpy(s->status, st, sizeof(st));

    snprintf(dir, sizeof(dir), "%s", svpath(s->name, "supervise"));
    putfile(dir, "status", st, sizeof(st));
    n = snprintf(text, sizeof(text), "%s%s%s%s\n",
                 st[19] == 2 ? "finish"
                 : st[19]    ? "run"
                             : "down",
                 s->paused ? ", paused" : "", st[18] ? ", got TERM" : "",
                 st[19] && s->want == WANTDOWN ? ", want down" : "");
    putfile(dir, "stat", text, (size_t)n);
    n = s->pid ? snprintf(pid, sizeof(pid), "%d\n", (int)s->pid) : 0;
    putfile(dir, "pid", pid, (size_t)n);
}

/* pick up new/removed service directories; cheap, callable any time */
static void scan(void) {
    DIR *d;
    struct dirent *e;
    struct stat st;
    Service *s;
    int i;

    if (!(d = opendir(svroot))) {
        fprintf(stderr, "hsmd: cannot open %s: %s\n", svroot, strerror(errno));
        return;
    }
    for (i = 0; i < nsv; i++)
        sv[i].seen = 0;
    while ((e = readdir(d))) {
        size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || len >= NAMEMAX)
            continue;
        if (!executable(svpath(e->d_name, "run")))
            continue;
        if ((s = findsv(e->d_name))) {
            s->seen = 1;
            continue;
        }
        if (nsv >= MAXSV) {
            fprintf(stderr, "hsmd: too many services, ignoring %s\n",
                    e->d_name);
            continue;
        }
        s = &sv[nsv++];
        memset(s, 0, sizeof(*s));
        memcpy(s->name, e->d_name, len + 1);
        s->outfd = s->infd = s->log.fd = -1;
        s->state = SDOWN;
        s->want = stat(svpath(s->name, "down"), &st) == 0 ? WANTDOWN : WANTUP;
        s->seen = 1;
        opensupervise(s);
        fprintf(stderr, "hsmd: new service %s (want %s)\n", s->name,
                s->want == WANTUP ? "up" : "down");
    }
    closedir(d);

    /* a vanished directory means: stop the service, forget it once dead */
    for (i = 0; i < nsv;) {
        if (!sv[i].seen) {
            sv[i].want = WANTDOWN;
            if (!sv[i].pid) {
                fprintf(stderr, "hsmd: dropping removed service %s\n",
                        sv[i].name);
                if (sv[i].outfd >= 0) {
                    close(sv[i].outfd);
                    close(sv[i].infd);
                }
                logclose(&sv[i].log);
                closesupervise(&sv[i]); /* sv now says "runsv not running" */
                sv[i] = sv[--nsv];
                continue;
            }
        }
        i++;
    }
}

/* one pipe + log per service, created on first start and kept forever */
static void openlog(Service *s) {
    char dir[PATH_MAX];
    int p[2], n;

    if (s->outfd >= 0)
        return;
    if (logroot[0])
        n = snprintf(dir, sizeof(dir), "%s/%s", logroot, s->name);
    else
        n = snprintf(dir, sizeof(dir), "%s", svpath(s->name, NULL));
    if (n < 0 || (size_t)n >= sizeof(dir)) {
        fprintf(stderr, "hsmd: log path too long for %s\n", s->name);
        return; /* service inherits hsmd's stderr instead */
    }
    if (pipe2(p, O_CLOEXEC) < 0) {
        fprintf(stderr, "hsmd: pipe %s: %s\n", s->name, strerror(errno));
        return;
    }
    fcntl(p[0], F_SETFL, O_NONBLOCK); /* read end only: pipe ends are
                                       * separate open file descriptions */
    s->outfd = p[0];
    s->infd = p[1];
    if (logroot[0])
        mkpath(dir);
    logopen(&s->log, dir);
}

static void drainlog(Service *s) {
    char buf[4096];
    ssize_t n;

    while (s->outfd >= 0 && (n = read(s->outfd, buf, sizeof(buf))) > 0)
        logwrite(&s->log, buf, (size_t)n);
}

/* fork/exec ./run or ./finish in the service dir, output into the log pipe;
 * a1/a2 are optional arguments.  Returns the pid, -1 when fork failed. */
static pid_t spawn(Service *s, const char *prog, const char *a1,
                   const char *a2) {
    pid_t pid = fork();

    if (pid < 0) {
        fprintf(stderr, "hsmd: fork %s: %s\n", s->name, strerror(errno));
        return -1;
    }
    if (pid == 0) {
        unblocksignals();
        setsid(); /* own session + process group: kill(-pid) hits the tree */
        if (chdir(svpath(s->name, NULL)) < 0)
            _exit(127);
        if (s->infd >= 0) { /* dup2 clears O_CLOEXEC on the copies */
            dup2(s->infd, 1);
            dup2(s->infd, 2);
        }
        execl(prog, prog, a1, a2, (char *)NULL);
        _exit(127);
    }
    return pid;
}

static void start(Service *s) {
    pid_t pid;

    openlog(s);
    if ((pid = spawn(s, "./run", NULL, NULL)) < 0) {
        s->deadline = now() + throttle; /* retry later */
        return;
    }
    s->pid = pid;
    s->state = SUP;
    s->started = now();
    s->deadline = 0;
    fprintf(stderr, "hsmd: %s started (pid %d)\n", s->name, (int)pid);
}

/* ask a running service to stop; tick() escalates to SIGKILL later */
static void stop(Service *s) {
    if (!s->pid || s->state != SUP)
        return;
    kill(-s->pid, SIGTERM);
    s->state = STERM;
    s->deadline = now() + killwait;
}

/* the service is gone: crashed quickly?  wait out the rest of the throttle
 * window before restarting it */
static void settle(Service *s) {
    long ran = now() - s->started;
    s->pid = 0;
    s->state = SDOWN;
    s->deadline = ran < throttle ? now() + (throttle - ran) : 0;
}

static void reap(void) {
    char code[16], sig[16];
    int status, i;
    Service *s;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (i = 0; i < nsv; i++)
            if (sv[i].pid == pid)
                break;
        if (i == nsv)
            continue; /* reparented grandchild (we are a subreaper): reaped */
        s = &sv[i];
        if (s->state == SFINISH) {
            settle(s);
            continue;
        }
        fprintf(stderr, "hsmd: %s exited (status %d) after %lds\n", s->name,
                WIFEXITED(status) ? WEXITSTATUS(status)
                                  : 128 + WTERMSIG(status),
                now() - s->started);
        settle(s);
        /* ./finish gets runit's arguments: exit code or -1, signal or 0 */
        if (!executable(svpath(s->name, "finish")))
            continue;
        snprintf(code, sizeof(code), "%d",
                 WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        snprintf(sig, sizeof(sig), "%d",
                 WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        if ((pid = spawn(s, "./finish", code, sig)) > 0) {
            s->pid = pid;
            s->state = SFINISH;
            s->deadline = now() + killwait; /* a stuck finish gets killed */
        }
    }
}

/* enforce want vs state on every service; returns poll timeout in ms
 * until the next timed action (-1 = nothing pending) */
static int tick(void) {
    long t = now(), next = LONG_MAX;
    Service *s;
    int i;

    for (i = 0; i < nsv; i++) {
        s = &sv[i];
        if ((s->state == STERM || s->state == SFINISH) && s->pid &&
            t >= s->deadline) {
            fprintf(stderr, "hsmd: %s %s, sending SIGKILL\n", s->name,
                    s->state == STERM ? "ignored SIGTERM" : "finish stuck");
            kill(-s->pid, SIGKILL);
            s->deadline = t + killwait;
        } else if (s->state == SUP && s->want == WANTDOWN) {
            stop(s);
        } else if (s->state == SDOWN && s->want == WANTUP && !shuttingdown &&
                   t >= s->deadline) {
            start(s);
        }
        if (s->state == STERM || s->state == SFINISH ||
            (s->state == SDOWN && s->want == WANTUP && !shuttingdown &&
             s->deadline > t))
            if (s->deadline < next)
                next = s->deadline;
        writestatus(s); /* every state change passes through here */
    }
    return next == LONG_MAX ? -1 : (int)(next - t) * 1000;
}

static int alldead(void) {
    int i;
    for (i = 0; i < nsv; i++)
        if (sv[i].pid)
            return 0;
    return 1;
}

static const char *statename(const Service *s) {
    if (s->state == SUP)
        return "run";
    if (s->state == STERM)
        return "term";
    if (s->state == SFINISH)
        return "finish";
    return s->want == WANTUP ? "wait" : "down";
}

static void status(int fd) {
    int i;
    for (i = 0; i < nsv; i++) {
        dprintf(fd, "%-*s %-6s", NAMEMAX / 2, sv[i].name, statename(&sv[i]));
        if (sv[i].pid)
            dprintf(fd, " pid %-6d up %lds", (int)sv[i].pid,
                    now() - sv[i].started);
        dprintf(fd, "\n");
    }
    if (!nsv)
        dprintf(fd, "no services in %s\n", svroot);
}

/* stop every service; the main loop exits once they are all dead and, as
 * pid 1, finishes with shutdownscript and reboot(cmd) */
static void shutdownall(int cmd) {
    int i;

    if (!shuttingdown)
        fprintf(stderr, "hsmd: shutting down\n");
    shuttingdown = 1;
    rebootcmd = cmd;
    for (i = 0; i < nsv; i++)
        sv[i].want = WANTDOWN;
}

static const char *rebootname(int cmd) {
    return cmd == (int)RB_AUTOBOOT      ? "reboot"
           : cmd == (int)RB_HALT_SYSTEM ? "halt"
                                        : "poweroff";
}

/* one client = one line in, reply out, close.  Blocking with short socket
 * timeouts: a control socket does not need an async client state machine. */
static void handleclient(void) {
    struct timeval tv = {2, 0};
    char buf[512], *cmd, *arg;
    Service *s;
    ssize_t n;
    int fd;

    if ((fd = accept(lsock, NULL, NULL)) < 0)
        return;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    fcntl(fd, F_SETFD, FD_CLOEXEC);

    if ((n = read(fd, buf, sizeof(buf) - 1)) <= 0) {
        close(fd);
        return;
    }
    buf[n] = '\0';
    cmd = strtok(buf, " \t\n");
    arg = strtok(NULL, " \t\n");

    if (!cmd || !strcmp(cmd, "status")) {
        status(fd);
    } else if (!strcmp(cmd, "rescan")) {
        scan();
        dprintf(fd, "ok\n");
    } else if (!strcmp(cmd, "poweroff") || !strcmp(cmd, "reboot") ||
               !strcmp(cmd, "halt")) {
        if (!pid1) {
            dprintf(fd, "err: hsmd is not init\n");
        } else {
            shutdownall(cmd[0] == 'r'   ? RB_AUTOBOOT
                        : cmd[0] == 'h' ? RB_HALT_SYSTEM
                                        : RB_POWER_OFF);
            dprintf(fd, "ok\n");
        }
    } else if (!strcmp(cmd, "up") || !strcmp(cmd, "down") ||
               !strcmp(cmd, "restart") || !strcmp(cmd, "check")) {
        if (!arg) {
            dprintf(fd, "err: %s needs a service name\n", cmd);
        } else if (!(s = findsv(arg))) {
            dprintf(fd, "err: no such service: %s\n", arg);
        } else if (!strcmp(cmd, "check")) {
            /* "ok" only when running; the client retries on anything else */
            dprintf(fd, "%s\n", s->state == SUP ? "ok" : statename(s));
        } else {
            if (!strcmp(cmd, "down")) {
                s->want = WANTDOWN;
            } else { /* up and restart both end wanting up */
                s->want = WANTUP;
                s->deadline = 0; /* explicit request skips the throttle wait */
                if (!strcmp(cmd, "restart"))
                    stop(s); /* dies, then tick() restarts it: want is up */
            }
            dprintf(fd, "ok\n");
        }
    } else {
        dprintf(fd, "err: unknown command: %s\n", cmd);
    }
    close(fd);
}

/* runsv's control fifo: sv(8) writes one letter per command, several at
 * once for compound ones ("tcu" is sv restart).  Same meaning as runit's,
 * except "once" ('o') just means up: hsmd always restarts. */
static void handlecontrol(Service *s) {
    char buf[64];
    ssize_t n, i;

    while ((n = read(s->ctlfd, buf, sizeof(buf))) > 0) {
        for (i = 0; i < n; i++) {
            switch (buf[i]) {
            case 'u':
            case 'o':
                s->want = WANTUP;
                if (s->state == SDOWN)
                    s->deadline = 0; /* skip the throttle, keep a kill timer */
                break;
            case 'd':
            case 'x': /* exit: runsv would quit; we stay, service down */
            case 'e':
                s->want = WANTDOWN;
                break;
            case 't':
                stop(s);
                break;
            case 'k':
                if (s->pid && s->state != SFINISH)
                    kill(-s->pid, SIGKILL);
                break;
            case 'p':
                if (s->pid && s->state == SUP)
                    kill(-s->pid, SIGSTOP);
                s->paused = 1;
                break;
            case 'c':
                if (s->pid && s->state == SUP)
                    kill(-s->pid, SIGCONT);
                s->paused = 0;
                break;
            case 'a':
            case 'h':
            case 'i':
            case 'q':
            case '1':
            case '2':
                if (s->pid && s->state == SUP)
                    kill(s->pid, buf[i] == 'a'   ? SIGALRM
                                 : buf[i] == 'h' ? SIGHUP
                                 : buf[i] == 'i' ? SIGINT
                                 : buf[i] == 'q' ? SIGQUIT
                                 : buf[i] == '1' ? SIGUSR1
                                                 : SIGUSR2);
                break;
            }
        }
    }
}

/* runit-init 0|6 made stopit executable (and rebootflag for a reboot),
 * then sent us SIGCONT: runit's stage 3 hand-off, now hsmd's */
static void handlestopit(void) {
    struct stat st;

    if (!pid1 || !executable(stopit))
        return;
    chmod(stopit, 0);
    if (stat(rebootflag, &st) == 0 && (st.st_mode & S_IXUSR)) {
        chmod(rebootflag, 0);
        shutdownall(RB_AUTOBOOT);
    } else {
        shutdownall(RB_POWER_OFF);
    }
}

static void handlesignals(void) {
    struct signalfd_siginfo si;

    while (read(sigfd, &si, sizeof(si)) == sizeof(si)) {
        switch ((int)si.ssi_signo) {
        case SIGCHLD:
            reap();
            break;
        case SIGHUP:
            scan();
            break;
        case SIGCONT:
            handlestopit();
            break;
        case SIGINT: /* ctrl-alt-del reaches init as SIGINT */
            shutdownall(RB_AUTOBOOT);
            break;
        case SIGTERM:
        case SIGUSR2: /* sysvinit's poweroff request */
            shutdownall(RB_POWER_OFF);
            break;
        case SIGUSR1: /* sysvinit's halt request */
            shutdownall(RB_HALT_SYSTEM);
            break;
        }
    }
}

static void opensignals(void) {
    sigset_t mask;

    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    if (pid1)
        sigaddset(&mask, SIGCONT); /* runit-init's shutdown request */
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    if ((sigfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC)) < 0)
        die("signalfd");
}

static void opensocket(void) {
    struct sockaddr_un sa;
    char dir[PATH_MAX], *slash;
    int fd;

    if (strlen(sockfile) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "hsmd: socket path too long: %s\n", sockfile);
        exit(1);
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, sockfile, strlen(sockfile) + 1);

    /* a connectable socket means another hsmd owns this path */
    if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
        die("socket");
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        fprintf(stderr, "hsmd: already running on %s\n", sockfile);
        exit(1);
    }
    close(fd);

    snprintf(dir, sizeof(dir), "%s", sockfile);
    if ((slash = strrchr(dir, '/')))
        *slash = '\0';
    mkpath(dir);
    unlink(sockfile); /* stale leftover from a crash */

    if ((lsock = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
        die("socket");
    fcntl(lsock, F_SETFD, FD_CLOEXEC);
    if (bind(lsock, (struct sockaddr *)&sa, sizeof(sa)) < 0)
        die("bind");
    if (listen(lsock, 8) < 0)
        die("listen");
}

/* run a boot/shutdown script to completion on the console; none is fine */
static void runscript(const char *path, const char *arg) {
    int status;
    pid_t pid;

    if (access(path, X_OK) < 0) {
        fprintf(stderr, "hsmd: no %s, skipping\n", path);
        return;
    }
    fprintf(stderr, "hsmd: running %s %s\n", path, arg ? arg : "");
    if ((pid = fork()) < 0) {
        fprintf(stderr, "hsmd: fork %s: %s\n", path, strerror(errno));
        return;
    }
    if (pid == 0) {
        unblocksignals();
        execl(path, path, arg, (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        fprintf(stderr, "hsmd: %s failed (status %d)\n", path,
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

int main(int argc, char *argv[]) {
    struct pollfd pfd[2 + 2 * MAXSV];
    int svof[2 + 2 * MAXSV]; /* pfd slot -> sv[] index */
    int i, nfds, nlog;

    if (argc == 2 && !strcmp(argv[1], "-v")) {
        printf("hsmd %s\n", HSM_VERSION);
        return 0;
    }
    pid1 = getpid() == 1; /* init gets the kernel command line as arguments */
    if (argc > 1 && !pid1) {
        fprintf(stderr, "usage: hsmd [-v]\n");
        return 1;
    }
    if (pid1 || getuid() == 0) {
        snprintf(svroot, sizeof(svroot), "%s", sys_svdir);
        snprintf(sockfile, sizeof(sockfile), "%s", sys_sockpath);
        snprintf(logroot, sizeof(logroot), "%s", sys_logdir);
    } else {
        homepath(svroot, sizeof(svroot), svdir);
        homepath(sockfile, sizeof(sockfile), sockpath);
    }
    opensignals();
    if (pid1) {
        setenv("PATH", "/usr/bin:/usr/sbin", 0); /* the kernel sets none */
        reboot(RB_DISABLE_CAD); /* ctrl-alt-del becomes SIGINT to us */
        runscript(bootscript, NULL);
    }
    mkpath(svroot);
    opensocket();

    /* orphans of double-forking services reparent to us, not to init,
     * so reap() can pick them up instead of leaving zombies around */
    prctl(PR_SET_CHILD_SUBREAPER, 1);

    fprintf(stderr, "hsmd: supervising %s\n", svroot);
    scan();

    pfd[0].fd = sigfd;
    pfd[0].events = POLLIN;
    pfd[1].fd = lsock;
    pfd[1].events = POLLIN;

    for (;;) {
        int timeout = tick();
        if (shuttingdown && alldead())
            break;
        /* the service pipes and control fifos come and go, so rebuild
         * their slots every round: log pipes first, then control fifos */
        for (i = 0, nfds = 2; i < nsv; i++)
            if (sv[i].outfd >= 0) {
                pfd[nfds].fd = sv[i].outfd;
                pfd[nfds].events = POLLIN;
                svof[nfds++] = i;
            }
        for (i = 0, nlog = nfds; i < nsv; i++)
            if (sv[i].ctlfd >= 0) {
                pfd[nfds].fd = sv[i].ctlfd;
                pfd[nfds].events = POLLIN;
                svof[nfds++] = i;
            }
        if (poll(pfd, (nfds_t)nfds, timeout) < 0) {
            if (errno == EINTR)
                continue;
            die("poll");
        }
        /* drain pipes and fifos first: handlesignals/handleclient may
         * rescan and reorder sv[], which would invalidate the svof mapping */
        for (i = 2; i < nlog; i++)
            if (pfd[i].revents & POLLIN)
                drainlog(&sv[svof[i]]);
        for (i = nlog; i < nfds; i++)
            if (pfd[i].revents & POLLIN)
                handlecontrol(&sv[svof[i]]);
        if (pfd[0].revents & POLLIN)
            handlesignals();
        if (pfd[1].revents & POLLIN)
            handleclient();
    }

    for (i = 0; i < nsv; i++)
        drainlog(&sv[i]); /* catch the services' last words */
    unlink(sockfile);
    if (!pid1) {
        fprintf(stderr, "hsmd: bye\n");
        return 0;
    }
    runscript(shutdownscript, rebootname(rebootcmd));
    fprintf(stderr, "hsmd: %s\n", rebootname(rebootcmd));
    sync();
    reboot(rebootcmd);
    die("reboot"); /* only fails without CAP_SYS_BOOT: rescue shell */
    return 1;
}
