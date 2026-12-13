#!/usr/bin/env bash
set -euo pipefail

QNX_IP="${QNX_IP:-127.0.0.1}"
QNX_PORT="${QNX_PORT:-2222}"
QNX_KEY="${QNX_KEY:-/root/.ssh/id_ed25519}"
SSH_OPTS="-p ${QNX_PORT} -i ${QNX_KEY} -o StrictHostKeyChecking=no"

echo "=== 1. Building QNX 8.0 Driver + Linux Host Bridge ==="
make

echo "=== 2. Deploying to QNX 8.0 QEMU (${QNX_IP}:${QNX_PORT}) ==="
ssh $SSH_OPTS "root@${QNX_IP}" "slay -f -s KILL ivshmem_drv ivshmem_client 2>/dev/null || true; rm -f /tmp/ivshmem_drv /tmp/ivshmem_client"
scp -P "${QNX_PORT}" -i "${QNX_KEY}" -o StrictHostKeyChecking=no \
    build/qnx/ivshmem_drv build/qnx/ivshmem_client "root@${QNX_IP}:/tmp/"

ssh $SSH_OPTS "root@${QNX_IP}" "/tmp/ivshmem_drv </dev/null >/tmp/ivshmem_drv.log 2>&1 &"
sleep 1

echo "=== 3. QNX PCI BAR2 Discovery & Driver Status ==="
ssh $SSH_OPTS "root@${QNX_IP}" "cat /dev/ivshmem0_ctl"

echo "=== 4. POSIX /dev/ivshmem0 Bidirectional Demo (Linux <-> QNX Client) ==="
ssh $SSH_OPTS "root@${QNX_IP}" "/tmp/ivshmem_client 5 </dev/null >/tmp/ivshmem_cli.log 2>&1 &"
sleep 0.2
./build/linux/ivshmem_host demo 5
sleep 0.2
ssh $SSH_OPTS "root@${QNX_IP}" "cat /tmp/ivshmem_cli.log"

echo "=== 5. Zero-Copy Throughput Stress Test (100,000 msgs Linux -> QNX) ==="
ssh $SSH_OPTS "root@${QNX_IP}" "echo reset_stats > /dev/ivshmem0_ctl && echo mode=sink > /dev/ivshmem0_ctl"
./build/linux/ivshmem_host blast 100000
ssh $SSH_OPTS "root@${QNX_IP}" "cat /dev/ivshmem0_ctl"

echo "=== 6. Microsecond Round-Trip Latency (10,000 Linux <-> QNX <-> Linux) ==="
ssh $SSH_OPTS "root@${QNX_IP}" "echo reset_stats > /dev/ivshmem0_ctl && echo mode=echo > /dev/ivshmem0_ctl"
./build/linux/ivshmem_host rtt 10000

echo "=== 7. Clean Shutdown ==="
ssh $SSH_OPTS "root@${QNX_IP}" "slay -f ivshmem_drv; sleep 0.5; cat /tmp/ivshmem_drv.log"
