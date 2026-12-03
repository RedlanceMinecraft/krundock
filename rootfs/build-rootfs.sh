#!/usr/bin/env bash
set -euo pipefail

# Builds krundock's immutable Linux ARM64 guest image:
#   1. initramfs.cpio.zst  (~1.2 MiB, busybox-static + /init)
#   2. rootfs.squashfs     (~55 MiB, read-only rootfs with Docker CE + orb-sockd + guest-ctl; ZERO apk/apt/systemd!)
#
# Must be run on Linux ARM64 (e.g., GitHub Actions ubuntu-24.04-arm) as root or via sudo.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${1:-$(pwd)/out}"
WORK_DIR="${WORK_DIR:-$(pwd)/build-rootfs}"
FASTSOCK_REPO="${FASTSOCK_REPO:-https://github.com/RedlanceMinecraft/fastsock.git}"
DOCKER_VERSION="${DOCKER_VERSION:-}"

mkdir -p "$OUT_DIR" "$WORK_DIR"
ROOT="$WORK_DIR/rootfs"
INITRD="$WORK_DIR/initramfs"
rm -rf "$ROOT" "$INITRD"
mkdir -p "$ROOT" "$INITRD"/{bin,sbin,dev,proc,sys,mnt,newroot}

echo ">>> [1/6] Resolving latest Alpine minirootfs (aarch64)..."
ALPINE_META=$(curl -fsSL "https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/aarch64/latest-releases.yaml")
ALPINE_FILE=$(printf '%s\n' "$ALPINE_META" | awk '/file: alpine-minirootfs-.*-aarch64\.tar\.gz/ {print $2; exit}')
ALPINE_URL="https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/aarch64/${ALPINE_FILE}"
echo "    Alpine: ${ALPINE_URL}"
curl -fsSL "$ALPINE_URL" | tar -xz -C "$ROOT"

echo ">>> [2/6] Installing minimal runtime utilities inside build root (apk will be stripped before packaging)..."
cp /etc/resolv.conf "$ROOT/etc/resolv.conf"
chroot "$ROOT" /sbin/apk add --no-cache \
    busybox-static \
    ca-certificates \
    tzdata \
    e2fsprogs \
    e2fsprogs-extra \
    iproute2-minimal \
    iptables \
    nftables \
    util-linux-misc \
    pigz \
    xz

# Ensure iptables uses nftables backend (matches our Linux 7.x kernel)
XT_NFT="$(find "$ROOT/sbin" "$ROOT/usr/sbin" -name xtables-nft-multi -print -quit 2>/dev/null || true)"
if [ -n "$XT_NFT" ]; then
    XT_REL="/${XT_NFT#"$ROOT/"}"
    for tool in iptables iptables-save iptables-restore ip6tables ip6tables-save ip6tables-restore; do
        ln -sf "$XT_REL" "$ROOT/sbin/$tool"
    done
fi
chroot "$ROOT" /usr/sbin/update-ca-certificates >/dev/null 2>&1 || true
grep -q '^docker:' "$ROOT/etc/group" || echo 'docker:x:999:root' >> "$ROOT/etc/group"

echo ">>> [3/6] Installing official static Docker CE (aarch64)..."
if [ -z "$DOCKER_VERSION" ]; then
    DOCKER_TGZ=$(curl -fsSL "https://download.docker.com/linux/static/stable/aarch64/" \
        | grep -oE 'docker-[0-9]+\.[0-9]+\.[0-9]+\.tgz' \
        | sort -V \
        | tail -n 1)
else
    DOCKER_TGZ="docker-${DOCKER_VERSION}.tgz"
