/*
 * krundock.c - Minimal, high-performance immutable Docker VM runtime for macOS Apple Silicon.
 *
 * Replaces Docker Desktop and Lima with:
 *   - Direct Linux 7.x kernel boot via libkrun (krun_set_kernel, zero EFI/GRUB/systemd)
 *   - Read-only squashfs rootfs + separate sparse ext4 Docker data disk
 *   - virtio-balloon MODE_REPLACE + libkrun Stage-1 PTE scrub (true 1.0x phys_footprint)
 *   - virtio-fs DAX (64 MiB window) + orb-sockd (kqueue <-> io_uring) for 1.5M+ conn/min
 *   - gvproxy strictly for outbound VM internet/DNS (zero inbound port forwarding)
 *   - Built-in vsock:17441 control channel (ping / exec / reclaim / graceful stop; zero sshd)
 */
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- libkrun C ABI declarations ---- */
#define KRUN_LOG_LEVEL_INFO 3
#define KRUN_LOG_STYLE_AUTO 0
#define KRUN_LOG_OPTION_NO_ENV 1
#define KRUN_DISK_FORMAT_RAW 0
#define KRUN_SYNC_RELAXED 1
#define KRUN_KERNEL_FORMAT_RAW 0
#define KRUN_KERNEL_FORMAT_PE_GZ 2
#define KRUN_FREE_PAGE_REPORTING_MODE_REPLACE 1

#define NET_FLAG_VFKIT (1U << 0)
#define NET_FEATURE_CSUM (1U << 0)
#define NET_FEATURE_GUEST_CSUM (1U << 1)
#define NET_FEATURE_GUEST_TSO4 (1U << 7)
#define NET_FEATURE_GUEST_UFO (1U << 10)
#define NET_FEATURE_HOST_TSO4 (1U << 11)
#define NET_FEATURE_HOST_UFO (1U << 14)
#define COMPAT_NET_FEATURES \
    (NET_FEATURE_CSUM | NET_FEATURE_GUEST_CSUM | NET_FEATURE_GUEST_TSO4 | \
     NET_FEATURE_GUEST_UFO | NET_FEATURE_HOST_TSO4 | NET_FEATURE_HOST_UFO)

extern int32_t krun_init_log(int target_fd, uint32_t level, uint32_t style, uint32_t options);
extern int32_t krun_create_ctx(void);
extern int32_t krun_set_vm_config(uint32_t ctx_id, uint8_t num_vcpus, uint32_t ram_mib);
extern int32_t krun_set_kernel(uint32_t ctx_id, const char *kernel_path, uint32_t kernel_format,
                               const char *initramfs, const char *cmdline);
extern int32_t krun_add_disk2(uint32_t ctx_id, const char *block_id, const char *disk_path,
                              uint32_t disk_format, bool read_only);
extern int32_t krun_add_disk3(uint32_t ctx_id, const char *block_id, const char *disk_path,
                              uint32_t disk_format, bool read_only, bool direct_io,
                              uint32_t sync_mode);
extern int32_t krun_add_virtiofs3(uint32_t ctx_id, const char *c_tag, const char *c_path,
                                  uint64_t shm_size, bool read_only);
extern int32_t krun_add_vsock_port2(uint32_t ctx_id, uint32_t port, const char *c_filepath,
                                    bool listen);
extern int32_t krun_add_net_unixstream(uint32_t ctx_id, const char *c_path, int fd,
                                       uint8_t *const c_mac, uint32_t features, uint32_t flags);
extern int32_t krun_set_console_output(uint32_t ctx_id, const char *c_filepath);
extern int32_t krun_start_enter(uint32_t ctx_id);

#define MAX_PORTS 128
#define MAX_MOUNTS 32
#define VSOCK_MUX_PORT 17440
#define VSOCK_CTL_PORT 17441
#define DAX_SHM_SIZE (64ULL * 1024ULL * 1024ULL)

typedef struct {
    char host_path[PATH_MAX];
    char guest_path[PATH_MAX];
} mount_spec_t;

typedef struct {
    int cpus;
    int memory_mib;
    int disk_gib;
    int zram_pct;
    bool foreground;
    bool no_net;
    bool no_home;
    bool docker_symlink;
    char poller[32];
    char config_path[PATH_MAX];
    char image_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char run_dir[PATH_MAX];
    char gvproxy_bin[PATH_MAX];
    char sockd_bin[PATH_MAX];
    int ports[MAX_PORTS];
    int n_ports;
    mount_spec_t mounts[MAX_MOUNTS];
    int n_mounts;
} cfg_t;

static volatile sig_atomic_t g_stop_requested = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static uint64_t now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
    return 0;
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static bool get_exe_dir(char *out, size_t out_sz) {
    uint32_t sz = (uint32_t)out_sz;
    char raw[PATH_MAX];
    uint32_t rsz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &rsz) != 0) return false;
    char resolved[PATH_MAX];
    if (!realpath(raw, resolved)) {
        snprintf(resolved, sizeof(resolved), "%s", raw);
    }
    char *slash = strrchr(resolved, '/');
    if (!slash) return false;
    *slash = '\0';
    if (strlen(resolved) + 1 > (size_t)sz) return false;
    snprintf(out, out_sz, "%s", resolved);
    return true;
}

static bool find_binary(const char *explicit_path, const char *name, char *out, size_t out_sz) {
    if (explicit_path && explicit_path[0]) {
        if (access(explicit_path, X_OK) == 0) {
            snprintf(out, out_sz, "%s", explicit_path);
            return true;
        }
        return false;
    }

    char exe_dir[PATH_MAX];
    if (get_exe_dir(exe_dir, sizeof(exe_dir))) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", exe_dir, name);
        if (access(cand, X_OK) == 0) {
            snprintf(out, out_sz, "%s", cand);
            return true;
        }
        snprintf(cand, sizeof(cand), "%s/../libexec/%s", exe_dir, name);
        if (access(cand, X_OK) == 0) {
            snprintf(out, out_sz, "%s", cand);
            return true;
        }
    }

    const char *extra_dirs[] = {"/opt/homebrew/bin", "/usr/local/bin", NULL};
    for (int i = 0; extra_dirs[i]; i++) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", extra_dirs[i], name);
        if (access(cand, X_OK) == 0) {
            snprintf(out, out_sz, "%s", cand);
            return true;
        }
    }

    const char *path_env = getenv("PATH");
    if (path_env) {
        char copy[4096];
        snprintf(copy, sizeof(copy), "%s", path_env);
        char *save = NULL;
        for (char *dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
            char cand[PATH_MAX];
            snprintf(cand, sizeof(cand), "%s/%s", dir, name);
            if (access(cand, X_OK) == 0) {
                snprintf(out, out_sz, "%s", cand);
                return true;
            }
        }
    }
    return false;
}

