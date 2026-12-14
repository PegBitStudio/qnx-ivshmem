#!/usr/bin/env bash
# Heavy fault-injection / soak test against a running QNX 8.0 QEMU VM. Run: make stress
set -uo pipefail

QNX_IP="${QNX_IP:-127.0.0.1}"; QNX_PORT="${QNX_PORT:-2222}"
QNX_KEY="${QNX_KEY:-$HOME/.ssh/id_ed25519}"
SSH_OPTS="-p ${QNX_PORT} -i ${QNX_KEY} -o StrictHostKeyChecking=no -o ConnectTimeout=5"
Q() { ssh $SSH_OPTS "root@${QNX_IP}" "$@"; }
H=./build/linux/ivshmem_host
PASS=0; FAIL=0
pass() { echo "[PASS] $*"; PASS=$((PASS+1)); }
fail() { echo "[FAIL] $*" >&2; FAIL=$((FAIL+1)); }
stat_of() { Q "cat /dev/ivshmem0_ctl" | tr ' ' '\n' | sed -n "s/^$1=//p"; }
start_drv() { Q "slay -f -s KILL ivshmem_drv 2>/dev/null; /tmp/ivshmem_drv </dev/null >/tmp/ivshmem_drv.log 2>&1 &"; sleep 1; }

make >/dev/null || { echo "build failed"; exit 1; }
Q "slay -f -s KILL ivshmem_drv ivshmem_safety 2>/dev/null; sleep 1; rm -f /tmp/ivshmem_drv /tmp/ivshmem_safety" || true
scp -P "${QNX_PORT}" -i "${QNX_KEY}" -o StrictHostKeyChecking=no \
    build/qnx/ivshmem_drv build/qnx/ivshmem_safety "root@${QNX_IP}:/tmp/" >/dev/null || { echo "deploy failed"; exit 1; }
start_drv

echo "=== S1. Echo integrity: 200,000 pipelined msgs, exact byte-for-byte check ==="
Q "echo reset_stats > /dev/ivshmem0_ctl; echo mode=echo > /dev/ivshmem0_ctl"
OUT=$($H verify 200000 2>&1); echo "$OUT" | tail -2
echo "$OUT" | grep -q "VERIFY msgs=200000 mismatches=0" && pass "200k echoes matched exactly (wraps ring ~49x)" || fail "echo integrity"

echo "=== S2. Fuzz: ~25% bit-flipped / oversize frames in sink mode, exact accounting ==="
Q "echo mode=sink > /dev/ivshmem0_ctl; echo reset_stats > /dev/ivshmem0_ctl"
OUT=$($H fuzz 200000 2>&1); echo "$OUT"
GOOD=$(echo "$OUT" | sed -n 's/.*good=\([0-9]*\).*/\1/p'); BAD=$(echo "$OUT" | sed -n 's/.*bad=\([0-9]*\).*/\1/p')
sleep 0.3
RX=$(stat_of rx_ok); RB=$(stat_of rx_bad_crc)
echo "QNX: rx_ok=$RX rx_bad_crc=$RB (expected $GOOD / $BAD)"
{ [ "$RX" = "$GOOD" ] && [ "$RB" = "$BAD" ]; } && pass "every good frame accepted, every corrupt frame rejected" || fail "fuzz accounting"

echo "=== S3. Hostile peer: absurd head/tail indices, driver must survive and resync ==="
Q "echo reset_stats > /dev/ivshmem0_ctl"
$H hostile
PH=$(stat_of rx_bad_crc); PO=$(stat_of rx_ok)
echo "phantom messages processed from corrupt indices: ok=$PO bad=$PH (a resyncing driver counts only a handful)"
{ [ "$PO" = 0 ] && [ "$PH" -le 10 ]; } && pass "driver resynced instead of consuming phantom slots" || fail "driver processed $PH phantom slots from corrupt indices"
Q "cat /dev/ivshmem0_ctl" >/dev/null && Q "pidin -f an" | grep -q ivshmem_drv && pass "driver alive and responsive after hostile indices" || fail "driver died/hung"
Q "echo mode=echo > /dev/ivshmem0_ctl"
$H verify 5000 2>&1 | grep -q "mismatches=0" && pass "traffic works again after hostile indices" || fail "no recovery after hostile indices"

