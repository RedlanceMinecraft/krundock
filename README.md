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
