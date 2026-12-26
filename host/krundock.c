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
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libkrun.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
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

/* ---- virtio-net feature flags ---- */
#define NET_FEATURE_CSUM (1U << 0)
#define NET_FEATURE_GUEST_CSUM (1U << 1)
#define NET_FEATURE_GUEST_TSO4 (1U << 7)
#define NET_FEATURE_GUEST_UFO (1U << 10)
#define NET_FEATURE_HOST_TSO4 (1U << 11)
#define NET_FEATURE_HOST_UFO (1U << 14)
#define COMPAT_NET_FEATURES \
    (NET_FEATURE_CSUM | NET_FEATURE_GUEST_CSUM | NET_FEATURE_GUEST_TSO4 | \
     NET_FEATURE_GUEST_UFO | NET_FEATURE_HOST_TSO4 | NET_FEATURE_HOST_UFO)

#define GUEST_VSOCK_CID 3ULL

#define MAX_PORTS 256
#define MAX_MOUNTS 32
#define MAX_HSOCKS 16
#define VSOCK_MUX_PORT 17440
#define VSOCK_CTL_PORT 17441
#define DAX_SHM_SIZE (64ULL * 1024ULL * 1024ULL)

typedef struct {
    char ip[64];
    int port;
    bool is_udp;
} port_spec_t;

typedef struct {
    char host_path[PATH_MAX];
    char guest_path[PATH_MAX];
} mount_spec_t;

typedef struct {
    char host_path[PATH_MAX];
    char guest_path[PATH_MAX];
} hsock_spec_t;

typedef struct {
    int cpus;
    int memory_mib;
    int disk_gib;
    int zram_pct;
    bool foreground;
    bool no_net;
    bool no_home;
    bool no_port_sync;
    bool docker_symlink;
    char poller[32];
    char config_path[PATH_MAX];
    char image_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char run_dir[PATH_MAX];
    char gvproxy_bin[PATH_MAX];
    char sockd_bin[PATH_MAX];
    port_spec_t ports[MAX_PORTS];
    int n_ports;
    mount_spec_t mounts[MAX_MOUNTS];
    int n_mounts;
    hsock_spec_t hsocks[MAX_HSOCKS];
    int n_hsocks;
} cfg_t;

static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_sockd_restarted = 0;

static void raise_nofile_limit(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
    static const rlim_t targets[] = {131072, 65536, 32768, 16384, 10240};
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
        rlim_t t = targets[i];
        if (rl.rlim_max != RLIM_INFINITY && t > rl.rlim_max) t = rl.rlim_max;
        if (t <= rl.rlim_cur) return;
        struct rlimit nr = {.rlim_cur = t, .rlim_max = rl.rlim_max};
        if (setrlimit(RLIMIT_NOFILE, &nr) == 0) return;
    }
}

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