static bool add_port(cfg_t *c, int port) {
    if (port <= 0 || port > 65535) return false;
    for (int i = 0; i < c->n_ports; i++) {
        if (c->ports[i] == port) return true;
    }
    if (c->n_ports >= MAX_PORTS) return false;
    c->ports[c->n_ports++] = port;
    return true;
}

static bool add_mount_spec(cfg_t *c, const char *spec) {
    if (c->n_mounts >= MAX_MOUNTS) return false;
    const char *colon = strchr(spec, ':');
    if (!colon || colon == spec || !colon[1]) return false;
    size_t hlen = (size_t)(colon - spec);
    if (hlen >= PATH_MAX) return false;
    char hp[PATH_MAX], gp[PATH_MAX];
    memcpy(hp, spec, hlen);
    hp[hlen] = '\0';
    snprintf(gp, sizeof(gp), "%s", colon + 1);
    for (int i = 0; i < c->n_mounts; i++) {
        if (strcmp(c->mounts[i].guest_path, gp) == 0) return true;
    }
    snprintf(c->mounts[c->n_mounts].host_path, PATH_MAX, "%s", hp);
    snprintf(c->mounts[c->n_mounts].guest_path, PATH_MAX, "%s", gp);
    c->n_mounts++;
    return true;
}

static char *trim_ws(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    return s;
}

static bool parse_bool_val(const char *v) {
    return strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "yes") == 0 || strcmp(v, "on") == 0;
}

static void load_config_file(cfg_t *c, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char *s = trim_ws(line);
        if (!s[0] || s[0] == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);
        if (strcmp(k, "cpus") == 0) c->cpus = atoi(v);
        else if (strcmp(k, "memory") == 0) c->memory_mib = atoi(v);
        else if (strcmp(k, "disk_size") == 0) c->disk_gib = atoi(v);
        else if (strcmp(k, "zram") == 0) c->zram_pct = atoi(v);
        else if (strcmp(k, "poller") == 0) snprintf(c->poller, sizeof(c->poller), "%s", v);
        else if (strcmp(k, "image_dir") == 0) snprintf(c->image_dir, sizeof(c->image_dir), "%s", v);
        else if (strcmp(k, "state_dir") == 0) snprintf(c->state_dir, sizeof(c->state_dir), "%s", v);
        else if (strcmp(k, "run_dir") == 0) snprintf(c->run_dir, sizeof(c->run_dir), "%s", v);
        else if (strcmp(k, "gvproxy") == 0) snprintf(c->gvproxy_bin, sizeof(c->gvproxy_bin), "%s", v);
        else if (strcmp(k, "orb_sockd") == 0) snprintf(c->sockd_bin, sizeof(c->sockd_bin), "%s", v);
        else if (strcmp(k, "no_net") == 0) c->no_net = parse_bool_val(v);
        else if (strcmp(k, "no_home") == 0) c->no_home = parse_bool_val(v);
        else if (strcmp(k, "docker_symlink") == 0) c->docker_symlink = parse_bool_val(v);
        else if (strcmp(k, "publish") == 0) add_port(c, atoi(v));
        else if (strcmp(k, "mount") == 0) add_mount_spec(c, v);
    }
    fclose(f);
}

static void ensure_default_config(const cfg_t *c) {
    if (!c->config_path[0] || file_exists(c->config_path)) return;
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", c->config_path);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(parent, 0755);
    }
    FILE *f = fopen(c->config_path, "w");
    if (!f) return;
    fprintf(f,
            "# krundock configuration (read automatically by `brew services start krundock`)\n"
            "# After editing, run: brew services restart krundock\n"
            "cpus=4\n"
            "memory=4096\n"
            "disk_size=32\n"
            "zram=50\n"
            "poller=io_uring\n"
            "# Auto-mount $HOME into the VM at the same path (set true to disable)\n"
            "no_home=false\n"
            "# Symlink ~/.docker/run/docker.sock -> krundock docker.sock\n"
            "docker_symlink=false\n"
            "# Extra host directory mounts (repeatable):\n"
            "# mount=/var/lib/pelican:/var/lib/pelican\n"
            "# Publish TCP ports from VM to host via zero-copy dax:// (repeatable):\n"
            "# publish=25566\n"
            "# publish=8443\n");
    fclose(f);
}

static void init_defaults(cfg_t *c) {
    memset(c, 0, sizeof(*c));
    c->cpus = 4;
    c->memory_mib = 4096;
    c->disk_gib = 32;
    c->zram_pct = 50;
    snprintf(c->poller, sizeof(c->poller), "io_uring");

    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(c->state_dir, sizeof(c->state_dir), "%s/.krundock", home);
    snprintf(c->config_path, sizeof(c->config_path), "%s/config", c->state_dir);
    snprintf(c->run_dir, sizeof(c->run_dir), "/tmp/krundock-%u", (unsigned)getuid());

    char exe_dir[PATH_MAX];
    if (get_exe_dir(exe_dir, sizeof(exe_dir))) {
        char share[PATH_MAX];
        snprintf(share, sizeof(share), "%s/../share/krundock", exe_dir);
        if (file_exists(share)) {
            snprintf(c->image_dir, sizeof(c->image_dir), "%s", share);
        }
    }
    if (!c->image_dir[0]) {
        snprintf(c->image_dir, sizeof(c->image_dir), "%s/images", c->state_dir);
    }
}

static int write_pidfile(const char *path, pid_t pid) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    ssize_t w = write(fd, buf, (size_t)n);
    close(fd);
    return (w == n) ? 0 : -1;
}

static pid_t read_pidfile(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    long pid = strtol(buf, NULL, 10);
    return (pid > 1) ? (pid_t)pid : -1;
}

static bool pid_alive(pid_t pid) {
    return pid > 1 && kill(pid, 0) == 0;
}

