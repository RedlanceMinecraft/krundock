/*
 * guest-ctl.c - Tiny static AF_VSOCK control daemon for krundock (port 17441).
 *
 * Replaces sshd inside the immutable VM with <300 KiB RAM footprint.
 * Commands (single line ending with '\n'):
 *   PING           -> replies "PONG\n"
 *   STOP           -> replies "OK\n" and sends SIGUSR1 to PID 1 (graceful shutdown)
 *   RECLAIM        -> drops cold page cache + compacts memory, replies "OK\n"
 *   EXEC <command> -> runs /bin/sh -c <command>, streams stdout+stderr, closes
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/vm_sockets.h>

#define CTL_PORT 17441

static void write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        buf += n;
        len -= (size_t)n;
    }
}

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    write_all(fd, val, strlen(val));
    close(fd);
}

static void handle_client(int cfd) {
    char line[4096];
    size_t pos = 0;

    while (pos + 1 < sizeof(line)) {
        char ch;
        ssize_t n = read(cfd, &ch, 1);
        if (n <= 0) break;
        if (ch == '\n') break;
        if (ch == '\r') continue;
        line[pos++] = ch;
    }
    line[pos] = '\0';

    if (strcmp(line, "PING") == 0) {
        write_all(cfd, "PONG\n", 5);
        close(cfd);
        return;
    }

    if (strcmp(line, "STOP") == 0) {
        write_all(cfd, "OK\n", 3);
        close(cfd);
        kill(1, SIGUSR1);
        return;
    }

    if (strcmp(line, "RECLAIM") == 0) {
        write_sysfs("/proc/sys/vm/drop_caches", "1\n");
        write_sysfs("/proc/sys/vm/compact_memory", "1\n");
        write_all(cfd, "OK\n", 3);
        close(cfd);
        return;
    }

    if (strncmp(line, "EXEC ", 5) == 0) {
        const char *cmd = line + 5;
        pid_t pid = fork();
        if (pid == 0) {
            signal(SIGCHLD, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);
            dup2(cfd, STDOUT_FILENO);
            dup2(cfd, STDERR_FILENO);
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
            if (cfd > 2) close(cfd);
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        close(cfd);
        return;
    }

    write_all(cfd, "ERR unknown command\n", 20);
    close(cfd);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    int lfd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        perror("guest-ctl: socket(AF_VSOCK)");
        return 1;
    }

    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = VMADDR_CID_ANY;
    addr.svm_port = CTL_PORT;

    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("guest-ctl: bind");
        close(lfd);
        return 1;
    }

    if (listen(lfd, 64) < 0) {
        perror("guest-ctl: listen");
        close(lfd);
        return 1;
    }

    fprintf(stderr, "guest-ctl listening on vsock://any:%d\n", CTL_PORT);
    fflush(stderr);

    for (;;) {
        int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            perror("guest-ctl: accept");
            usleep(100000);
            continue;
        }
        handle_client(cfd);
    }
}
