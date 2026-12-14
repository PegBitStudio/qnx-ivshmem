# `qnx-ivshmem` — Mixed-Criticality Linux ↔ QNX 8.0 PCI Shared-Memory Driver & Safety Bridge

**`qnx-ivshmem`** is a **QNX OS 8.0 low-level PCI device driver and Resource Manager** (`/dev/ivshmem0`) for QEMU's Inter-VM Shared Memory (`ivshmem-plain`, PCI `0x1af4:0x1110`) device. It enables zero-copy, lock-free bidirectional communication between a **Linux host** (e.g., AI/perception/planner) and a **QNX 8.0 real-time safety supervisor** over shared physical RAM.

When the simulated Linux planner process freezes (`SIGSTOP`) or writes a corrupt CRC into shared memory, the QNX 8.0 supervisor sends a `SAFE_STOP (v=0)` command to a separate Linux-side simulated controller. The watchdog threshold is `25 ms`; this QEMU/KVM run observed trips at `29–30 ms`, including the supervisor's 5 ms polling interval and scheduling. A fresh valid planner frame returns the demo to `CRUISE`. This is a prototype demonstration, not a hardware safety guarantee or a physical actuator controller.

> **Tutorial:** See [CODELAB.md](CODELAB.md) for how QNX 8.0 PCI BAR2 discovery (`pci_device_read_ba`), `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)`, `mmap_device_memory()`, and mixed-criticality fault isolation work.

---

## Verified Results (QNX 8.0.0 `x86_64` QEMU/KVM — `make audit`: `PASS=34 FAIL=0`)

- **Mixed-Criticality Fault Isolation Demo** (`ivshmem_safety` ↔ simulated `ivshmem_host planner`):
  - Planner process `SIGSTOP` → QNX observes heartbeat age `29–30ms` against its `25ms` threshold and enters `SAFE_STOP (v=0)`
  - A separate simulated controller consumes QNX's shared-memory command and applies `v_cms=0`; it observes `CRUISE` again after recovery
  - Linux `SIGCONT` resume → QNX verifies fresh CRC frames → `RECOVERED -> CRUISE`
  - Linux corrupt CRC injection → QNX catches `EBADMSG` → `REJECT_BAD_CRC -> SAFE_STOP (v=0)`
- **100,000-message zero-copy blast (Linux → QNX, 64B CRC-32-verified slots):** latest run observed **`3.97M msg/s`** (`0` CRC errors)
- **10,000-sample bidirectional RTT (Linux ↔ QNX ↔ Linux):** latest run observed **`p50 = 0.66 µs`**, **`p99 = 0.90 µs`**, **`max = 89.05 µs`**
- **Kernel Trace Capture:** `tracelogger` + `traceprinter` decoded **1,570** QNX 8.0 kernel events in the latest run

---

## Architecture

```text
Linux Host (AI / Planner)                  QNX OS 8.0.0 Guest (Real-Time)
-------------------------                  ------------------------------
[ivshmem_host planner/blast/rtt]           [ivshmem_safety]  [ivshmem_client]
      |                                          ^  |  open/read/write
      | mmap(/dev/shm/qnx_ivshmem)               |  v
      v                                    [/dev/ivshmem0 + /dev/ivshmem0_ctl]
  +----------------------------------------+     ^
  |  1 MB Shared Physical RAM (QEMU BAR2)  |-----+ mmap_device_memory(0xfe000000)
  |  - Ring A (l2q): 4096 x 64B slots      |       pci_device_find(0x1af4, 0x1110)
  |  - Ring B (q2l): 4096 x 64B slots      |       pci_device_read_ba()
  +----------------------------------------+
```

### QNX 8.0 APIs Used
- `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)`
- `pci_device_find()`, `pci_device_attach()`, `pci_device_read_ba()`, `pci_device_detach()`
- `mmap_device_memory()`, `munmap_device_memory()`
- `resmgr_attach()`, `dispatch_create()`, `dispatch_block()`, `dispatch_handler()`, `iofunc_*`, `MsgReply()`, `resmgr_detach()`

---

## Platform, Toolchain & QEMU Setup

- **QNX Version:** QNX OS 8.0.0 (QNX SDP 8.0)
- **Target:** QEMU `x86_64` (`QNX noname 8.0.0 x86pc x86_64`)
- **Host:** Ubuntu 24.04 (native or WSL2 with `/dev/kvm`)
- **Toolchains:** `qcc -Vgcc_ntox86_64 -Wall -Wextra -O2 -lpci` (QNX) & `gcc -Wall -Wextra -O2` (Linux)

Boot QEMU with `ivshmem-plain` backed by `/dev/shm/qnx_ivshmem`:
```bash
qemu-system-x86_64 -enable-kvm -cpu host -m 1024 -smp 2 \
  -drive file=/root/qnx-vm/output/disk-qemu,format=raw,if=ide \
  -netdev user,id=net0,hostfwd=tcp::2222-:22 -device virtio-net-pci,netdev=net0 \
  -object memory-backend-file,size=1M,share=on,id=shm0,mem-path=/dev/shm/qnx_ivshmem \
  -device ivshmem-plain,memdev=shm0 -nographic
```

---

## Build, Demo & Audit

```bash
source ~/qnx800/qnxsdp-env.sh
make
bash scripts/run_demo.sh
make audit
make test    # host-only CRC/layout unit test (no QNX needed; runs in CI)
```

### Optional: doorbell interrupt (MSI-X)

Default builds poll (lowest latency, but the QNX worker spins in `sink`/`echo` mode). With QEMU's `ivshmem-doorbell` device the worker spins briefly, then sleeps until Linux rings a doorbell delivered as an MSI-X interrupt:

```bash
make clean && make DOORBELL=1
bash scripts/launch_qemu_doorbell_test.sh        # private disk copy, SSH port 2223, uses scripts/ivshmem_server.py
bash scripts/doorbell_test.sh                    # self-checking test (7 checks)
```

Use `DOORBELL=1 bash scripts/launch_qemu.sh` with the real `ivshmem-server` instead of the Python stand-in if you have it; run the host with `IVSHMEM_SOCK=<socket>`. If MSI-X cannot be enabled the driver prints `doorbell unavailable, polling` and keeps polling.

Measured on QNX 8.0 x86 / QEMU 8.2: idle wake-up 0.2-2.5 ms (vs. the 100 ms safety timer without a doorbell), idle CPU 0% (polling driver: ~99% of a core), no message loss over 1,000,000 messages, burst throughput unchanged.

## License
MIT — see [LICENSE](LICENSE).