static int ctl_request(const char *ctl_sock, const char *req, char *resp, size_t resp_sz,
                       int timeout_ms, bool stream_stdout) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(ctl_sock) >= sizeof(un.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", ctl_sock);

    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        close(fd);
        return -1;
    }

    size_t rlen = strlen(req);
    size_t sent = 0;
    while (sent < rlen) {
        ssize_t n = write(fd, req + sent, rlen - sent);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        sent += (size_t)n;
    }

    size_t total = 0;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (stream_stdout) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(STDOUT_FILENO, buf + off, (size_t)(n - off));
                if (w <= 0) break;
                off += w;
            }
        }
        if (resp && resp_sz > 1) {
            size_t avail = resp_sz - 1 - total;
            size_t copy = ((size_t)n < avail) ? (size_t)n : avail;
            if (copy > 0) {
                memcpy(resp + total, buf, copy);
                total += copy;
            }
        }
    }
    if (resp && resp_sz > 0) resp[total] = '\0';
    close(fd);
    return (int)total;
}

static bool ensure_sparse_disk(const char *path, int gib) {
    if (file_exists(path)) return true;
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        perror("krundock: create docker-data.raw");
        return false;
    }
    off_t sz = (off_t)gib * 1024LL * 1024LL * 1024LL;
    if (ftruncate(fd, sz) < 0) {
        perror("krundock: ftruncate docker-data.raw");
        close(fd);
        unlink(path);
        return false;
    }
    close(fd);
    return true;
}

static int run_vm_process(const cfg_t *c, const char *kernel_path, const char *initrd_path,
                          const char *rootfs_path, const char *data_path,
                          const char *dax_dir, const char *vsock_mux, const char *vsock_ctl,
                          const char *gv_vfkit, const char *console_log, const char *krun_log) {
    int log_fd = open(krun_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log_fd < 0) {
        perror("krundock-vm: open krun.log");
        return 1;
    }

    if (krun_init_log(log_fd, KRUN_LOG_LEVEL_INFO, KRUN_LOG_STYLE_AUTO, KRUN_LOG_OPTION_NO_ENV) < 0) {
        fprintf(stderr, "krundock-vm: krun_init_log failed\n");
        return 1;
    }

    int32_t ctx_i = krun_create_ctx();
    if (ctx_i < 0) {
        fprintf(stderr, "krundock-vm: krun_create_ctx failed (%d)\n", ctx_i);
        return 1;
    }
    uint32_t ctx = (uint32_t)ctx_i;

    if (krun_set_vm_config(ctx, (uint8_t)c->cpus, (uint32_t)c->memory_mib) < 0) {
        fprintf(stderr, "krundock-vm: krun_set_vm_config failed\n");
        return 1;
    }

    /* Enable MODE_REPLACE balloon reclaim + Stage-1 PTE scrub (requires Redlance libkrun) */
    typedef int32_t (*set_fpr_fn)(uint32_t, uint32_t);
    set_fpr_fn set_fpr = (set_fpr_fn)dlsym(RTLD_DEFAULT, "krun_set_balloon_free_page_reporting_mode");
    if (set_fpr) {
        if (set_fpr(ctx, KRUN_FREE_PAGE_REPORTING_MODE_REPLACE) < 0) {
            fprintf(stderr, "krundock-vm: WARNING: failed to set MODE_REPLACE free page reporting\n");
        }
    } else {
        fprintf(stderr,
                "krundock-vm: WARNING: loaded libkrun lacks MODE_REPLACE / PTE scrub — RAM footprint will be higher!\n");
    }

    /* Build kernel cmdline */
    char cmdline[4096];
    int pos = snprintf(cmdline, sizeof(cmdline),
                       "console=hvc0 quiet krundock.zram=%d krundock.poller=%s",
                       c->zram_pct, c->poller);

    if (c->n_ports > 0) {
        pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, " krundock.ports=");
        for (int i = 0; i < c->n_ports; i++) {
            pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, "%s%d",
                            (i > 0) ? "," : "", c->ports[i]);
        }
    }

    if (c->n_mounts > 0) {
        pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, " krundock.mounts=");
        for (int i = 0; i < c->n_mounts; i++) {
            pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, "%sm%d:%s",
                            (i > 0) ? "," : "", i, c->mounts[i].guest_path);
        }
    }

    uint32_t kfmt = KRUN_KERNEL_FORMAT_RAW;
    size_t klen = strlen(kernel_path);
    if (klen > 3 && strcmp(kernel_path + klen - 3, ".gz") == 0) {
        kfmt = KRUN_KERNEL_FORMAT_PE_GZ;
    }
    if (krun_set_kernel(ctx, kernel_path, kfmt, initrd_path, cmdline) < 0) {
        fprintf(stderr, "krundock-vm: krun_set_kernel failed\n");
        return 1;
    }

    if (krun_add_disk2(ctx, "rootfs", rootfs_path, KRUN_DISK_FORMAT_RAW, true) < 0) {
        fprintf(stderr, "krundock-vm: krun_add_disk2(rootfs) failed\n");
        return 1;
    }

    if (krun_add_disk3(ctx, "data", data_path, KRUN_DISK_FORMAT_RAW, false, false,
                       KRUN_SYNC_RELAXED) < 0) {
        fprintf(stderr, "krundock-vm: krun_add_disk3(data) failed\n");
        return 1;
    }

    /* virtio-fs DAX window (64 MiB) for zero-copy cross-VM orb-sockd */
    if (krun_add_virtiofs3(ctx, "orb-dax", dax_dir, DAX_SHM_SIZE, false) < 0) {
        fprintf(stderr, "krundock-vm: krun_add_virtiofs3(orb-dax, 64M) failed\n");
        return 1;
    }

    for (int i = 0; i < c->n_mounts; i++) {
        char tag[16];
        snprintf(tag, sizeof(tag), "m%d", i);
        if (krun_add_virtiofs3(ctx, tag, c->mounts[i].host_path, 0, false) < 0) {
            fprintf(stderr, "krundock-vm: krun_add_virtiofs3(%s -> %s) failed\n",
                    tag, c->mounts[i].host_path);
            return 1;
        }
    }

    /* vsock ports: 17440 = orb-sockd DAX doorbell, 17441 = guest-ctl */
    if (krun_add_vsock_port2(ctx, VSOCK_MUX_PORT, vsock_mux, true) < 0) {
        fprintf(stderr, "krundock-vm: krun_add_vsock_port2(%d) failed\n", VSOCK_MUX_PORT);
        return 1;
    }
    if (krun_add_vsock_port2(ctx, VSOCK_CTL_PORT, vsock_ctl, true) < 0) {
        fprintf(stderr, "krundock-vm: krun_add_vsock_port2(%d) failed\n", VSOCK_CTL_PORT);
        return 1;
    }

    if (!c->no_net) {
        uint8_t mac[6] = {0x5a, 0x94, 0xef, 0xe4, 0x0c, 0xee};
        if (krun_add_net_unixstream(ctx, gv_vfkit, -1, mac, COMPAT_NET_FEATURES, 0) < 0) {
            fprintf(stderr, "krundock-vm: krun_add_net_unixstream failed\n");
            return 1;
        }
    }

    if (krun_set_console_output(ctx, console_log) < 0) {
        fprintf(stderr, "krundock-vm: krun_set_console_output failed\n");
        return 1;
    }

    if (krun_start_enter(ctx) < 0) {
        fprintf(stderr, "krundock-vm: krun_start_enter failed\n");
        return 1;
    }
    return 0;
}