static bool add_port_spec(cfg_t *c, const char *spec) {
    if (!spec || !spec[0]) return false;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", spec);

    bool is_udp = false;
    char *slash = strchr(buf, '/');
    if (slash) {
        *slash = '\0';
        if (strcmp(slash + 1, "udp") == 0) is_udp = true;
        else if (strcmp(slash + 1, "tcp") != 0) return false;
    }

    const char *ip = "0.0.0.0";
    const char *port_s = buf;
    char *colon = strrchr(buf, ':');
    if (colon) {
        *colon = '\0';
        if (buf[0]) ip = buf;
        port_s = colon + 1;
    }

    int port = atoi(port_s);
    if (port <= 0 || port > 65535) return false;

    for (int i = 0; i < c->n_ports; i++) {
        if (c->ports[i].port == port && c->ports[i].is_udp == is_udp &&
            strcmp(c->ports[i].ip, ip) == 0) {
            return true;
        }
    }
    if (c->n_ports >= MAX_PORTS) return false;
    snprintf(c->ports[c->n_ports].ip, sizeof(c->ports[c->n_ports].ip), "%s", ip);
    c->ports[c->n_ports].port = port;
    c->ports[c->n_ports].is_udp = is_udp;
    c->n_ports++;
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

static bool add_hsock_spec(cfg_t *c, const char *spec) {
    if (!spec || !spec[0] || c->n_hsocks >= MAX_HSOCKS) return false;
    char hp[PATH_MAX], gp[PATH_MAX];
    const char *colon = strchr(spec, ':');
    if (colon) {
        if (colon == spec || !colon[1]) return false;
        size_t hlen = (size_t)(colon - spec);
        if (hlen >= PATH_MAX) return false;
        memcpy(hp, spec, hlen);
        hp[hlen] = '\0';
        snprintf(gp, sizeof(gp), "%s", colon + 1);
    } else {
        snprintf(hp, sizeof(hp), "%s", spec);
        snprintf(gp, sizeof(gp), "%s", spec);
    }
    if (hp[0] != '/' || gp[0] != '/') return false;
    for (int i = 0; i < c->n_hsocks; i++) {
        if (strcmp(c->hsocks[i].guest_path, gp) == 0) return true;
    }
    snprintf(c->hsocks[c->n_hsocks].host_path, PATH_MAX, "%s", hp);
    snprintf(c->hsocks[c->n_hsocks].guest_path, PATH_MAX, "%s", gp);
    c->n_hsocks++;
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
        else if (strcmp(k, "auto_ports") == 0) c->no_port_sync = !parse_bool_val(v);
        else if (strcmp(k, "no_port_sync") == 0) c->no_port_sync = parse_bool_val(v);
        else if (strcmp(k, "docker_symlink") == 0) c->docker_symlink = parse_bool_val(v);
        else if (strcmp(k, "publish") == 0) add_port_spec(c, v);
        else if (strcmp(k, "mount") == 0) add_mount_spec(c, v);
        else if (strcmp(k, "host_socket") == 0) add_hsock_spec(c, v);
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
            "# Automatically publish all Docker container TCP & UDP ports via zero-copy dax://\n"
            "auto_ports=true\n"
            "# Auto-mount $HOME into the VM at the same path (set true to disable)\n"
            "no_home=false\n"
            "# Symlink ~/.docker/run/docker.sock -> krundock docker.sock\n"
            "docker_symlink=false\n"
            "# Extra host directory mounts (repeatable):\n"
            "# mount=/var/lib/pelican:/var/lib/pelican\n"
            "# Forward host AF_UNIX sockets into the VM via dax:// (repeatable):\n"
            "# host_socket=/tmp/.s.PGSQL.5432:/tmp/.s.PGSQL.5432\n"
            "# Extra static port forwards (optional, auto_ports handles Docker ports automatically):\n"
            "# publish=25566\n"
            "# publish=19132/udp\n");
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

static bool krun_push_stderr(void *userdata, KrunStr s) {
    (void)userdata;
    if (s.data && s.len > 0) {
        fwrite(s.data, 1, s.len, stderr);
    }
    return true;
}

static void log_krun_error(const char *what, KrunError err) {
    static KrunPushStrVtable vt =
        KRUN_VTABLE(KrunPushStrVtable, .drop = NULL, .push = krun_push_stderr);
    KrunVtableHandle writer = KRUN_TEMP_OBJ(KRUN_PUSH_STR_TYPE_TAG, &vt, NULL);
    fprintf(stderr, "krundock-vm: %s failed: ", what);
    if (err) {
        krun_error_message(err, &writer);
        krun_error_destroy(err);
    } else {
        fputs("unknown error", stderr);
    }
    fputc('\n', stderr);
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

    KrunError kerr = NULL;
    if (krun_init_log(log_fd, KRUN_LOG_LEVEL_INFO, KRUN_LOG_STYLE_AUTO,
                      KRUN_LOG_OPTIONS_NO_ENV, &kerr) != KRUN_RESULT_SUCCESS) {
        log_krun_error("krun_init_log", kerr);
        return 1;
    }

    int console_fd = open(console_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (console_fd < 0) {
        perror("krundock-vm: open console.log");
        return 1;
    }

    KrunMmioDeviceManager devices = krun_mmio_device_manager_new();

    /* Console port 0 (/dev/hvc0) writing directly to console.log */
    {
        KrunConsoleBuilder cb = krun_console_device_builder();
        KrunTermSize ts = {.cols = 80, .rows = 24};
        if (krun_console_builder_add_inout_port(cb, KRUN_STR(""), -1, console_fd, &ts, &kerr) !=
            KRUN_RESULT_SUCCESS) {
            log_krun_error("krun_console_builder_add_inout_port", kerr);
            krun_console_builder_destroy(cb);
            return 1;
        }
        KrunConsoleDevice console = krun_console_builder_build(cb, &kerr);
        if (!console) {
            log_krun_error("krun_console_builder_build", kerr);
            return 1;
        }
        krun_mmio_device_manager_add(devices, console);
    }

    /* Core devices: RNG and virtio-balloon with MODE_REPLACE reclaim */
    {
        KrunRngDevice rng = krun_rng_device_new(&kerr);
        if (!rng) {
            log_krun_error("krun_rng_device_new", kerr);
            return 1;
        }
        krun_mmio_device_manager_add(devices, rng);

        KrunBalloonDevice balloon = krun_balloon_device_new(&kerr);
        if (!balloon) {
            log_krun_error("krun_balloon_device_new", kerr);
            return 1;
        }
        krun_balloon_device_set_free_page_reporting_mode(
            balloon, KRUN_FREE_PAGE_REPORTING_MODE_REPLACE);
        krun_mmio_device_manager_add(devices, balloon);
    }

    /* Read-only squashfs rootfs + crash-safe F_FULLFSYNC Docker data disk */
    {
        KrunBlockDevice rootfs_blk = krun_block_device_new(
            KRUN_STR("rootfs"), KRUN_PATH(rootfs_path), KRUN_DISK_FORMAT_RAW, &kerr);
        if (!rootfs_blk) {
            log_krun_error("krun_block_device_new(rootfs)", kerr);
            return 1;
        }
        krun_block_device_set_read_only(rootfs_blk, true);
        krun_mmio_device_manager_add(devices, rootfs_blk);

        KrunBlockDevice data_blk = krun_block_device_new(
            KRUN_STR("data"), KRUN_PATH(data_path), KRUN_DISK_FORMAT_RAW, &kerr);
        if (!data_blk) {
            log_krun_error("krun_block_device_new(data)", kerr);
            return 1;
        }
        krun_block_device_set_sync_mode(data_blk, KRUN_SYNC_MODE_FULL);
        krun_mmio_device_manager_add(devices, data_blk);
    }

    /* virtio-fs DAX window (64 MiB) for zero-copy cross-VM orb-sockd */
    {
        KrunFsDevice dax_fs =
            krun_fs_device_new(KRUN_STR("orb-dax"), KRUN_PATH(dax_dir), &kerr);
        if (!dax_fs) {
            log_krun_error("krun_fs_device_new(orb-dax)", kerr);
            return 1;
        }
        krun_fs_device_set_dax_window_size(dax_fs, DAX_SHM_SIZE);
        krun_mmio_device_manager_add(devices, dax_fs);
    }

    for (int i = 0; i < c->n_mounts; i++) {
        char tag[16];
        snprintf(tag, sizeof(tag), "m%d", i);
        /*
         * Use LinuxSimplified (fakeowner) semantics for macOS host directory mounts:
         * reports caller's guest uid/gid (with attr_timeout=0), matching Docker Desktop
         * so non-root containers (e.g. uid=988 Pelican, uid=1000 node) can read 0600
         * and write 0755 host files owned by macOS uid=501.
         */
        KrunFsDevice mfs =
            krun_fs_device_new(KRUN_STR(tag), KRUN_PATH(c->mounts[i].host_path), &kerr);
        if (!mfs) {
            log_krun_error("krun_fs_device_new(mount)", kerr);
            return 1;
        }
        if (krun_fs_device_set_permission_semantics(
                mfs, KRUN_PERMISSION_SEMANTICS_LINUX_SIMPLIFIED, &kerr) != KRUN_RESULT_SUCCESS) {
            log_krun_error("krun_fs_device_set_permission_semantics", kerr);
            krun_fs_device_destroy(mfs);
            return 1;
        }
        krun_mmio_device_manager_add(devices, mfs);
    }

    /* vsock ports: 17440 = orb-sockd DAX doorbell, 17441 = guest-ctl */
    {
        KrunVsockDevice vsock = krun_vsock_device_new(GUEST_VSOCK_CID, 0, &kerr);
        if (!vsock) {
            log_krun_error("krun_vsock_device_new", kerr);
            return 1;
        }
        krun_vsock_device_add_unix_port(vsock, VSOCK_MUX_PORT, KRUN_PATH(vsock_mux), true);
        krun_vsock_device_add_unix_port(vsock, VSOCK_CTL_PORT, KRUN_PATH(vsock_ctl), true);
        krun_mmio_device_manager_add(devices, vsock);
    }

    if (!c->no_net) {
        uint8_t mac[6] = {0x5a, 0x94, 0xef, 0xe4, 0x0c, 0xee};
        KrunNetDevice net = krun_net_device_new_unixstream_path(
            KRUN_STR("net0"), KRUN_PATH(gv_vfkit), mac, COMPAT_NET_FEATURES, 0, &kerr);
        if (!net) {
            log_krun_error("krun_net_device_new_unixstream_path", kerr);
            return 1;
        }
        krun_mmio_device_manager_add(devices, net);
    }

    /* Build kernel cmdline (guest orb-sockd uses wildcard tcp:* / udp:* exports) */
    char cmdline[4096];
    int pos = snprintf(cmdline, sizeof(cmdline),
                       "console=hvc0 quiet krundock.zram=%d krundock.poller=%s",
                       c->zram_pct, c->poller);

    if (c->n_mounts > 0) {
        pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, " krundock.mounts=");
        for (int i = 0; i < c->n_mounts; i++) {
            pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, "%sm%d:%s",
                            (i > 0) ? "," : "", i, c->mounts[i].guest_path);
        }
    }

    if (c->n_hsocks > 0) {
        pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, " krundock.hsocks=");
        for (int i = 0; i < c->n_hsocks; i++) {
            pos += snprintf(cmdline + pos, sizeof(cmdline) - (size_t)pos, "%shs%d:%s",
                            (i > 0) ? "," : "", i, c->hsocks[i].guest_path);
        }
    }

    uint32_t kfmt = KRUN_KERNEL_FORMAT_RAW;
    size_t klen = strlen(kernel_path);
    if (klen > 3 && strcmp(kernel_path + klen - 3, ".gz") == 0) {
        kfmt = KRUN_KERNEL_FORMAT_PE_GZ;
    }
    KrunPayload payload = krun_payload_load_external(
        KRUN_PATH(kernel_path), kfmt, KRUN_PATH(initrd_path), KRUN_STR(cmdline), &kerr);
    if (!payload) {
        log_krun_error("krun_payload_load_external", kerr);
        return 1;
    }

    KrunVmmBuilder builder = krun_vmm_builder_new();
    if (krun_vmm_builder_vcpus(builder, (uint8_t)c->cpus, &kerr) != KRUN_RESULT_SUCCESS) {
        log_krun_error("krun_vmm_builder_vcpus", kerr);
        krun_vmm_builder_destroy(builder);
        return 1;
    }
    if (krun_vmm_builder_ram_mib(builder, (uint32_t)c->memory_mib, &kerr) != KRUN_RESULT_SUCCESS) {
        log_krun_error("krun_vmm_builder_ram_mib", kerr);
        krun_vmm_builder_destroy(builder);
        return 1;
    }
    krun_vmm_builder_payload(builder, payload);
    krun_vmm_builder_devices(builder, devices);

    KrunVmm vmm = krun_vmm_builder_build(builder, &kerr);
    if (!vmm) {
        log_krun_error("krun_vmm_builder_build", kerr);
        return 1;
    }

    if (krun_vmm_run_and_exit(vmm, &kerr) != KRUN_RESULT_SUCCESS) {
        log_krun_error("krun_vmm_run_and_exit", kerr);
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
        setpgid(0, 0);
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
    if (pid > 0) setpgid(pid, pid);
    return pid;
}

