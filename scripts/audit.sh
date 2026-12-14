#!/usr/bin/env bash
set -euo pipefail

QNX_IP="${QNX_IP:-127.0.0.1}"
QNX_PORT="${QNX_PORT:-2222}"
QNX_KEY="${QNX_KEY:-$HOME/.ssh/id_ed25519}"
QNX_BDF="${QNX_BDF:-0x20}"
SSH_OPTS="-p ${QNX_PORT} -i ${QNX_KEY} -o StrictHostKeyChecking=no -o ConnectTimeout=5"

PASS=0
FAIL=0

pass() { echo "[PASS] $*"; PASS=$((PASS + 1)); }
fail() { echo "[FAIL] $*" >&2; FAIL=$((FAIL + 1)); }

echo "=== 1. Repository & Devpost Hygiene ==="
for f in LICENSE Makefile README.md CODELAB.md include/ivshmem_ring.h qnx/ivshmem_drv.c qnx/ivshmem_client.c qnx/ivshmem_safety.c linux/ivshmem_host.c scripts/run_demo.sh scripts/audit.sh; do
    [ -f "$f" ] && pass "Found required file: $f" || fail "Missing required file: $f"
done

echo "=== 2. Static QNX Low-level Driver Checks ==="
grep -q "pci_device_find" qnx/ivshmem_drv.c && pass "Uses QNX pci_device_find()" || fail "Missing pci_device_find"
grep -q "pci_device_read_ba" qnx/ivshmem_drv.c && pass "Uses QNX pci_device_read_ba()" || fail "Missing pci_device_read_ba"
grep -q "mmap_device_memory" qnx/ivshmem_drv.c && pass "Uses QNX mmap_device_memory()" || fail "Missing mmap_device_memory"
grep -q "resmgr_attach" qnx/ivshmem_drv.c && pass "Exposes /dev/ivshmem0 via resmgr_attach()" || fail "Missing resmgr_attach"
grep -q "DCMD_IVSHMEM_GET_STATS" qnx/ivshmem_drv.c && pass "Implements io_devctl(DCMD_IVSHMEM_GET_STATS)" || fail "Missing io_devctl"
grep -q "SCHED_FIFO" qnx/ivshmem_safety.c && pass "Runs safety supervisor at SCHED_FIFO" || fail "Missing SCHED_FIFO"
grep -q "ivshmem_crc32_lite" qnx/ivshmem_drv.c && pass "Verifies ring message CRC" || fail "Missing CRC verification"

echo "=== 3. Clean Cross-Compile (QNX 8.0 + Linux Host) ==="
command -v qcc >/dev/null 2>&1 || { fail "qcc not in PATH"; exit 1; }
make clean >/dev/null
make >/dev/null
pass "Clean build succeeded (qcc -Wall -Wextra -O2 + gcc -Wall -Wextra -O2)"

echo "=== 4. Live QNX 8.0 QEMU + Linux Shared-Memory Audit ==="
[ -e /dev/shm/qnx_ivshmem ] && pass "Found /dev/shm/qnx_ivshmem on Linux host" || { fail "Missing /dev/shm/qnx_ivshmem (boot QEMU with ivshmem-plain)"; exit 1; }
ssh $SSH_OPTS "root@${QNX_IP}" "uname -a" >/dev/null 2>&1 && pass "Connected to QNX 8.0 target" || { fail "Cannot reach QNX target"; exit 1; }

ssh $SSH_OPTS "root@${QNX_IP}" "slay -f -s KILL ivshmem_drv ivshmem_client ivshmem_safety 2>/dev/null || true; rm -f /tmp/ivshmem_drv /tmp/ivshmem_client /tmp/ivshmem_safety /tmp/ivshmem_audit.kev"
scp -P "${QNX_PORT}" -i "${QNX_KEY}" -o StrictHostKeyChecking=no \
    build/qnx/ivshmem_drv build/qnx/ivshmem_client build/qnx/ivshmem_safety "root@${QNX_IP}:/tmp/" >/dev/null
pass "Deployed QNX driver, client, and safety supervisor to /tmp/"

ssh $SSH_OPTS "root@${QNX_IP}" "/tmp/ivshmem_drv </dev/null >/tmp/ivshmem_drv.log 2>&1 &"
sleep 1

CTL_OUT=$(ssh $SSH_OPTS "root@${QNX_IP}" "cat /dev/ivshmem0_ctl")
echo "$CTL_OUT" | grep -q "bdf=${QNX_BDF}" && pass "Driver enumerated ivshmem PCI device (bdf=${QNX_BDF})" || fail "PCI enumeration check failed: $CTL_OUT"
echo "$CTL_OUT" | grep -q "size=0x100000" && pass "Driver mapped 1 MB BAR2 shared memory" || fail "BAR2 size check failed: $CTL_OUT"

echo "--- Test A: POSIX /dev/ivshmem0 Resource Manager bidirectional echo (5 msgs) ---"
ssh $SSH_OPTS "root@${QNX_IP}" "/tmp/ivshmem_client 5 </dev/null >/tmp/ivshmem_cli.log 2>&1 &"
sleep 0.2
DEMO_OUT=$(./build/linux/ivshmem_host demo 5)
sleep 0.3
echo "$DEMO_OUT" | grep -q "crc_ok=1" && pass "POSIX /dev/ivshmem0 Linux<->QNX round-trip verified (crc_ok=1)" || fail "POSIX demo failed"