static pid_t spawn_gvproxy(const char *gvproxy_bin, const char *gv_ctl,
                           const char *gv_vfkit, const char *gv_log) {
    unlink(gv_ctl);
    unlink(gv_vfkit);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        char ctl_uri[PATH_MAX + 16];
        char qemu_uri[PATH_MAX + 16];
        snprintf(ctl_uri, sizeof(ctl_uri), "unix://%s", gv_ctl);
        snprintf(qemu_uri, sizeof(qemu_uri), "unix://%s", gv_vfkit);
        execl(gvproxy_bin, "gvproxy",
              "-listen", ctl_uri,
              "-listen-qemu", qemu_uri,
              "-ssh-port", "-1",
              "-log-file", gv_log,
              (char *)NULL);
        _exit(127);
    }
    return pid;
}

static pid_t spawn_host_sockd(const cfg_t *c, const char *sockd_bin,
                              const char *dax_shm, const char *vsock_mux,
                              const char *docker_sock, const char *sockd_log) {
    unlink(docker_sock);
    pid_t pid = fork();
    if (pid == 0) {
        int lfd = open(sockd_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lfd >= 0) {
            dup2(lfd, STDOUT_FILENO);
            dup2(lfd, STDERR_FILENO);
            if (lfd > 2) close(lfd);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }

        char *argv[16 + MAX_PORTS * 2];
        int argc = 0;
        char connect_uri[PATH_MAX * 2 + 32];
        char docker_route[PATH_MAX + 32];
        static char port_routes[MAX_PORTS][64];

        snprintf(connect_uri, sizeof(connect_uri), "dax://%s@unix://%s", dax_shm, vsock_mux);
        snprintf(docker_route, sizeof(docker_route), "unix://%s->mux://docker", docker_sock);

        argv[argc++] = (char *)sockd_bin;
        argv[argc++] = "-C";
        argv[argc++] = connect_uri;
        argv[argc++] = "-r";
        argv[argc++] = docker_route;

        for (int i = 0; i < c->n_ports; i++) {
            snprintf(port_routes[i], sizeof(port_routes[i]),
                     "tcp://0.0.0.0:%d->mux://p%d", c->ports[i], c->ports[i]);
            argv[argc++] = "-r";
            argv[argc++] = port_routes[i];
        }
        argv[argc] = NULL;

        execv(sockd_bin, argv);
        _exit(127);
    }
    return pid;
}

static bool resolve_kernel_path(const cfg_t *c, char *out, size_t out_sz) {
    char cand[PATH_MAX];
    snprintf(cand, sizeof(cand), "%s/Image", c->image_dir);
    if (file_exists(cand)) {
        snprintf(out, out_sz, "%s", cand);
        return true;
    }
    snprintf(cand, sizeof(cand), "%s/Image.gz", c->image_dir);
    if (file_exists(cand)) {
        snprintf(out, out_sz, "%s", cand);
        return true;
    }
    snprintf(cand, sizeof(cand), "%s/Image.zst", c->image_dir);
    if (file_exists(cand)) {
        char cached[PATH_MAX], stamp_path[PATH_MAX];
        snprintf(cached, sizeof(cached), "%s/Image", c->state_dir);
        snprintf(stamp_path, sizeof(stamp_path), "%s/Image.stamp", c->state_dir);
        struct stat st_zst, st_raw;
        char want_stamp[PATH_MAX + 64] = {0};
        char have_stamp[PATH_MAX + 64] = {0};
        bool need_unpack = true;
        if (stat(cand, &st_zst) == 0) {
            snprintf(want_stamp, sizeof(want_stamp), "%s %lld %ld\n",
                     cand, (long long)st_zst.st_size, (long)st_zst.st_mtime);
            FILE *sf = fopen(stamp_path, "r");
            if (sf) {
                if (fgets(have_stamp, sizeof(have_stamp), sf) &&
                    strcmp(have_stamp, want_stamp) == 0 &&
                    stat(cached, &st_raw) == 0 && st_raw.st_size > 0) {
                    need_unpack = false;
                }
                fclose(sf);
            }
        }
        if (need_unpack) {
            char zstd_bin[PATH_MAX];
            if (!find_binary(NULL, "zstd", zstd_bin, sizeof(zstd_bin))) {
                fprintf(stderr, "krundock: found Image.zst but 'zstd' is not installed\n");
                return false;
            }
            pid_t p = fork();
            if (p == 0) {
                execl(zstd_bin, "zstd", "-d", "-q", "-f", "-o", cached, cand, (char *)NULL);
                _exit(127);
            }
            int st = 0;
            if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                fprintf(stderr, "krundock: failed to decompress %s\n", cand);
                return false;
            }
            FILE *sf = fopen(stamp_path, "w");
            if (sf) {
                fputs(want_stamp, sf);
                fclose(sf);
            }
        }
        snprintf(out, out_sz, "%s", cached);
        return true;
    }
    return false;
}

