#!/usr/bin/env bash
set -euo pipefail

OUT_DIR="${1:-$(pwd)/out}"
WORK_DIR="${WORK_DIR:-$(pwd)/build-kernel}"
KERNEL_VERSION="${KERNEL_VERSION:-}"

mkdir -p "$OUT_DIR" "$WORK_DIR"

if [ -z "$KERNEL_VERSION" ]; then
    echo ">>> Resolving latest stable Linux kernel from kernel.org..."
    KERNEL_VERSION=$(python3 - <<'PY'
import json, urllib.request
with urllib.request.urlopen("https://www.kernel.org/releases.json", timeout=30) as r:
    data = json.load(r)
for rel in data["releases"]:
    if rel.get("moniker") == "stable":
        print(rel["version"])
        break
PY
)
fi

MAJOR="${KERNEL_VERSION%%.*}"
TARBALL="linux-${KERNEL_VERSION}.tar.xz"
URL="https://cdn.kernel.org/pub/linux/kernel/v${MAJOR}.x/${TARBALL}"

echo ">>> Building minimal arm64 kernel Linux ${KERNEL_VERSION}"
echo ">>> URL: ${URL}"

cd "$WORK_DIR"
if [ ! -f "$TARBALL" ]; then
    curl -fL --retry 3 -o "${TARBALL}.tmp" "$URL"
    mv "${TARBALL}.tmp" "$TARBALL"
fi

SRC_DIR="$WORK_DIR/linux-${KERNEL_VERSION}"
if [ ! -d "$SRC_DIR" ]; then
    tar -xf "$TARBALL"
fi

cd "$SRC_DIR"

make ARCH=arm64 defconfig

# Disable loadable modules and heavy hardware subsystems unused in a microVM.
# Everything required by Docker, virtio, DAX, io_uring, and zram is built-in (=y).
./scripts/config \
    --disable MODULES \
    --disable DRM \
    --disable SOUND \
    --disable WLAN \
    --disable WIRELESS \
    --disable BT \
    --disable USB_SUPPORT \
    --disable MEDIA_SUPPORT \
    --disable INFINIBAND \
    --disable ATA \
    --disable NVME_CORE \
    --disable MTD \
    --disable MMC \
    --disable NFC \
    --disable CAN \
    --disable HID_SUPPORT \
    --disable INPUT_TOUCHSCREEN \
    --disable INPUT_JOYSTICK \
    --disable INPUT_TABLET \
    --disable DEBUG_INFO \
    --disable DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
    --disable DEBUG_INFO_BTF \
    --disable KVM \
    --disable XEN \
    --disable NET_VENDOR_AMD \
    --disable NET_VENDOR_BROADCOM \
    --disable NET_VENDOR_INTEL \
    --disable NET_VENDOR_MARVELL \
    --disable NET_VENDOR_MELLANOX \
    --disable NET_VENDOR_QUALCOMM \
    --disable NET_VENDOR_REALTEK \
    --disable NET_VENDOR_STMICRO \
    --disable NET_VENDOR_TI \
    --disable STAGING

# Core virtio + Hypervisor.framework / libkrun drivers
./scripts/config \
    --enable VIRTIO \
    --enable VIRTIO_MMIO \
    --enable VIRTIO_MMIO_CMDLINE_DEVICES \
    --enable VIRTIO_PCI \
    --enable VIRTIO_BLK \
    --enable VIRTIO_NET \
    --enable VIRTIO_CONSOLE \
    --enable HVC_DRIVER \
    --enable HW_RANDOM \
    --enable HW_RANDOM_VIRTIO \
    --enable VSOCKETS \
    --enable VIRTIO_VSOCKETS \
    --enable VIRTIO_VSOCKETS_COMMON \
    --enable VIRTIO_BALLOON \
    --enable BALLOON_COMPACTION \
    --enable PAGE_REPORTING \
    --enable COMPACTION \
    --enable TRANSPARENT_HUGEPAGE \
    --enable TRANSPARENT_HUGEPAGE_MADVISE \
    --disable TRANSPARENT_HUGEPAGE_ALWAYS

# virtio-fs + DAX (zero-copy cross-VM shared memory)
./scripts/config \
    --enable MEMORY_HOTPLUG \
    --enable MEMORY_HOTREMOVE \
    --enable ZONE_DEVICE \
    --enable DAX \
    --enable FS_DAX \
    --enable FUSE_FS \
    --enable VIRTIO_FS \
    --enable FUSE_DAX

