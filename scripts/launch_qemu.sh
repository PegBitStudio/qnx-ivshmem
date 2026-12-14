#!/usr/bin/env bash
set -euo pipefail

DISK_IMG="${DISK_IMG:-/root/qnx-vm/output/disk-qemu}"
SHM_PATH="${SHM_PATH:-/dev/shm/qnx_ivshmem}"
SSH_PORT="${SSH_PORT:-2222}"

if [ ! -f "$DISK_IMG" ]; then
    echo "Error: QNX disk image not found at $DISK_IMG" >&2
    exit 1
fi

if [ "${DOORBELL:-0}" = "1" ]; then
    SOCK="${IVSHMEM_SOCK:-/tmp/ivshmem_socket}"
    command -v ivshmem-server >/dev/null || { echo "ivshmem-server not found" >&2; exit 1; }
    ivshmem-server -F -S "$SOCK" -l 1M -n 1 &
    SRV=$!
    trap 'kill $SRV 2>/dev/null' EXIT
    sleep 0.5
    echo "Booting QNX 8.0 QEMU with ivshmem-doorbell (INTx unless guest enables MSI-X, socket $SOCK); run host with IVSHMEM_SOCK=$SOCK"
    qemu-system-x86_64 \
        -enable-kvm -cpu host -m 1024 -smp 2 \
        -drive "file=${DISK_IMG},format=raw,if=ide" \
        -netdev "user,id=net0,hostfwd=tcp::${SSH_PORT}-:22" \
        -device virtio-net-pci,netdev=net0 \
        -chardev "socket,path=${SOCK},id=ivs" \
        -device ivshmem-doorbell,chardev=ivs,vectors=1 \
        -nographic
    exit $?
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