static int run_supervisor(const cfg_t *c, int notify_fd) {
    uint64_t t0 = now_ms();

    char kernel_path[PATH_MAX], initrd_path[PATH_MAX], rootfs_path[PATH_MAX];
    char data_path[PATH_MAX], dax_dir[PATH_MAX], dax_shm[PATH_MAX];
    char vsock_mux[PATH_MAX], vsock_ctl[PATH_MAX], gv_ctl[PATH_MAX], gv_vfkit[PATH_MAX];
    char docker_sock[PATH_MAX], docker_link[PATH_MAX];
    char console_log[PATH_MAX], krun_log[PATH_MAX], gv_log[PATH_MAX], sockd_log[PATH_MAX];
    char sup_pidf[PATH_MAX], vm_pidf[PATH_MAX], sockd_pidf[PATH_MAX], gv_pidf[PATH_MAX];

    if (!resolve_kernel_path(c, kernel_path, sizeof(kernel_path))) {
        if (notify_fd >= 0) {
            const char *err = "ERR failed to locate/decompress kernel Image\n";
            ssize_t _w = write(notify_fd, err, strlen(err));
            (void)_w;
            close(notify_fd);
        }
        return 1;
    }
    snprintf(initrd_path, sizeof(initrd_path), "%s/initramfs.cpio.zst", c->image_dir);
    snprintf(rootfs_path, sizeof(rootfs_path), "%s/rootfs.squashfs", c->image_dir);
    snprintf(data_path, sizeof(data_path), "%s/docker-data.raw", c->state_dir);
    snprintf(dax_dir, sizeof(dax_dir), "%s/dax", c->state_dir);
    snprintf(dax_shm, sizeof(dax_shm), "%s/dax/mux.shm", c->state_dir);
    snprintf(vsock_mux, sizeof(vsock_mux), "%s/vsock-17440.sock", c->run_dir);
    snprintf(vsock_ctl, sizeof(vsock_ctl), "%s/ctl.sock", c->run_dir);
    snprintf(gv_ctl, sizeof(gv_ctl), "%s/gv-ctl.sock", c->run_dir);
    snprintf(gv_vfkit, sizeof(gv_vfkit), "%s/gv-vfkit.sock", c->run_dir);
    snprintf(docker_sock, sizeof(docker_sock), "%s/docker.sock", c->run_dir);
    snprintf(docker_link, sizeof(docker_link), "%s/docker.sock", c->state_dir);
    snprintf(console_log, sizeof(console_log), "%s/console.log", c->state_dir);
    snprintf(krun_log, sizeof(krun_log), "%s/krun.log", c->state_dir);
    snprintf(gv_log, sizeof(gv_log), "%s/gvproxy.log", c->state_dir);
    snprintf(sockd_log, sizeof(sockd_log), "%s/orb-sockd.log", c->state_dir);
    snprintf(sup_pidf, sizeof(sup_pidf), "%s/supervisor.pid", c->state_dir);
    snprintf(vm_pidf, sizeof(vm_pidf), "%s/vm.pid", c->state_dir);
    snprintf(sockd_pidf, sizeof(sockd_pidf), "%s/orb-sockd.pid", c->state_dir);
    snprintf(gv_pidf, sizeof(gv_pidf), "%s/gvproxy.pid", c->state_dir);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    write_pidfile(sup_pidf, getpid());

    /* Clean stale runtime sockets, old DAX file, and previous console log */
    unlink(vsock_mux);
    unlink(vsock_ctl);
    unlink(docker_sock);
    unlink(dax_shm);
    unlink(console_log);

    pid_t gv_pid = -1;
    if (!c->no_net) {
        gv_pid = spawn_gvproxy(c->gvproxy_bin, gv_ctl, gv_vfkit, gv_log);
        if (gv_pid < 0) {
            if (notify_fd >= 0) {
                const char *err = "ERR failed to spawn gvproxy\n";
                ssize_t _w = write(notify_fd, err, strlen(err));
                (void)_w;
                close(notify_fd);
            }
            return 1;
        }
        write_pidfile(gv_pidf, gv_pid);
        for (int i = 0; i < 60; i++) {
            if (file_exists(gv_vfkit)) break;
            usleep(50000);
        }
        if (!file_exists(gv_vfkit)) {
            if (notify_fd >= 0) {
                const char *err = "ERR gvproxy did not create vfkit socket\n";
                ssize_t _w = write(notify_fd, err, strlen(err));
                (void)_w;
                close(notify_fd);
            }
            kill(gv_pid, SIGTERM);
            return 1;
        }
    }

    /* Fork VM child BEFORE initializing Hypervisor.framework */
    pid_t vm_pid = fork();
    if (vm_pid == 0) {
        int rc = run_vm_process(c, kernel_path, initrd_path, rootfs_path, data_path,
                                dax_dir, vsock_mux, vsock_ctl, gv_vfkit, console_log, krun_log);
        _exit(rc);
    }
    if (vm_pid < 0) {
        if (gv_pid > 0) kill(gv_pid, SIGTERM);
        return 1;
    }
    write_pidfile(vm_pidf, vm_pid);

    /* Wait for guest-ctl PONG (guest orb-sockd creates mux.shm on host connect) */
    bool ready = false;
    for (int i = 0; i < 600; i++) {
        if (waitpid(vm_pid, NULL, WNOHANG) == vm_pid) {
            vm_pid = -1;
            break;
        }
        char resp[64] = {0};
        if (file_exists(vsock_ctl) &&
            ctl_request(vsock_ctl, "PING\n", resp, sizeof(resp), 500, false) > 0 &&
            strncmp(resp, "PONG", 4) == 0) {
            ready = true;
            break;
        }
        usleep(50000);
    }

    if (!ready) {
        if (notify_fd >= 0) {
            const char *err = "ERR VM failed to become ready (check console.log & krun.log)\n";
            ssize_t _w = write(notify_fd, err, strlen(err));
            (void)_w;
            close(notify_fd);
        }
        if (vm_pid > 0) kill(vm_pid, SIGTERM);
        if (gv_pid > 0) kill(gv_pid, SIGTERM);
        return 1;
    }

    /* Launch host orb-sockd over dax:// and wait until BOTH docker.sock AND dax/mux.shm are live */
    pid_t sockd_pid = spawn_host_sockd(c, c->sockd_bin, dax_shm, vsock_mux, docker_sock, sockd_log);
    if (sockd_pid > 0) {
        write_pidfile(sockd_pidf, sockd_pid);
    }
    for (int i = 0; i < 200; i++) {
        if (file_exists(docker_sock) && file_exists(dax_shm)) break;
        usleep(50000);
    }

    unlink(docker_link);
    if (symlink(docker_sock, docker_link) != 0) {
        /* non-fatal */
    }
    if (c->docker_symlink) {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char ddir[PATH_MAX], dlink[PATH_MAX];
            snprintf(ddir, sizeof(ddir), "%s/.docker/run", home);
            snprintf(dlink, sizeof(dlink), "%s/docker.sock", ddir);
            if (mkdir_p(ddir, 0755) == 0) {
                unlink(dlink);
                if (symlink(docker_sock, dlink) != 0) {
                    /* non-fatal */
                }
            }
        }
    }

    uint64_t boot_ms = now_ms() - t0;
    if (notify_fd >= 0) {
        char msg[PATH_MAX + 128];
        int n = snprintf(msg, sizeof(msg), "OK %llu %s\n",
                         (unsigned long long)boot_ms, docker_sock);
        ssize_t _w = write(notify_fd, msg, (size_t)n);
        (void)_w;
        close(notify_fd);
    } else {
        fprintf(stderr, "krundock ready in %llu ms\nDOCKER_HOST=unix://%s\n",
                (unsigned long long)boot_ms, docker_sock);
        fflush(stderr);
    }

    /* Supervision loop */
    while (!g_stop_requested) {
        int status = 0;
        pid_t dead = waitpid(-1, &status, WNOHANG);
        if (dead > 0) {
            if (dead == vm_pid) {
                vm_pid = -1;
                break;
            }
            if (dead == sockd_pid && !g_stop_requested && vm_pid > 0) {
                usleep(200000);
                sockd_pid = spawn_host_sockd(c, c->sockd_bin, dax_shm, vsock_mux,
                                             docker_sock, sockd_log);
                if (sockd_pid > 0) write_pidfile(sockd_pidf, sockd_pid);
            }
            if (dead == gv_pid) {
                gv_pid = -1;
            }
        }
        usleep(100000);
    }

    /* Graceful shutdown sequence */
    if (vm_pid > 0 && pid_alive(vm_pid)) {
        char resp[32] = {0};
        ctl_request(vsock_ctl, "STOP\n", resp, sizeof(resp), 1000, false);
        for (int i = 0; i < 250; i++) {
            if (waitpid(vm_pid, NULL, WNOHANG) == vm_pid) {
                vm_pid = -1;
                break;
            }
            usleep(100000);
        }
        if (vm_pid > 0) {
            kill(vm_pid, SIGKILL);
            waitpid(vm_pid, NULL, 0);
        }
    }

    if (sockd_pid > 0 && pid_alive(sockd_pid)) {
        kill(sockd_pid, SIGTERM);
        waitpid(sockd_pid, NULL, 0);
    }
    if (gv_pid > 0 && pid_alive(gv_pid)) {
        kill(gv_pid, SIGTERM);
        waitpid(gv_pid, NULL, 0);
    }

    unlink(docker_sock);
    unlink(docker_link);
    unlink(vsock_mux);
    unlink(vsock_ctl);
    unlink(gv_ctl);
    unlink(gv_vfkit);
    unlink(sup_pidf);
    unlink(vm_pidf);
    unlink(sockd_pidf);
    unlink(gv_pidf);
    return 0;
}

