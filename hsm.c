/* hsm - control client for hsmd.
 *
 * Joins its arguments into one command line, sends it over the unix socket
 * and prints the reply.  No arguments means "status".  Exits nonzero when
 * the daemon replies with an error or cannot be reached.  "check NAME"
 * keeps asking for up to checkwait seconds until the service runs, so a
 * run script can wait for a dependency like runit's "sv check" does.
 * Root talks to the system hsmd (sys_sockpath), everyone else to their own.
 */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "config.h"

static void homepath(char *dst, size_t len, const char *p) {
    const char *home = getenv("HOME");
    if (p[0] == '/')
        snprintf(dst, len, "%s", p);
    else
        snprintf(dst, len, "%s/%s", home ? home : ".", p);
}

/* one round trip: the NUL-terminated reply lands in buf; -1 = no daemon */
static ssize_t query(const char *path, const char *cmd, char *buf, size_t len) {
    struct sockaddr_un sa;
    ssize_t n, total = 0;
    int fd;

    if (strlen(path) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "hsm: socket path too long: %s\n", path);
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, strlen(path) + 1);
    if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
        connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        fprintf(stderr, "hsm: cannot reach hsmd at %s: %s\n", path,
                strerror(errno));
        return -1;
    }
    dprintf(fd, "%s\n", cmd);
    shutdown(fd, SHUT_WR);
    while (total < (ssize_t)len - 1 &&
           (n = read(fd, buf + total, len - 1 - total)) > 0)
        total += n;
    close(fd);
    buf[total] = '\0';
    return total;
}

int main(int argc, char *argv[]) {
    struct timespec pause = {0, 250 * 1000 * 1000};
    char path[PATH_MAX], cmd[512] = "status", buf[8192];
    int i, check;
    time_t deadline;
    size_t off;

    if (argc > 1 && !strcmp(argv[1], "-v")) {
        printf("hsm %s\n", HSM_VERSION);
        return 0;
    }
    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        fprintf(stderr, "usage: hsm [-v] [status | up NAME | down NAME | "
                        "restart NAME | check NAME | rescan | poweroff | "
                        "reboot | halt]\n");
        return 1;
    }
    if (argc > 1) {
        cmd[0] = '\0';
        for (i = 1, off = 0; i < argc && off < sizeof(cmd); i++)
            off += (size_t)snprintf(cmd + off, sizeof(cmd) - off, "%s%s",
                                    i > 1 ? " " : "", argv[i]);
    }
    if (getuid() == 0)
        snprintf(path, sizeof(path), "%s", sys_sockpath);
    else
        homepath(path, sizeof(path), sockpath);

    check = argc > 2 && !strcmp(argv[1], "check");
    deadline = time(NULL) + checkwait;
    for (;;) {
        if (query(path, cmd, buf, sizeof(buf)) < 0)
            return 1;
        if (!check || !strncmp(buf, "ok", 2) || !strncmp(buf, "err:", 4) ||
            time(NULL) >= deadline)
            break;
        nanosleep(&pause, NULL); /* not up yet: ask again */
    }
    fputs(buf, stdout);
    if (check)
        return strncmp(buf, "ok", 2) != 0;
    return strncmp(buf, "err:", 4) == 0;
}