static pid_t spawn_host_sockd(const cfg_t *c, const char *sockd_bin,
                              const char *dax_shm, const char *vsock_mux,
                              const char *docker_sock, const char *sockd_ctl,
                              const char *sockd_log) {
    unlink(docker_sock);
    unlink(sockd_ctl);
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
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

        char *argv[20 + MAX_PORTS * 2 + MAX_HSOCKS * 2];
        int argc = 0;
        char connect_uri[PATH_MAX * 2 + 32];
        char docker_route[PATH_MAX + 32];
        static char port_routes[MAX_PORTS][128];
        static char hsock_routes[MAX_HSOCKS][PATH_MAX + 64];

        snprintf(connect_uri, sizeof(connect_uri), "dax://%s@unix://%s", dax_shm, vsock_mux);
        snprintf(docker_route, sizeof(docker_route), "unix://%s->mux://docker", docker_sock);

        argv[argc++] = (char *)sockd_bin;
        argv[argc++] = "-s";
        argv[argc++] = (char *)sockd_ctl;
        argv[argc++] = "-C";
        argv[argc++] = connect_uri;
        argv[argc++] = "-r";
        argv[argc++] = docker_route;

        for (int i = 0; i < c->n_ports; i++) {
            const char *proto = c->ports[i].is_udp ? "udp" : "tcp";
            snprintf(port_routes[i], sizeof(port_routes[i]),
                     "%s://%s:%d->mux://%s:%d",
                     proto, c->ports[i].ip, c->ports[i].port, proto, c->ports[i].port);
            argv[argc++] = "-r";
            argv[argc++] = port_routes[i];
        }
        for (int i = 0; i < c->n_hsocks; i++) {
            snprintf(hsock_routes[i], sizeof(hsock_routes[i]),
                     "export:hs%d->unix://%s", i, c->hsocks[i].host_path);
            argv[argc++] = "-r";
            argv[argc++] = hsock_routes[i];
        }
        argv[argc] = NULL;

        execv(sockd_bin, argv);
        _exit(127);
    }
    if (pid > 0) setpgid(pid, pid);
    return pid;
}