fi
DOCKER_URL="https://download.docker.com/linux/static/stable/aarch64/${DOCKER_TGZ}"
echo "    Docker: ${DOCKER_URL}"
curl -fsSL "$DOCKER_URL" | tar -xz -C "$WORK_DIR"
install -m 0755 "$WORK_DIR"/docker/* "$ROOT/usr/local/bin/"
printf '%s\n' "${DOCKER_TGZ%.tgz}" > "$OUT_DIR/docker.version"

# Build Docker seccomp profile with io_uring syscalls allowed (for Netty io_uring containers)
echo ">>> [4/6] Generating io_uring-enabled Docker seccomp profile..."
mkdir -p "$ROOT/etc/docker"
cp "$SCRIPT_DIR/daemon.json" "$ROOT/etc/docker/daemon.json"
python3 - "$ROOT/etc/docker/seccomp-iouring.json" <<'PY'
import json, sys, urllib.request

urls = [
    "https://raw.githubusercontent.com/moby/profiles/main/seccomp/default.json",
    "https://raw.githubusercontent.com/moby/moby/master/profiles/seccomp/default.json",
]
data = None
for u in urls:
    try:
        with urllib.request.urlopen(u, timeout=30) as r:
            data = json.load(r)
        print(f"    Loaded Moby default seccomp from {u}")
        break
    except Exception as e:
        print(f"    Skip {u}: {e}", file=sys.stderr)

if data is None:
    raise SystemExit("ERROR: failed to download Moby default seccomp profile")

iouring_rule = {
    "names": ["io_uring_setup", "io_uring_enter", "io_uring_register"],
    "action": "SCMP_ACT_ALLOW",
}
data.setdefault("syscalls", []).append(iouring_rule)
with open(sys.argv[1], "w") as f:
    json.dump(data, f, indent=2)
PY

echo ">>> [5/6] Building static musl orb-sockd (io_uring + dax://) and guest-ctl (vsock:17441)..."
KHEADERS="$WORK_DIR/kheaders"
rm -rf "$KHEADERS"
mkdir -p "$KHEADERS"
ln -sf /usr/include/linux "$KHEADERS/linux"
ln -sf /usr/include/asm-generic "$KHEADERS/asm-generic"
if [ -d /usr/include/aarch64-linux-gnu/asm ]; then
    ln -sf /usr/include/aarch64-linux-gnu/asm "$KHEADERS/asm"
elif [ -d /usr/include/asm ]; then
    ln -sf /usr/include/asm "$KHEADERS/asm"
fi

FASTSOCK_DIR="$WORK_DIR/fastsock"
rm -rf "$FASTSOCK_DIR"
git clone --depth 1 "$FASTSOCK_REPO" "$FASTSOCK_DIR"
musl-gcc -std=c11 -O3 -Wall -Wextra -Werror -D_GNU_SOURCE -static \
    -idirafter "$KHEADERS" \
    "$FASTSOCK_DIR"/src/main.c \
    "$FASTSOCK_DIR"/src/addr.c \
    "$FASTSOCK_DIR"/src/config.c \
    "$FASTSOCK_DIR"/src/engine.c \
    "$FASTSOCK_DIR"/src/shm_ring.c \
    "$FASTSOCK_DIR"/src/poller_linux.c \
    "$FASTSOCK_DIR"/src/poller_epoll.c \
    "$FASTSOCK_DIR"/src/poller_iouring.c \
    -o "$ROOT/usr/local/bin/orb-sockd"
chmod 0755 "$ROOT/usr/local/bin/orb-sockd"

musl-gcc -O2 -Wall -Wextra -Werror -std=gnu11 -static \
    -idirafter "$KHEADERS" \
    -o "$ROOT/sbin/guest-ctl" "$SCRIPT_DIR/guest-ctl.c"
chmod 0755 "$ROOT/sbin/guest-ctl"

# Verify static linkage (no glibc dependency inside Alpine rootfs!)
file "$ROOT/usr/local/bin/orb-sockd" "$ROOT/sbin/guest-ctl"

# Install immutable PID 1 guest-init
install -m 0755 "$SCRIPT_DIR/guest-init" "$ROOT/sbin/krundock-init"

# Build tiny initramfs (~1.2 MiB): busybox.static + initramfs-init ONLY
cp "$ROOT/bin/busybox.static" "$INITRD/bin/busybox"
chmod 0755 "$INITRD/bin/busybox"
for applets in sh mount umount mkdir sleep dd switch_root ls cat printf; do
    ln -sf busybox "$INITRD/bin/$applets"
done
install -m 0755 "$SCRIPT_DIR/initramfs-init" "$INITRD/init"

# Strip ALL package manager traces, docs, caches from immutable rootfs!
echo ">>> [6/6] Stripping package manager (apk) and packing initramfs.cpio.zst + rootfs.squashfs..."
rm -rf \
    "$ROOT/sbin/apk" \
    "$ROOT/lib/apk" \
    "$ROOT/etc/apk" \
    "$ROOT/var/cache/apk" \
    "$ROOT/var/lib/apk" \
    "$ROOT/usr/share/man" \
    "$ROOT/usr/share/doc" \
    "$ROOT/usr/share/info" \
    "$ROOT/tmp/"* \
    "$ROOT/etc/resolv.conf" \
    "$ROOT/bin/busybox.static"

# Ensure mountpoints exist in read-only rootfs
mkdir -p "$ROOT"/{proc,sys,dev,run,tmp,var/log,var/lib/docker,run/orb-dax,etc/docker}

# Pack initramfs.cpio.zst
(
    cd "$INITRD"
    find . -print0 | cpio --null -ov --format=newc 2>/dev/null | zstd -19 -T0 -o "$OUT_DIR/initramfs.cpio.zst"
)

# Pack immutable rootfs.squashfs
mksquashfs "$ROOT" "$OUT_DIR/rootfs.squashfs" \
    -comp zstd -Xcompression-level 19 \
    -noappend -all-root -no-exports -no-xattrs

ls -lh "$OUT_DIR/initramfs.cpio.zst" "$OUT_DIR/rootfs.squashfs"
