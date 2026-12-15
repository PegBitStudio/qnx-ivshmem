# Codelab: Mixed-Criticality Linux ↔ QNX 8.0 PCI Shared-Memory Driver & Safety Supervisor

**Target OS:** QNX OS 8.0.0 (`x86_64` QEMU/KVM)  
**Time:** ~30 minutes  
**What you'll learn:**
1. How to enumerate QEMU's `ivshmem-plain` PCI device (`0x1af4:0x1110`) in QNX 8.0 using `libpci`—including why `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)` is required before `pci_device_read_ba()`.
2. How to map PCI `BAR2` physical RAM with `mmap_device_memory()` and expose lock-free SPSC ring buffers via `/dev/ivshmem0` (`read`, `write`, and `devctl`).
3. How to isolate a real-time QNX `SCHED_FIFO` safety supervisor (`ivshmem_safety`) from a freezing (`SIGSTOP`) or corrupting Linux planner over shared memory.
4. How to treat shared memory as **untrusted input**, and how to test that claim with fault injection (`make stress`).
5. How to turn the polling worker into an **interrupt-driven** one with MSI-X on QNX 8.0 -- including four pitfalls that cost real debugging time (Section 7).

---

## 1. Why `ivshmem` + Mixed-Criticality Isolation Matters

Modern robotics and automotive systems pair a **Linux** domain (high-throughput AI/planning) with a **QNX** real-time domain (safety supervision, actuation). Passing telemetry over virtualized TCP/IP adds serialization and network-stack overhead. With QEMU's `ivshmem-plain` PCI device, Linux (`/dev/shm/qnx_ivshmem`) and QNX (`BAR2`) share a contiguous 1 MB region of physical RAM.

Crucially, because QNX runs in its own OS domain:
- If the simulated Linux planner process **freezes** (`kill -STOP`), the QNX supervisor checks a `25 ms` heartbeat threshold and enters the demo's `SAFE_STOP (v=0)` state. The QEMU/KVM audit observed the transition at about `29–31 ms`, including the 5 ms polling interval and scheduling. Three consecutive valid planner frames return the demo to `CRUISE` (a single good frame is not trusted), and a supervisor that never hears from Linux stops after 500 ms. This demo has no physical actuator and makes no hardware safety guarantee.
- If Linux writes a **corrupt CRC**, `ivshmem_drv` returns `EBADMSG` and `ivshmem_safety` rejects it without crashing.

---

## 2. QNX 8.0 PCI Enumeration & BAR2 Mapping (`qnx/ivshmem_drv.c`)

```c
ThreadCtl(_NTO_TCTL_IO_PRIV, 0); /* Required for x86 PCI config-space access */
g_bdf = pci_device_find(0, IVSHMEM_VENDOR_ID, IVSHMEM_DEVICE_ID, PCI_CCODE_ANY);
g_pci_hdl = pci_device_attach(g_bdf, pci_attachFlags_EXCLUSIVE_OWNER, &perr);
pci_device_read_ba(g_pci_hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
```

Once `BAR2` (`1 MB` at `0xfe000000`) is located, `ivshmem_drv` maps it via `mmap_device_memory()` and registers:
- `/dev/ivshmem0`: POSIX `read()`, `write()`, and `devctl(DCMD_IVSHMEM_GET_STATS)`
- `/dev/ivshmem0_ctl`: live stats & mode switch (`resmgr`, `sink`, `echo`)

---

## 3. Running the Lab & Audit

```bash
# 1. Boot QNX 8.0 QEMU with ivshmem-plain (if not already running)
bash scripts/launch_qemu.sh

# 2. Build QNX (qcc) and Linux (gcc) binaries
source ~/qnx800/qnxsdp-env.sh
make

# 3. Run the mixed-criticality demo + throughput/RTT scorecard
bash scripts/run_demo.sh

# 4. Run the 34-check automated audit (including controller output and tracelogger)
make audit
```

---

## 4. The Ring Protocol and Why the Peer Is Untrusted

Each direction is a single-producer/single-consumer ring of 4096 x 64-byte slots (`include/ivshmem_ring.h`). The producer writes the slot, issues a barrier, then publishes `head`; the consumer reads the slot, then publishes `tail`:

```c
g_shm->q2l.slots[idx] = pkt;
__sync_synchronize();          /* slot contents visible before the index */
g_shm->q2l.head = h + 1u;
```

Two rules keep this safe on QNX:

1. **One consumer, one producer per ring.** The driver has three modes (`resmgr`, `sink`, `echo`). In `sink`/`echo` a worker thread consumes the Linux-to-QNX ring, and `echo` also produces on the other ring. A second user (a `read()`/`write()` on `/dev/ivshmem0`) would be a second consumer/producer, so those handlers return `EBUSY` unless the driver is in `resmgr` mode.
2. **Never trust `head`, `tail`, `len` or `crc` from Linux.** Linux can freeze or be compromised -- the whole point of the design. The driver checks `len <= IVSHMEM_PAYLOAD_MAX`, verifies a standard CRC-32 (`ivshmem_crc32_lite`), and resyncs if the indices are impossible:

```c
if ((uint32_t)(h - t) > IVSHMEM_RING_CAP) {   /* corrupt indices from the peer */
    g_rx_bad_crc++;
    g_shm->l2q.tail = h;                      /* drop everything, do not chew phantom slots */
    continue;
}
```