echo "=== S4. Mode flipping (sink <-> resmgr) while 300,000 msgs are in flight ==="
Q "echo mode=sink > /dev/ivshmem0_ctl; echo reset_stats > /dev/ivshmem0_ctl"
$H blast 300000 >/tmp/stress_blast.log 2>&1 &
BP=$!
for i in $(seq 1 30); do
    Q "echo mode=resmgr > /dev/ivshmem0_ctl; echo mode=sink > /dev/ivshmem0_ctl" || true
done
Q "echo mode=sink > /dev/ivshmem0_ctl"
wait "$BP"; BRC=$?
sleep 0.3
RX=$(stat_of rx_ok)
echo "blast rc=$BRC rx_ok=$RX"
{ [ "$BRC" = 0 ] && [ "$RX" = 300000 ]; } && pass "no message lost across 30 mode flips" || fail "messages lost or blast stalled"

echo "=== S5. Watchdog statistics: 20 SIGSTOP/SIGCONT cycles ==="
Q "echo mode=resmgr > /dev/ivshmem0_ctl"
$H planner 1200 </dev/null >/dev/null 2>&1 &
PP=$!
Q "/tmp/ivshmem_safety 12500 </dev/null >/tmp/stress_safety.log 2>&1 &"
sleep 0.5
for i in $(seq 1 20); do kill -STOP "$PP"; sleep 0.1; kill -CONT "$PP"; sleep 0.4; done
wait "$PP" || true
sleep 4.5
LOG=$(Q "cat /tmp/stress_safety.log")
TO=$(echo "$LOG" | grep -c "LINUX_HEARTBEAT_TIMEOUT")
REC=$(echo "$LOG" | grep -c "RECOVERED")
MAXAGE=$(echo "$LOG" | sed -n 's/.*HEARTBEAT_TIMEOUT (\([0-9]*\)ms.*/\1/p' | sort -n | tail -1)
echo "timeouts=$TO recoveries=$REC max_detect_age=${MAXAGE:-n/a}ms"
[ "$TO" -ge 20 ] && pass "all 20 freezes detected" || fail "missed freezes ($TO/20)"
[ "$REC" -ge 20 ] && pass "all 20 recoveries observed" || fail "missed recoveries ($REC/20)"
[ -n "$MAXAGE" ] && [ "$MAXAGE" -le 45 ] && pass "worst-case detection ${MAXAGE}ms (<= 45ms)" || fail "detection too slow: ${MAXAGE:-none}ms"

echo "=== S6. Driver killed with SIGKILL mid-traffic, restarted, stale state must not leak ==="
Q "echo mode=sink > /dev/ivshmem0_ctl"
$H blast 50000 >/dev/null 2>&1 &
sleep 0.01
Q "slay -f -s KILL ivshmem_drv"; wait || true
start_drv
Q "echo mode=echo > /dev/ivshmem0_ctl"
$H verify 20000 2>&1 | grep -q "mismatches=0" && pass "clean traffic after driver crash + restart" || fail "stale state after restart"

echo "=== S7. Soak: 2,000,000 msgs, exact count ==="
Q "echo mode=sink > /dev/ivshmem0_ctl; echo reset_stats > /dev/ivshmem0_ctl"
$H blast 2000000 | tail -1
sleep 0.3
RX=$(stat_of rx_ok); RB=$(stat_of rx_bad_crc)
{ [ "$RX" = 2000000 ] && [ "$RB" = 0 ]; } && pass "2M msgs, 0 lost, 0 CRC errors" || fail "soak rx_ok=$RX bad=$RB"

echo ""
echo "=== STRESS SUMMARY: PASS=${PASS} FAIL=${FAIL} ==="
Q "slay -f ivshmem_drv ivshmem_safety 2>/dev/null || true"
[ "$FAIL" -eq 0 ]