/* ---- Automatic Docker TCP/UDP port sync over orb-sockd control socket ---- */

typedef struct {
    const cfg_t *cfg;
    char docker_sock[PATH_MAX];
    char sockd_ctl[PATH_MAX];
} port_sync_arg_t;

static int unix_connect_timeout(const char *path, int timeout_ms) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(un.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static char *docker_http_get(const char *docker_sock, const char *path) {
    int fd = unix_connect_timeout(docker_sock, 3000);
    if (fd < 0) return NULL;
    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.0\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);
    if (write(fd, req, (size_t)rlen) != rlen) {
        close(fd);
        return NULL;
    }
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }
    for (;;) {
        if (len + 4096 >= cap) {
            if (cap >= 4 * 1024 * 1024) break;
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = nb;
        }
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) {
        free(buf);
        return NULL;
    }
    size_t blen = strlen(body + 4);
    memmove(buf, body + 4, blen + 1);
    return buf;
}

static bool port_in_list(const port_spec_t *list, int n, const port_spec_t *p) {
    for (int i = 0; i < n; i++) {
        if (list[i].port == p->port && list[i].is_udp == p->is_udp &&
            strcmp(list[i].ip, p->ip) == 0) {
            return true;
        }
    }
    return false;
}

static int parse_docker_ports_json(const char *json, port_spec_t *out, int max_out) {
    int count = 0;
    const char *p = json;
    while ((p = strstr(p, "\"Ports\":[")) != NULL) {
        p += 9;
        const char *arr_end = strchr(p, ']');
        if (!arr_end) break;
        const char *obj = p;
        while (obj < arr_end) {
            const char *ob = memchr(obj, '{', (size_t)(arr_end - obj));
            if (!ob || ob >= arr_end) break;
            const char *oe = memchr(ob, '}', (size_t)(arr_end - ob));
            if (!oe || oe >= arr_end) break;

            size_t olen = (size_t)(oe - ob + 1);
            char tmp[512];
            if (olen < sizeof(tmp)) {
                memcpy(tmp, ob, olen);
                tmp[olen] = '\0';

                const char *pp = strstr(tmp, "\"PublicPort\":");
                if (pp) {
                    int pub_port = atoi(pp + 13);
                    if (pub_port > 0 && pub_port <= 65535) {
                        port_spec_t ps;
                        memset(&ps, 0, sizeof(ps));
                        ps.port = pub_port;
                        snprintf(ps.ip, sizeof(ps.ip), "0.0.0.0");

                        const char *ipf = strstr(tmp, "\"IP\":\"");
                        if (ipf) {
                            ipf += 6;
                            const char *ipe = strchr(ipf, '"');
                            if (ipe && ipe > ipf && (size_t)(ipe - ipf) < sizeof(ps.ip)) {
                                char raw_ip[64];
                                memcpy(raw_ip, ipf, (size_t)(ipe - ipf));
                                raw_ip[ipe - ipf] = '\0';
                                /* Normalize wildcard IPv6 :: -> 0.0.0.0 to avoid duplicate bind */
                                if (strcmp(raw_ip, "::") == 0 || strcmp(raw_ip, "0.0.0.0") == 0) {
                                    snprintf(ps.ip, sizeof(ps.ip), "0.0.0.0");
                                } else if (strcmp(raw_ip, "::1") == 0) {
                                    snprintf(ps.ip, sizeof(ps.ip), "127.0.0.1");
                                } else {
                                    snprintf(ps.ip, sizeof(ps.ip), "%s", raw_ip);
                                }
                            }
                        }

                        const char *tf = strstr(tmp, "\"Type\":\"");
                        if (tf && strncmp(tf + 8, "udp", 3) == 0) {
                            ps.is_udp = true;
                        }

                        if (!port_in_list(out, count, &ps) && count < max_out) {
                            out[count++] = ps;
                        }
                    }
                }
            }
            obj = oe + 1;
        }
        p = arr_end + 1;
    }
    return count;
}

