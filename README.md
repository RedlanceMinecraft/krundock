# krundock

Ultra-lightweight, immutable Linux 7.x Docker VM runtime for macOS Apple Silicon.

Replaces Docker Desktop and Lima with a LinuxKit-style read-only guest image booted directly via [`libkrun`](https://github.com/RedlanceMinecraft/libkrun) (`krun_set_kernel`) and bridged over zero-copy `virtio-fs` DAX via [`fastsock`](https://github.com/RedlanceMinecraft/fastsock).

## Design

- **Direct Linux 7.3+ kernel boot (`Image.zst` + `initramfs.cpio.zst`)** — no EFI, no GRUB, no `systemd`, no `cloud-init`, no `sshd`, no package manager (`apk`/`apt`) inside the VM.
- **Immutable `rootfs.squashfs`** — volatile `tmpfs` overlay on top of read-only squashfs; persistent container data lives strictly on a separate sparse `docker-data.raw` disk mounted at `/var/lib/docker`.
- **True 1.0× host memory footprint** — uses `libkrun` `MODE_REPLACE` balloon free-page reporting + atomic Stage-1 PTE scrubbing, plus guest `zram` (`zstd`) and cold page-cache reclamation.
- **Zero-copy `dax://` networking (`orb-sockd`)** — macOS `kqueue` ↔ Linux `io_uring` over a 64 MiB `virtio-fs` DAX shared-memory window with `vsock` doorbells (no gRPC/Lima 2048-stream ceiling). `gvproxy` is used strictly for outbound VM internet/DNS.
- **`io_uring` enabled inside Docker containers** — ships an `io_uring`-enabled Docker seccomp profile so Netty `io_uring` workloads work out of the box without `--privileged`.
- **Built-in `vsock:17441` control channel** — `krundock status`, `krundock exec`, `krundock reclaim`, and graceful `krundock stop` (cleanly stops `dockerd` before `poweroff`) without running `sshd`.

## Measured Benchmarks (Apple M4 Pro, macOS, Linux 7.3.7 + Docker 29.10.1)

| Metric | Measured Result |
| --- | --- |
| Full VM image size (`Image.zst` + `initramfs` + `rootfs.squashfs`) | **83 MiB** (`15 MiB` + `587 KiB` + `68 MiB`) |
| Cold boot to ready `dockerd` + `dax://` | **967 ms** (no EFI/GRUB/systemd) |
| Cross-VM `dax://` (`kqueue` ↔ `io_uring`) into Docker `-p 25566:25566` (4,000 persistent + 6,000 churn) | **1,157,932 conn/min**, `p50=0.81 ms`, `p99=1.40 ms`, **0 errors**, **4,000/4,000** survived |
| Bridge RAM (`orb-sockd` host + guest after 10,000 streams) | **7.9 MiB** combined (`2.5 MiB` macOS + `5.4 MiB` Linux) |
| `io_uring_setup()` inside unprivileged Docker container | **Pass (`fd=3, errno=0`)** |
| Host `phys_footprint` reclaim (`1.5 GiB` anon + `1.0 GiB` cache → freed) | `3,647.6 MiB` peak → **`683.8 MiB`** (`-2,964 MiB` returned to macOS) |

## Quick Start

```bash
# Build host binary (links against RedlanceMinecraft/libkrun)
make

# Start VM (4 vCPU, 4 GiB RAM, publish ports over dax://)
./krundock start --cpus 4 --memory 4096 --image-dir ./vm-images -p 25566 -p 8443

# Use Docker CLI
export DOCKER_HOST=unix:///tmp/krundock-$(id -u)/docker.sock
docker info

# Inspect real macOS phys_footprint, exec inside VM, or stop cleanly
./krundock status
./krundock exec uname -a
./krundock stop
```