This check was added because the stress test found that, without it, a peer leaving `head` far ahead of `tail` made the driver process hundreds of thousands of phantom messages.

---

## 5. The Safety Supervisor State Machine (`qnx/ivshmem_safety.c`)

`ivshmem_safety` runs at `SCHED_FIFO` priority 20 and **refuses to start** if the scheduling policy cannot be verified with `sched_getscheduler()` -- a "real-time" supervisor that silently runs at normal priority proves nothing. States:

| State | Entered when | Leaves when |
|---|---|---|
| `INIT` | start | first valid frame -> `CRUISE`, or 500 ms with no frame -> `SAFE_STOP` |
| `CRUISE` | valid frame | no valid frame for 25 ms -> `SAFE_STOP` |
| `SAFE_STOP` | heartbeat timeout, `EBADMSG`, or startup timeout | 3 consecutive valid frames -> `CRUISE` |

It writes a command frame (`state=CRUISE;v_cms=<speed>` for each valid planner frame, `state=SAFE_STOP;v_cms=0` on every stop) into the QNX-to-Linux ring, where a separate simulated controller (`ivshmem_host actuator`) validates and applies it. Keeping the *decision* (QNX) and the *consumer of the decision* (Linux process) separate is what makes the demo honest.

---

## 6. Testing It Properly

```bash
make test     # host only: CRC-32 vectors + struct layout (also runs in GitHub Actions)
make audit    # 34 checks against the live QNX VM
make stress   # 11 fault-injection / soak checks against the live QNX VM
```

`make stress` is worth reading as an example of testing a driver against a hostile peer:

- **Exact accounting, not "no crash".** The fuzz run flips one random bit in ~25 % of 200,000 frames. CRC-32 detects every single-bit error, so QNX must report *exactly* the number of good and bad frames the sender produced -- any mismatch is a bug.
- **A test must be able to fail.** The hostile-index check first "passed" against the buggy driver because the driver merely survived. Counting phantom messages (`rx_bad_crc` must stay under 10) made it fail on the old driver and pass on the fixed one. Run a *negative control* whenever you add a check.
- **Statistics for timing claims.** The watchdog is exercised 20 times and the worst detection time is asserted (`<= 45 ms`), instead of trusting one lucky run.

---

## 7. Optional: Interrupt-Driven Wake-Up with MSI-X (QNX 8.0)

The default worker spins on the ring (lowest latency, ~99 % of a core when idle). With QEMU's `ivshmem-doorbell` device the worker can sleep and be woken by an interrupt. Build and test it with:

```bash
make clean && make DOORBELL=1
bash scripts/launch_qemu_doorbell_test.sh     # private disk copy, SSH port 2223
bash scripts/doorbell_test.sh                 # 7 self-checking tests
```

Result on QNX 8.0 / QEMU 8.2: idle wake-up 0.2-2.5 ms, idle CPU 0 %, no message loss over 1,000,000 messages. The lost-wake-up race is avoided with a flag handshake: the consumer sets `qnx_sleeping=1`, issues a barrier, **re-checks the ring**, and only then waits; the producer publishes `head`, issues a barrier, and rings the doorbell only if `qnx_sleeping` is set. A 100 ms timeout on `InterruptWait` is a safety net.

Four pitfalls on the way (all of them silent -- the symptom was only "the interrupt never arrives"):

1. **Legacy INTx is not routed.** `pci_device_read_irq()` returned IRQ `0` (`pci-tool -vvv` shows `Interrupt 0 on IRQ 0`, even for the IDE controller). The device also offers **MSI-X**; use that.
2. **Capability modules need a search path.** `pci_device_read_cap()` returns `PCI_ERR_NO_MODULE` (420) until `PCI_CAP_MODULE_DIR` points at the directory holding `pci_cap-0x11.so` (`/proc/boot` on this image).
3. **Initialize `pci_cap_t cap = NULL;`.** With an uninitialized pointer the driver segfaulted inside the PCI library with no message.
4. **Enabling MSI-X leaves the vector masked.** After `pci_device_cfg_cap_enable()` call `cap_msix_unmask_irq_entry(hdl, cap, 0)` and `cap_msix_unmask_irq_all()` (`PCI_ERR_EALREADY` is fine). Without this, even a self-ring from the Doorbell register never delivered an interrupt.

```c
cap_msix_set_nirq(g_pci_hdl, cap, 1);
pci_device_cfg_cap_enable(g_pci_hdl, pci_reqType_e_UNSPECIFIED, cap);
cap_msix_unmask_irq_entry(g_pci_hdl, cap, 0);
pci_device_read_irq(g_pci_hdl, &nirq, irq);            /* irq[0] == 259 here */
iid = InterruptAttachEvent(irq[0], &ev, _NTO_INTR_FLAGS_TRK_MSK);
/* worker loop: InterruptWait(); InterruptUnmask(irq[0], iid); */
```

Note that `InterruptAttachEvent()` delivers to the *attaching* thread, so the worker thread (not `main`) must call it, after its own `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)`.

---

## 8. Limits

This is a QEMU prototype: timing numbers come from QEMU/KVM, not hardware, the "actuator" is a Linux process, and the doorbell path needs an `ivshmem-server` (a minimal Python stand-in is in `scripts/ivshmem_server.py`). It demonstrates the isolation pattern, not a certified safety function.