static void sync_docker_ports_once(const port_sync_arg_t *arg, port_spec_t *active, int *n_active) {
    if (g_sockd_restarted) {
        g_sockd_restarted = 0;
        *n_active = 0;
    }
    char *json = docker_http_get(arg->docker_sock, "/containers/json");
    if (!json) return;

    port_spec_t want[MAX_PORTS];
    int n_want = parse_docker_ports_json(json, want, MAX_PORTS);
    free(json);

    /* Add newly published container ports */
    for (int i = 0; i < n_want; i++) {
        if (port_in_list(arg->cfg->ports, arg->cfg->n_ports, &want[i])) continue;
        if (port_in_list(active, *n_active, &want[i])) continue;

        const char *proto = want[i].is_udp ? "udp" : "tcp";
        char cmd[256], resp[128] = {0};
        snprintf(cmd, sizeof(cmd), "add %s://%s:%d->mux://%s:%d\n",
                 proto, want[i].ip, want[i].port, proto, want[i].port);
        if (ctl_request(arg->sockd_ctl, cmd, resp, sizeof(resp), 1000, false) > 0 &&
            strncmp(resp, "ok", 2) == 0) {
            if (*n_active < MAX_PORTS) active[(*n_active)++] = want[i];
        }
    }

    /* Remove ports whose containers stopped */
    int kept = 0;
    for (int i = 0; i < *n_active; i++) {
        if (port_in_list(want, n_want, &active[i])) {
            active[kept++] = active[i];
        } else {
            const char *proto = active[i].is_udp ? "udp" : "tcp";
            char cmd[256], resp[128] = {0};
            snprintf(cmd, sizeof(cmd), "del %s://%s:%d\n", proto, active[i].ip, active[i].port);
            (void)ctl_request(arg->sockd_ctl, cmd, resp, sizeof(resp), 1000, false);
        }
    }
    *n_active = kept;
}