# io_uring (for orb-sockd and Netty/Java containers)
./scripts/config \
    --enable IO_URING

# zram with zstd compression (cuts host RAM for cold container pages)
./scripts/config \
    --enable SWAP \
    --enable ZSMALLOC \
    --enable CRYPTO_ZSTD \
    --enable ZSTD_COMPRESS \
    --enable ZSTD_DECOMPRESS \
    --enable ZRAM \
    --enable ZRAM_BACKEND_ZSTD \
    --enable ZRAM_DEF_COMP_ZSTD \
    --enable ZRAM_MEMORY_TRACKING

# Filesystems (immutable squashfs root + ext4 Docker data + overlayfs)
./scripts/config \
    --enable BLK_DEV_INITRD \
    --enable RD_ZSTD \
    --enable RD_GZIP \
    --enable EXT4_FS \
    --enable EXT4_FS_POSIX_ACL \
    --enable EXT4_FS_SECURITY \
    --enable OVERLAY_FS \
    --enable SQUASHFS \
    --enable SQUASHFS_ZSTD \
    --enable SQUASHFS_XZ \
    --enable SQUASHFS_LZ4 \
    --enable SQUASHFS_FILE_DIRECT \
    --enable TMPFS \
    --enable TMPFS_POSIX_ACL \
    --enable TMPFS_XATTR \
    --enable PROC_FS \
    --enable SYSFS \
    --enable DEVTMPFS \
    --enable DEVTMPFS_MOUNT \
    --enable BINFMT_ELF \
    --enable BINFMT_SCRIPT \
    --enable BINFMT_MISC \
    --enable AUTOFS_FS

# Containers: namespaces, cgroups v2, seccomp, BPF
./scripts/config \
    --enable NAMESPACES \
    --enable UTS_NS \
    --enable IPC_NS \
    --enable USER_NS \
    --enable PID_NS \
    --enable NET_NS \
    --enable TIME_NS \
    --enable CGROUPS \
    --enable CGROUP_FREEZER \
    --enable CGROUP_PIDS \
    --enable CGROUP_DEVICE \
    --enable CGROUP_CPUACCT \
    --enable CGROUP_SCHED \
    --enable FAIR_GROUP_SCHED \
    --enable CFS_BANDWIDTH \
    --enable MEMCG \
    --enable BLK_CGROUP \
    --enable CGROUP_NET_PRIO \
    --enable CGROUP_NET_CLASSID \
    --enable CPUSETS \
    --enable CGROUP_BPF \
    --enable SECCOMP \
    --enable SECCOMP_FILTER \
    --enable BPF \
    --enable BPF_SYSCALL \
    --enable BPF_JIT \
    --enable POSIX_MQUEUE \
    --enable SYSVIPC \
    --enable EPOLL \
    --enable EVENTFD \
    --enable SIGNALFD \
    --enable TIMERFD \
    --enable INOTIFY_USER \
    --enable FANOTIFY \
    --enable MEMFD_CREATE \
    --enable FUTEX \
    --enable SHMEM \
    --enable KEYS \
    --enable MULTIUSER

