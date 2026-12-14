#!/usr/bin/env bash
set -euo pipefail

DISK_IMG="${DISK_IMG:-/root/qnx-vm/output/disk-qemu}"
SHM_PATH="${SHM_PATH:-/dev/shm/qnx_ivshmem}"
SSH_PORT="${SSH_PORT:-2222}"

if [ ! -f "$DISK_IMG" ]; then
    echo "Error: QNX disk image not found at $DISK_IMG" >&2
    exit 1
fi

echo "Booting QNX 8.0 QEMU with ivshmem-plain ($SHM_PATH, SSH -> localhost:$SSH_PORT)..."
exec qemu-system-x86_64 \
    -enable-kvm -cpu host -m 1024 -smp 2 \
    -drive "file=${DISK_IMG},format=raw,if=ide" \
    -netdev "user,id=net0,hostfwd=tcp::${SSH_PORT}-:22" \
    -device virtio-net-pci,netdev=net0 \
    -object "memory-backend-file,size=1M,share=on,id=shm0,mem-path=${SHM_PATH}" \
    -device ivshmem-plain,memdev=shm0 \
    -nographic