static void *docker_port_sync_thread(void *p) {
    port_sync_arg_t *arg = (port_sync_arg_t *)p;
    port_spec_t active[MAX_PORTS];
    int n_active = 0;
    uint64_t last_resync = 0;

    while (!g_stop_requested) {
        sync_docker_ports_once(arg, active, &n_active);
        last_resync = now_ms();

        int efd = unix_connect_timeout(arg->docker_sock, 1000);
        if (efd < 0) {
            usleep(500000);
            continue;
        }
        const char *ev_req =
            "GET /events?filters=%7B%22type%22%3A%5B%22container%22%5D%7D HTTP/1.1\r\n"
            "Host: localhost\r\n\r\n";
        if (write(efd, ev_req, strlen(ev_req)) != (ssize_t)strlen(ev_req)) {
            close(efd);
            usleep(500000);
            continue;
        }

        char buf[4096];
        while (!g_stop_requested) {
            ssize_t n = read(efd, buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\0';
                if (strstr(buf, "\"start\"") || strstr(buf, "\"die\"") ||
                    strstr(buf, "\"stop\"") || strstr(buf, "\"destroy\"")) {
                    sync_docker_ports_once(arg, active, &n_active);
                    last_resync = now_ms();
                }
            } else if (n == 0) {
                break;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                uint64_t t = now_ms();
                if (g_sockd_restarted || t - last_resync >= 5000ULL) {
                    sync_docker_ports_once(arg, active, &n_active);
                    last_resync = t;
                }
            } else {
                break;
            }
        }
        close(efd);
    }
    free(arg);
    return NULL;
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
    char docker_sock[PATH_MAX], docker_link[PATH_MAX], sockd_ctl[PATH_MAX];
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
    snprintf(sockd_ctl, sizeof(sockd_ctl), "%s/sockd-ctl.sock", c->run_dir);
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
            waitpid(gv_pid, NULL, 0);
            return 1;
        }
    }

    /* Fork VM child BEFORE initializing Hypervisor.framework */
    pid_t vm_pid = fork();
    if (vm_pid == 0) {
        /*
         * Isolate VM child from launchd/terminal SIGTERM so the supervisor always
         * drives graceful guest-ctl STOP (dockerd -> containerd -> umount /var/lib/docker)
         * before the VM exits. Supervisor falls back to SIGKILL if shutdown stalls.
         */
        setpgid(0, 0);
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        int rc = run_vm_process(c, kernel_path, initrd_path, rootfs_path, data_path,
                                dax_dir, vsock_mux, vsock_ctl, gv_vfkit, console_log, krun_log);
        _exit(rc);
    }
    if (vm_pid < 0) {
        if (gv_pid > 0) {
            kill(gv_pid, SIGTERM);
            waitpid(gv_pid, NULL, 0);
        }
        return 1;
    }
    setpgid(vm_pid, vm_pid);
    write_pidfile(vm_pidf, vm_pid);

    /* Wait for guest-ctl PONG (guest orb-sockd creates mux.shm on host connect) */
    bool ready = false;
    for (int i = 0; i < 600 && !g_stop_requested; i++) {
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
        if (vm_pid > 0) {
            kill(vm_pid, SIGKILL);
            waitpid(vm_pid, NULL, 0);
        }
        if (gv_pid > 0) {
            kill(gv_pid, SIGTERM);
            waitpid(gv_pid, NULL, 0);
        }
        return 1;
    }

    /* Launch host orb-sockd over dax:// and wait until BOTH docker.sock AND dax/mux.shm are live */
    pid_t sockd_pid = spawn_host_sockd(c, c->sockd_bin, dax_shm, vsock_mux,
                                       docker_sock, sockd_ctl, sockd_log);
    if (sockd_pid > 0) {
        write_pidfile(sockd_pidf, sockd_pid);
    }
    for (int i = 0; i < 200; i++) {
        if (file_exists(docker_sock) && file_exists(dax_shm)) break;
        usleep(50000);
    }

    /* Start automatic Docker TCP/UDP port sync thread */
    pthread_t sync_tid;
    bool sync_started = false;
    if (!c->no_port_sync) {
        port_sync_arg_t *sa = calloc(1, sizeof(*sa));
        if (sa) {
            sa->cfg = c;
            snprintf(sa->docker_sock, sizeof(sa->docker_sock), "%s", docker_sock);
            snprintf(sa->sockd_ctl, sizeof(sa->sockd_ctl), "%s", sockd_ctl);
            if (pthread_create(&sync_tid, NULL, docker_port_sync_thread, sa) == 0) {
                sync_started = true;
            } else {
                free(sa);
            }
        }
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
                                             docker_sock, sockd_ctl, sockd_log);
                if (sockd_pid > 0) {
                    write_pidfile(sockd_pidf, sockd_pid);
                    g_sockd_restarted = 1;
                }
            }
            if (dead == gv_pid) {
                gv_pid = -1;
            }
        }
        usleep(100000);
    }

    g_stop_requested = 1;
    if (sync_started) {
        pthread_join(sync_tid, NULL);
    }

    /* Graceful shutdown sequence (guest-init drains dockerd + containerd + umount <= 18s) */
    if (vm_pid > 0 && pid_alive(vm_pid)) {
        char resp[32] = {0};
        ctl_request(vsock_ctl, "STOP\n", resp, sizeof(resp), 1000, false);
        for (int i = 0; i < 350; i++) {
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
    unlink(sockd_ctl);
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
    for (int i = 0; i < 400; i++) {
        if (!pid_alive(sup)) {
            printf("krundock stopped cleanly\n");
            return 0;
        }
        usleep(100000);
    }
    fprintf(stderr, "krundock: supervisor pid=%d did not exit in 40s\n", (int)sup);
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
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        printf("nofile_limit: %llu\n", (unsigned long long)rl.rlim_cur);
    }
    char sockd_ctl[PATH_MAX], routes_resp[4096] = {0};
    snprintf(sockd_ctl, sizeof(sockd_ctl), "%s/sockd-ctl.sock", c->run_dir);
    if (ctl_request(sockd_ctl, "routes\n", routes_resp, sizeof(routes_resp), 500, false) > 0) {
        printf("active_routes:\n%s", routes_resp);
    }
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
            "  -p, --publish SPEC      Static forward PORT[/tcp|/udp] or IP:PORT[/udp] via dax://\n"
            "  -v, --mount HOST:GUEST  Mount host directory via virtio-fs (repeatable)\n"
            "      --host-socket H[:G] Forward host AF_UNIX socket into VM via dax:// (repeatable)\n"
            "  -P, --poller MODE       Guest orb-sockd poller: io_uring|epoll|auto (default: io_uring)\n"
            "      --config FILE       Config file (default: ~/.krundock/config)\n"
            "      --zram PCT          Guest zram swap %% of RAM, 0 to disable (default: 50)\n"
            "      --image-dir DIR     Directory containing Image.zst, initramfs.cpio.zst, rootfs.squashfs\n"
            "      --state-dir DIR     Persistent state dir (default: ~/.krundock)\n"
            "      --run-dir DIR       Short runtime socket dir (default: /tmp/krundock-<uid>)\n"
            "      --gvproxy PATH      Path to gvproxy binary\n"
            "      --orb-sockd PATH    Path to orb-sockd binary\n"
            "      --no-home           Disable automatic $HOME virtio-fs mount\n"
            "      --no-port-sync      Disable automatic Docker TCP/UDP port publishing\n"
            "      --docker-symlink    Symlink ~/.docker/run/docker.sock -> krundock docker.sock\n"
            "      --no-net            Disable gvproxy outbound network\n"
            "      --foreground        Run supervisor in foreground (for launchd / brew services)\n");
}

int main(int argc, char **argv) {
    raise_nofile_limit();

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
        {"no-port-sync", no_argument, NULL, 1012},
        {"host-socket", required_argument, NULL, 1013},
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
            case 'p':
                if (!add_port_spec(&cfg, optarg)) {
                    fprintf(stderr, "invalid --publish '%s'\n", optarg);
                    return 2;
                }
                break;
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
            case 1012: cfg.no_port_sync = true; break;
            case 1013:
                if (!add_hsock_spec(&cfg, optarg)) {
                    fprintf(stderr, "invalid --host-socket '%s' (expected /HOST[:/GUEST])\n", optarg);
                    return 2;
                }
                break;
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