static int cmd_start(cfg_t *c) {
    char sup_pidf[PATH_MAX];
    snprintf(sup_pidf, sizeof(sup_pidf), "%s/supervisor.pid", c->state_dir);
    pid_t existing = read_pidfile(sup_pidf);
    if (pid_alive(existing)) {
        fprintf(stderr, "krundock is already running (supervisor pid=%d)\n", (int)existing);
        return 1;
    }

    char k_raw[PATH_MAX], k_gz[PATH_MAX], k_zst[PATH_MAX], initrd_path[PATH_MAX], rootfs_path[PATH_MAX];
    char data_path[PATH_MAX], dax_dir[PATH_MAX];
    snprintf(k_raw, sizeof(k_raw), "%s/Image", c->image_dir);
    snprintf(k_gz, sizeof(k_gz), "%s/Image.gz", c->image_dir);
    snprintf(k_zst, sizeof(k_zst), "%s/Image.zst", c->image_dir);
    snprintf(initrd_path, sizeof(initrd_path), "%s/initramfs.cpio.zst", c->image_dir);
    snprintf(rootfs_path, sizeof(rootfs_path), "%s/rootfs.squashfs", c->image_dir);
    snprintf(data_path, sizeof(data_path), "%s/docker-data.raw", c->state_dir);
    snprintf(dax_dir, sizeof(dax_dir), "%s/dax", c->state_dir);

    if ((!file_exists(k_raw) && !file_exists(k_gz) && !file_exists(k_zst)) ||
        !file_exists(initrd_path) || !file_exists(rootfs_path)) {
        fprintf(stderr,
                "krundock: missing VM image files in %s\n"
                "  expected: Image|Image.gz|Image.zst, initramfs.cpio.zst, rootfs.squashfs\n",
                c->image_dir);
        return 1;
    }

    char found_sockd[PATH_MAX];
    if (!find_binary(c->sockd_bin, "orb-sockd", found_sockd, sizeof(found_sockd))) {
        fprintf(stderr, "krundock: orb-sockd binary not found (pass --orb-sockd or install fastsock)\n");
        return 1;
    }
    snprintf(c->sockd_bin, sizeof(c->sockd_bin), "%s", found_sockd);

    if (!c->no_net) {
        char found_gv[PATH_MAX];
        if (!find_binary(c->gvproxy_bin, "gvproxy", found_gv, sizeof(found_gv))) {
            fprintf(stderr, "krundock: gvproxy binary not found (pass --gvproxy or --no-net)\n");
            return 1;
        }
        snprintf(c->gvproxy_bin, sizeof(c->gvproxy_bin), "%s", found_gv);
    }

    if (mkdir_p(c->state_dir, 0755) < 0 || mkdir_p(dax_dir, 0755) < 0 ||
        mkdir_p(c->run_dir, 0700) < 0) {
        perror("krundock: mkdir");
        return 1;
    }
    ensure_default_config(c);
    if (!c->no_home) {
        const char *home = getenv("HOME");
        if (home && home[0] == '/' && file_exists(home)) {
            char spec[PATH_MAX * 2 + 2];
            snprintf(spec, sizeof(spec), "%s:%s", home, home);
            add_mount_spec(c, spec);
        }
    }
    if (!ensure_sparse_disk(data_path, c->disk_gib)) return 1;

    if (c->foreground) {
        return run_supervisor(c, -1);
    }

    int pfd[2];
    if (pipe(pfd) < 0) {
        perror("krundock: pipe");
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("krundock: fork");
        return 1;
    }
    if (pid == 0) {
        close(pfd[0]);
        setsid();
        char sup_log[PATH_MAX];
        snprintf(sup_log, sizeof(sup_log), "%s/supervisor.log", c->state_dir);
        int lfd = open(sup_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        if (lfd >= 0) {
            dup2(lfd, STDOUT_FILENO);
            dup2(lfd, STDERR_FILENO);
            if (lfd > 2) close(lfd);
        }
        _exit(run_supervisor(c, pfd[1]));
    }

    close(pfd[1]);
    char msg[PATH_MAX + 128];
    ssize_t n = read(pfd[0], msg, sizeof(msg) - 1);
    close(pfd[0]);

    if (n <= 0) {
        fprintf(stderr, "krundock: supervisor exited before signaling readiness\n");
        return 1;
    }
    msg[n] = '\0';
    if (strncmp(msg, "OK ", 3) == 0) {
        unsigned long long ms = 0;
        char sock[PATH_MAX] = {0};
        if (sscanf(msg + 3, "%llu %1023s", &ms, sock) == 2) {
            printf("krundock started in %llu ms (cpus=%d, memory=%d MiB, zram=%d%%, poller=%s)\n",
                   ms, c->cpus, c->memory_mib, c->zram_pct, c->poller);
            printf("export DOCKER_HOST=unix://%s\n", sock);
            return 0;
        }
    }
    fprintf(stderr, "krundock: %s", msg);
    return 1;
}

static int cmd_stop(const cfg_t *c) {
    char sup_pidf[PATH_MAX];
    snprintf(sup_pidf, sizeof(sup_pidf), "%s/supervisor.pid", c->state_dir);
    pid_t sup = read_pidfile(sup_pidf);
    if (!pid_alive(sup)) {
        printf("krundock is not running\n");
        return 0;
    }
    kill(sup, SIGTERM);
    for (int i = 0; i < 300; i++) {
        if (!pid_alive(sup)) {
            printf("krundock stopped cleanly\n");
            return 0;
        }
        usleep(100000);
    }
    fprintf(stderr, "krundock: supervisor pid=%d did not exit in 30s\n", (int)sup);
    return 1;
}

static int cmd_status(const cfg_t *c) {
    char sup_pidf[PATH_MAX], vm_pidf[PATH_MAX], sockd_pidf[PATH_MAX], vsock_ctl[PATH_MAX];
    char docker_sock[PATH_MAX];
    snprintf(sup_pidf, sizeof(sup_pidf), "%s/supervisor.pid", c->state_dir);
    snprintf(vm_pidf, sizeof(vm_pidf), "%s/vm.pid", c->state_dir);
    snprintf(sockd_pidf, sizeof(sockd_pidf), "%s/orb-sockd.pid", c->state_dir);
    snprintf(vsock_ctl, sizeof(vsock_ctl), "%s/ctl.sock", c->run_dir);
    snprintf(docker_sock, sizeof(docker_sock), "%s/docker.sock", c->run_dir);

    pid_t sup = read_pidfile(sup_pidf);
    pid_t vm = read_pidfile(vm_pidf);
    pid_t sockd = read_pidfile(sockd_pidf);

    if (!pid_alive(sup) && !pid_alive(vm)) {
        printf("status: stopped\n");
        return 1;
    }

    char ping_resp[32] = {0};
    bool pong = (ctl_request(vsock_ctl, "PING\n", ping_resp, sizeof(ping_resp), 1000, false) > 0 &&
                 strncmp(ping_resp, "PONG", 4) == 0);

    printf("status: %s\n", pong ? "running" : "starting/degraded");
    printf("supervisor_pid: %d (%s)\n", (int)sup, pid_alive(sup) ? "alive" : "dead");
    printf("vm_pid: %d (%s)\n", (int)vm, pid_alive(vm) ? "alive" : "dead");
    printf("orb_sockd_pid: %d (%s)\n", (int)sockd, pid_alive(sockd) ? "alive" : "dead");

    if (pid_alive(vm)) {
        struct rusage_info_v4 ri;
        if (proc_pid_rusage(vm, RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0) {
            printf("vm_phys_footprint: %.1f MiB (peak %.1f MiB)\n",
                   (double)ri.ri_phys_footprint / (1024.0 * 1024.0),
                   (double)ri.ri_lifetime_max_phys_footprint / (1024.0 * 1024.0));
        }
    }
    if (pid_alive(sockd)) {
        struct rusage_info_v4 ri;
        if (proc_pid_rusage(sockd, RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0) {
            printf("orb_sockd_phys_footprint: %.1f MiB\n",
                   (double)ri.ri_phys_footprint / (1024.0 * 1024.0));
        }
    }
    printf("docker_host: unix://%s\n", docker_sock);
    return pong ? 0 : 1;
}

static int cmd_reclaim(const cfg_t *c) {
    char vsock_ctl[PATH_MAX];
    snprintf(vsock_ctl, sizeof(vsock_ctl), "%s/ctl.sock", c->run_dir);
    char resp[64] = {0};
    if (ctl_request(vsock_ctl, "RECLAIM\n", resp, sizeof(resp), 5000, false) <= 0) {
        fprintf(stderr, "krundock: reclaim failed (is VM running?)\n");
        return 1;
    }
    printf("reclaim: %s", resp);
    return 0;
}

static int cmd_exec(const cfg_t *c, int argc, char **argv) {
    if (argc <= 0) {
        fprintf(stderr, "usage: krundock exec <command...>\n");
        return 2;
    }
    char req[4096];
    int pos = snprintf(req, sizeof(req), "EXEC ");
    for (int i = 0; i < argc; i++) {
        pos += snprintf(req + pos, sizeof(req) - (size_t)pos, "%s%s", (i > 0) ? " " : "", argv[i]);
        if ((size_t)pos >= sizeof(req) - 2) break;
    }
    req[pos++] = '\n';
    req[pos] = '\0';

    char vsock_ctl[PATH_MAX];
    snprintf(vsock_ctl, sizeof(vsock_ctl), "%s/ctl.sock", c->run_dir);
    if (ctl_request(vsock_ctl, req, NULL, 0, 60000, true) < 0) {
        fprintf(stderr, "krundock: exec failed (is VM running?)\n");
        return 1;
    }
    return 0;
}

static int cmd_logs(const cfg_t *c) {
    const char *names[] = {"console.log", "orb-sockd.log", "krun.log", "gvproxy.log", NULL};
    for (int i = 0; names[i]; i++) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", c->state_dir, names[i]);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        printf("=== %s ===\n", names[i]);
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            fwrite(buf, 1, n, stdout);
        }
        fclose(f);
    }
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "krundock - Immutable Linux 7.x Docker VM runtime for macOS Apple Silicon\n\n"
            "Usage:\n"
            "  krundock start [options]\n"
            "  krundock stop [--state-dir DIR] [--run-dir DIR]\n"
            "  krundock status [--state-dir DIR] [--run-dir DIR]\n"
            "  krundock exec [--run-dir DIR] <command...>\n"
            "  krundock reclaim [--run-dir DIR]\n"
            "  krundock logs [--state-dir DIR]\n\n"
            "Start options:\n"
            "  -c, --cpus N            vCPU count (default: 4)\n"
            "  -m, --memory MiB        RAM limit in MiB (default: 4096)\n"
            "  -d, --disk-size GiB     Sparse Docker data disk size in GiB (default: 32)\n"
            "  -p, --publish PORT      Forward host 0.0.0.0:PORT -> VM via dax:// (repeatable)\n"
            "  -v, --mount HOST:GUEST  Mount host directory via virtio-fs (repeatable)\n"
            "  -P, --poller MODE       Guest orb-sockd poller: io_uring|epoll|auto (default: io_uring)\n"
            "      --config FILE       Config file (default: ~/.krundock/config)\n"
            "      --zram PCT          Guest zram swap %% of RAM, 0 to disable (default: 50)\n"
            "      --image-dir DIR     Directory containing Image.zst, initramfs.cpio.zst, rootfs.squashfs\n"
            "      --state-dir DIR     Persistent state dir (default: ~/.krundock)\n"
            "      --run-dir DIR       Short runtime socket dir (default: /tmp/krundock-<uid>)\n"
            "      --gvproxy PATH      Path to gvproxy binary\n"
            "      --orb-sockd PATH    Path to orb-sockd binary\n"
            "      --no-home           Disable automatic $HOME virtio-fs mount\n"
            "      --docker-symlink    Symlink ~/.docker/run/docker.sock -> krundock docker.sock\n"
            "      --no-net            Disable gvproxy outbound network\n"
            "      --foreground        Run supervisor in foreground (for launchd / brew services)\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }

    const char *subcmd = argv[1];
    if (strcmp(subcmd, "-h") == 0 || strcmp(subcmd, "--help") == 0) {
        usage();
        return 0;
    }

    cfg_t cfg;
    init_defaults(&cfg);

    /* Pre-scan for --config / --state-dir so config file loads before CLI overrides */
    for (int i = 2; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--state-dir") == 0) {
            snprintf(cfg.state_dir, sizeof(cfg.state_dir), "%s", argv[i + 1]);
            snprintf(cfg.config_path, sizeof(cfg.config_path), "%s/config", cfg.state_dir);
        } else if (strcmp(argv[i], "--config") == 0) {
            snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", argv[i + 1]);
        }
    }
    load_config_file(&cfg, cfg.config_path);

    static const struct option long_opts[] = {
        {"cpus", required_argument, NULL, 'c'},
        {"memory", required_argument, NULL, 'm'},
        {"disk-size", required_argument, NULL, 'd'},
        {"publish", required_argument, NULL, 'p'},
        {"mount", required_argument, NULL, 'v'},
        {"poller", required_argument, NULL, 'P'},
        {"zram", required_argument, NULL, 1001},
        {"image-dir", required_argument, NULL, 1002},
        {"state-dir", required_argument, NULL, 1003},
        {"run-dir", required_argument, NULL, 1004},
        {"gvproxy", required_argument, NULL, 1005},
        {"orb-sockd", required_argument, NULL, 1006},
        {"no-net", no_argument, NULL, 1007},
        {"foreground", no_argument, NULL, 1008},
        {"config", required_argument, NULL, 1009},
        {"no-home", no_argument, NULL, 1010},
        {"docker-symlink", no_argument, NULL, 1011},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };

    /* For `exec`, stop option parsing at first non-option argument */
    const char *optstr = (strcmp(subcmd, "exec") == 0) ? "+c:m:d:p:v:P:h" : "c:m:d:p:v:P:h";
    optind = 2;
    int ch;
    while ((ch = getopt_long(argc, argv, optstr, long_opts, NULL)) != -1) {
        switch (ch) {
            case 'c': cfg.cpus = atoi(optarg); break;
            case 'm': cfg.memory_mib = atoi(optarg); break;
            case 'd': cfg.disk_gib = atoi(optarg); break;
            case 'p': add_port(&cfg, atoi(optarg)); break;
            case 'v':
                if (!add_mount_spec(&cfg, optarg)) {
                    fprintf(stderr, "invalid --mount '%s' (expected HOST:GUEST)\n", optarg);
                    return 2;
                }
                break;
            case 'P': snprintf(cfg.poller, sizeof(cfg.poller), "%s", optarg); break;
            case 1001: cfg.zram_pct = atoi(optarg); break;
            case 1002: snprintf(cfg.image_dir, sizeof(cfg.image_dir), "%s", optarg); break;
            case 1003: snprintf(cfg.state_dir, sizeof(cfg.state_dir), "%s", optarg); break;
            case 1004: snprintf(cfg.run_dir, sizeof(cfg.run_dir), "%s", optarg); break;
            case 1005: snprintf(cfg.gvproxy_bin, sizeof(cfg.gvproxy_bin), "%s", optarg); break;
            case 1006: snprintf(cfg.sockd_bin, sizeof(cfg.sockd_bin), "%s", optarg); break;
            case 1007: cfg.no_net = true; break;
            case 1008: cfg.foreground = true; break;
            case 1009: snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", optarg); break;
            case 1010: cfg.no_home = true; break;
            case 1011: cfg.docker_symlink = true; break;
            case 'h': usage(); return 0;
            default: return 2;
        }
    }

    if (strcmp(subcmd, "start") == 0) return cmd_start(&cfg);
    if (strcmp(subcmd, "stop") == 0) return cmd_stop(&cfg);
    if (strcmp(subcmd, "status") == 0) return cmd_status(&cfg);
    if (strcmp(subcmd, "reclaim") == 0) return cmd_reclaim(&cfg);
    if (strcmp(subcmd, "logs") == 0) return cmd_logs(&cfg);
    if (strcmp(subcmd, "exec") == 0) return cmd_exec(&cfg, argc - optind, argv + optind);

    fprintf(stderr, "unknown command: %s\n", subcmd);
    usage();
    return 2;
}