echo "--- Test B: 100,000-msg zero-copy throughput blast (Linux -> QNX) ---"
ssh $SSH_OPTS "root@${QNX_IP}" "echo reset_stats > /dev/ivshmem0_ctl && echo mode=sink > /dev/ivshmem0_ctl"
BLAST_OUT=$(./build/linux/ivshmem_host blast 100000)
echo "$BLAST_OUT"
CTL_BLAST=$(ssh $SSH_OPTS "root@${QNX_IP}" "cat /dev/ivshmem0_ctl")
echo "$CTL_BLAST"
echo "$CTL_BLAST" | grep -q "rx_ok=100000 rx_bad_crc=0" && pass "100,000 msgs received on QNX 8.0 with 0 CRC errors" || fail "100k blast verification failed"

echo "--- Test C: 10,000-msg Linux <-> QNX <-> Linux RTT latency ---"
ssh $SSH_OPTS "root@${QNX_IP}" "echo reset_stats > /dev/ivshmem0_ctl && echo mode=echo > /dev/ivshmem0_ctl"
RTT_OUT=$(./build/linux/ivshmem_host rtt 10000)
echo "$RTT_OUT"
echo "$RTT_OUT" | grep -q "samples=10000" && pass "10,000-sample RTT latency benchmark passed" || fail "RTT benchmark failed"

echo "--- Test D: Mixed-Criticality Fault Isolation (Linux SIGSTOP + Bad CRC -> QNX SAFE_STOP) ---"
ssh $SSH_OPTS "root@${QNX_IP}" "echo mode=resmgr > /dev/ivshmem0_ctl"
./build/linux/ivshmem_host planner 80 </dev/null >/tmp/audit_planner.log 2>&1 &
PLANNER_PID=$!
./build/linux/ivshmem_host actuator 1800 </dev/null >/tmp/audit_actuator.log 2>&1 &
ACTUATOR_PID=$!
ssh $SSH_OPTS "root@${QNX_IP}" "/tmp/ivshmem_safety 1400 </dev/null >/tmp/audit_safety.log 2>&1 &"
sleep 0.25
kill -STOP "$PLANNER_PID"
sleep 0.20
kill -CONT "$PLANNER_PID"
sleep 0.25
./build/linux/ivshmem_host corrupt >/dev/null
wait "$PLANNER_PID" || true
wait "$ACTUATOR_PID" || fail "Simulated controller rejected a QNX safety command"
sleep 0.6
SAFETY_LOG=$(ssh $SSH_OPTS "root@${QNX_IP}" "cat /tmp/audit_safety.log")
ACTUATOR_LOG=$(cat /tmp/audit_actuator.log)
echo "$SAFETY_LOG"
echo "$ACTUATOR_LOG"
echo "$SAFETY_LOG" | grep -q "devctl BAR2=" && pass "Safety supervisor verified BAR2 via io_devctl()" || fail "devctl check failed"
echo "$SAFETY_LOG" | grep -q "LINUX_HEARTBEAT_TIMEOUT" && pass "QNX detected Linux SIGSTOP heartbeat timeout" || fail "Heartbeat timeout detection failed"
echo "$SAFETY_LOG" | grep -q "REJECT_BAD_CRC" && pass "QNX rejected corrupt CRC frame" || fail "Corrupt CRC rejection failed"
echo "$SAFETY_LOG" | grep -q "RECOVERED" && pass "QNX recovered to CRUISE after Linux SIGCONT" || fail "Recovery check failed"
echo "$ACTUATOR_LOG" | grep -q "applied state=SAFE_STOP v_cms=0" && pass "Separate simulated controller applied zero-speed SAFE_STOP" || fail "Controller did not apply SAFE_STOP output"
echo "$ACTUATOR_LOG" | grep -q "applied state=CRUISE v_cms=150" && pass "Separate simulated controller observed CRUISE recovery" || fail "Controller did not observe CRUISE recovery"

echo "--- Test E: QNX 8.0 tracelogger kernel trace capture ---"
ssh $SSH_OPTS "root@${QNX_IP}" "echo mode=resmgr > /dev/ivshmem0_ctl && tracelogger -n 1 -f /tmp/ivshmem_audit.kev && (slay -f ivshmem_drv || true)"
scp -P "${QNX_PORT}" -i "${QNX_KEY}" -o StrictHostKeyChecking=no "root@${QNX_IP}:/tmp/ivshmem_audit.kev" /tmp/ivshmem_audit.kev >/dev/null
EV_COUNT=$(traceprinter -f /tmp/ivshmem_audit.kev -n | wc -l)
[ "$EV_COUNT" -gt 100 ] && pass "Captured & decoded ${EV_COUNT} QNX 8.0 kernel trace events" || fail "tracelogger capture failed"

echo ""
echo "=== AUDIT SUMMARY: PASS=${PASS} FAIL=${FAIL} ==="
[ "$FAIL" -eq 0 ]
