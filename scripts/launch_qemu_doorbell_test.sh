#!/usr/bin/env bash
# Throwaway doorbell VM on SSH port 2223 using a private copy of the disk image (the original is untouched).
set -euo pipefail
BASE="${DISK_IMG:-/root/qnx-vm/output/disk-qemu}"; SOCK=/tmp/ivshmem_db.sock; SSH_PORT="${SSH_PORT:-2223}"
cp --reflink=auto "$BASE" /tmp/db-disk.img
python3 "$(dirname "$0")/ivshmem_server.py" "$SOCK" 1048576 1 >/tmp/ivshmem_server.log 2>&1 &
echo $! > /tmp/db-server.pid; sleep 0.5
exec qemu-system-x86_64 -enable-kvm -cpu host -m 1024 -smp 2 \
  -drive file=/tmp/db-disk.img,format=raw,if=ide \
  -netdev "user,id=net0,hostfwd=tcp::${SSH_PORT}-:22" -device virtio-net-pci,netdev=net0 \
  -chardev "socket,path=${SOCK},id=ivs" -device ivshmem-doorbell,chardev=ivs,vectors=1 \
  -nographic
