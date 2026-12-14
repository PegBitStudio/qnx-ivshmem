#!/usr/bin/env bash
# Self-checking test for the doorbell build. Needs: make DOORBELL=1, a VM booted with
# scripts/launch_qemu_doorbell_test.sh (SSH port 2223) and the server socket on this host.
set -uo pipefail
QNX_IP="${QNX_IP:-127.0.0.1}"; QNX_PORT="${QNX_PORT:-2223}"
QNX_KEY="${QNX_KEY:-$HOME/.ssh/id_ed25519}"
export IVSHMEM_SOCK="${IVSHMEM_SOCK:-/tmp/ivshmem_db.sock}"
SSHO="-p ${QNX_PORT} -i ${QNX_KEY} -o StrictHostKeyChecking=no -o ConnectTimeout=5"
Q() { ssh -n $SSHO "root@${QNX_IP}" "$@"; }
H=./build/linux/ivshmem_host
PASS=0; FAIL=0
pass() { echo "[PASS] $*"; PASS=$((PASS+1)); }
fail() { echo "[FAIL] $*" >&2; FAIL=$((FAIL+1)); }

Q "slay -f -s KILL ivshmem_drv 2>/dev/null; sleep 1; rm -f /tmp/ivshmem_drv"
scp -q -P "${QNX_PORT}" -i "${QNX_KEY}" -o StrictHostKeyChecking=no build/qnx/ivshmem_drv "root@${QNX_IP}:/tmp/" || { echo "deploy failed"; exit 1; }
Q "/tmp/ivshmem_drv </dev/null >/tmp/drv.log 2>&1 & sleep 1.5"
Q "cat /tmp/drv.log" | grep -q "doorbell ENABLED" && pass "driver enabled MSI-X doorbell" || fail "doorbell not enabled (is this the DOORBELL=1 build?)"

Q "echo mode=sink > /dev/ivshmem0_ctl"; sleep 1
LAT=$(for i in $(seq 1 30); do $H blast 1 2>&1 | sed -n 's/.*elapsed_ms=\([0-9.]*\).*/\1/p'; sleep 0.25; done | sort -n)
MAXL=$(echo "$LAT" | tail -1); MED=$(echo "$LAT" | sed -n 15p)
echo "wake latency over 30 idle wake-ups: median=${MED}ms max=${MAXL}ms"
awk -v m="$MAXL" 'BEGIN{exit !(m < 20)}' && pass "every idle wake-up < 20 ms (no fall-back to the 100 ms timer)" || fail "slow wake-up: max ${MAXL}ms"

MUTED=$(IVSHMEM_NORING=1 $H blast 1 2>&1 | sed -n 's/.*elapsed_ms=\([0-9.]*\).*/\1/p')
awk -v m="$MUTED" 'BEGIN{exit !(m > 5)}' && pass "control: without the doorbell the wake-up is slow (${MUTED}ms)" || fail "control failed (${MUTED}ms): worker not actually sleeping?"

CPU=$(Q "hogs -i 2 2>&1 | grep ivshmem" | tail -1 | awk '{print $4}' | tr -d '%')
[ -n "$CPU" ] && [ "$CPU" -le 5 ] && pass "idle CPU ${CPU}% (polling driver uses ~50%)" || fail "idle CPU ${CPU:-?}%"

Q "echo mode=echo > /dev/ivshmem0_ctl"; sleep 0.5
$H verify 50000 2>&1 | grep -q "mismatches=0" && pass "50,000 echoes exact" || fail "echo mismatch"
Q "echo mode=sink > /dev/ivshmem0_ctl; echo reset_stats > /dev/ivshmem0_ctl"
$H blast 1000000 >/dev/null 2>&1; sleep 0.3
Q "cat /dev/ivshmem0_ctl" | grep -q "rx_ok=1000000 rx_bad_crc=0" && pass "1,000,000 messages, none lost" || fail "message loss"

Q "slay -f ivshmem_drv; sleep 1"
W=$(Q "cat /tmp/drv.log" | sed -n 's/.*interrupt=\([0-9]*\).*/\1/p')
[ -n "$W" ] && [ "$W" -gt 0 ] && pass "interrupt wake-ups recorded: $W" || fail "no interrupt wake-ups recorded"
echo "=== DOORBELL SUMMARY: PASS=${PASS} FAIL=${FAIL} ==="
[ "$FAIL" -eq 0 ]