# Docker networking: bridge, veth, macvlan, ipvlan, vxlan, nftables, iptables-nft, conntrack, BBR
./scripts/config \
    --enable NET \
    --enable INET \
    --enable IPV6 \
    --enable UNIX \
    --enable PACKET \
    --enable BRIDGE \
    --enable VLAN_8021Q \
    --enable VETH \
    --enable MACVLAN \
    --enable IPVLAN \
    --enable VXLAN \
    --enable TUN \
    --enable DUMMY \
    --enable NETFILTER \
    --enable NETFILTER_ADVANCED \
    --enable BRIDGE_NETFILTER \
    --enable NF_CONNTRACK \
    --enable NF_CONNTRACK_MARK \
    --enable NF_CONNTRACK_EVENTS \
    --enable NF_NAT \
    --enable NF_NAT_MASQUERADE \
    --enable NF_NAT_REDIRECT \
    --enable NF_TABLES \
    --enable NF_TABLES_INET \
    --enable NF_TABLES_IPV4 \
    --enable NF_TABLES_IPV6 \
    --enable NF_TABLES_NETDEV \
    --enable NFT_CT \
    --enable NFT_COUNTER \
    --enable NFT_CONNLIMIT \
    --enable NFT_LOG \
    --enable NFT_LIMIT \
    --enable NFT_MASQ \
    --enable NFT_REDIR \
    --enable NFT_NAT \
    --enable NFT_TUNNEL \
    --enable NFT_REJECT \
    --enable NFT_REJECT_INET \
    --enable NFT_COMPAT \
    --enable NFT_HASH \
    --enable NFT_FIB \
    --enable NFT_FIB_IPV4 \
    --enable NFT_FIB_IPV6 \
    --enable NETFILTER_XTABLES \
    --enable NETFILTER_XT_NAT \
    --enable NETFILTER_XT_MARK \
    --enable NETFILTER_XT_CONNMARK \
    --enable NETFILTER_XT_MATCH_ADDRTYPE \
    --enable NETFILTER_XT_MATCH_COMMENT \
    --enable NETFILTER_XT_MATCH_CONNTRACK \
    --enable NETFILTER_XT_MATCH_IPVS \
    --enable NETFILTER_XT_MATCH_LIMIT \
    --enable NETFILTER_XT_MATCH_MARK \
    --enable NETFILTER_XT_MATCH_MULTIPORT \
    --enable NETFILTER_XT_MATCH_STATE \
    --enable NETFILTER_XT_MATCH_TCPMSS \
    --enable NETFILTER_XT_TARGET_MASQUERADE \
    --enable NETFILTER_XT_TARGET_REDIRECT \
    --enable IP_NF_IPTABLES \
    --enable IP_NF_FILTER \
    --enable IP_NF_NAT \
    --enable IP_NF_TARGET_MASQUERADE \
    --enable IP_NF_MANGLE \
    --enable IP_NF_RAW \
    --enable IP6_NF_IPTABLES \
    --enable IP6_NF_FILTER \
    --enable IP6_NF_NAT \
    --enable IP6_NF_MANGLE \
    --enable IP6_NF_RAW \
    --enable IP_VS \
    --enable IP_VS_RR \
    --enable IP_VS_NFCT \
    --enable IP_VS_PROTO_TCP \
    --enable IP_VS_PROTO_UDP \
    --enable NET_SCHED \
    --enable NET_SCH_FQ \
    --enable TCP_CONG_ADVANCED \
    --enable TCP_CONG_BBR \
    --enable DEFAULT_BBR

make ARCH=arm64 olddefconfig

echo ">>> Verifying critical kernel options..."
REQUIRED_FLAGS=(
    CONFIG_FUSE_DAX=y
    CONFIG_FS_DAX=y
    CONFIG_VIRTIO_FS=y
    CONFIG_IO_URING=y
    CONFIG_ZRAM=y
    CONFIG_ZRAM_BACKEND_ZSTD=y
    CONFIG_VIRTIO_BALLOON=y
    CONFIG_PAGE_REPORTING=y
    CONFIG_VIRTIO_VSOCKETS=y
    CONFIG_VIRTIO_BLK=y
    CONFIG_VIRTIO_NET=y
    CONFIG_VIRTIO_CONSOLE=y
    CONFIG_SQUASHFS=y
    CONFIG_SQUASHFS_ZSTD=y
    CONFIG_OVERLAY_FS=y
    CONFIG_EXT4_FS=y
    CONFIG_NF_TABLES=y
    CONFIG_NFT_COMPAT=y
    CONFIG_NF_NAT=y
    CONFIG_VETH=y
    CONFIG_BRIDGE=y
    CONFIG_CGROUPS=y
    CONFIG_MEMCG=y
    CONFIG_SECCOMP_FILTER=y
)

MISSING=0
for flag in "${REQUIRED_FLAGS[@]}"; do
    if ! grep -qx "$flag" .config; then
        echo "ERROR: missing required kernel option: $flag" >&2
        grep -E "^#? ?${flag%%=*}[= ]" .config || true
        MISSING=1
    fi
done
if [ "$MISSING" -ne 0 ]; then
    exit 1
fi
echo ">>> All ${#REQUIRED_FLAGS[@]} critical kernel options verified!"

NPROC="$(nproc)"
echo ">>> Compiling arch/arm64/boot/Image with -j${NPROC}..."
make ARCH=arm64 -j"${NPROC}" Image

echo ">>> Compressing Image -> Image.zst..."
zstd -19 -T0 -f -o "$OUT_DIR/Image.zst" arch/arm64/boot/Image
cp .config "$OUT_DIR/kernel.config"
printf '%s\n' "$KERNEL_VERSION" > "$OUT_DIR/kernel.version"

ls -lh arch/arm64/boot/Image "$OUT_DIR/Image.zst"
