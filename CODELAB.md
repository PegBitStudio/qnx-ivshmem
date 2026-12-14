# Codelab: Mixed-Criticality Linux ↔ QNX 8.0 PCI Shared-Memory Driver & Safety Supervisor

**Target OS:** QNX OS 8.0.0 (`x86_64` QEMU/KVM)  
**Time:** ~15 minutes  
**What you'll learn:**
1. How to enumerate QEMU's `ivshmem-plain` PCI device (`0x1af4:0x1110`) in QNX 8.0 using `libpci`—including why `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)` is required before `pci_device_read_ba()`.
2. How to map PCI `BAR2` physical RAM with `mmap_device_memory()` and expose lock-free SPSC ring buffers via `/dev/ivshmem0` (`read`, `write`, and `devctl`).
3. How to isolate a real-time QNX `SCHED_FIFO` safety supervisor (`ivshmem_safety`) from a freezing (`SIGSTOP`) or corrupting Linux planner over shared memory.

---

## 1. Why `ivshmem` + Mixed-Criticality Isolation Matters

Modern robotics and automotive systems pair a **Linux** domain (high-throughput AI/planning) with a **QNX** real-time domain (safety supervision, actuation). Passing telemetry over virtualized TCP/IP adds serialization and network-stack overhead. With QEMU's `ivshmem-plain` PCI device, Linux (`/dev/shm/qnx_ivshmem`) and QNX (`BAR2`) share a contiguous 1 MB region of physical RAM.

Crucially, because QNX runs in its own OS domain:
- If the simulated Linux planner process **freezes** (`kill -STOP`), the QNX supervisor checks a `25 ms` heartbeat threshold and enters the demo's `SAFE_STOP (v=0)` state. The QEMU/KVM audit observed the transition at about `29–30 ms`, including the 5 ms polling interval and scheduling. A fresh valid planner frame returns the demo to `CRUISE`. This demo has no physical actuator and makes no hardware safety guarantee.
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
