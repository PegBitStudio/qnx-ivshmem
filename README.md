# `qnx-ivshmem` — Mixed-Criticality Linux ↔ QNX 8.0 PCI Shared-Memory Driver & Safety Bridge

**`qnx-ivshmem`** is a **QNX OS 8.0 low-level PCI device driver and Resource Manager** (`/dev/ivshmem0`) for QEMU's Inter-VM Shared Memory (`ivshmem-plain`, PCI `0x1af4:0x1110`) device. It enables zero-copy, lock-free bidirectional communication between a **Linux host** (e.g., AI/perception/planner) and a **QNX 8.0 real-time safety supervisor** over shared physical RAM.

When the Linux planner freezes (`SIGSTOP`), crashes, or writes a corrupt CRC into shared memory, **QNX 8.0 detects the fault over `/dev/ivshmem0` within `25 ms` and autonomously latches `SAFE_STOP (v=0)`**—then recovers cleanly when Linux resumes (`SIGCONT`).

> **Tutorial:** See [CODELAB.md](CODELAB.md) for how QNX 8.0 PCI BAR2 discovery (`pci_device_read_ba`), `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)`, `mmap_device_memory()`, and mixed-criticality fault isolation work.

---

## Verified Results (QNX 8.0.0 `x86_64` QEMU/KVM — `make audit`: `PASS=29 FAIL=0`)

- **Mixed-Criticality Fault Isolation (`ivshmem_safety` ↔ `ivshmem_host planner`):**
  - Linux `SIGSTOP` freeze → QNX detects `LINUX_HEARTBEAT_TIMEOUT (29ms > 25ms) -> SAFE_STOP (v=0)`
  - Linux `SIGCONT` resume → QNX verifies fresh CRC frames → `RECOVERED -> CRUISE`
  - Linux corrupt CRC injection → QNX catches `EBADMSG` → `REJECT_BAD_CRC -> SAFE_STOP (v=0)`
- **100,000-message zero-copy blast (Linux → QNX, 64B CRC-verified slots):** **`10.6M–24.5M msg/s`** (`0` CRC errors)
- **10,000-sample bidirectional RTT (Linux ↔ QNX ↔ Linux):** **`p50 = 0.13–0.36 µs`**, **`p99 = 0.39–0.61 µs`**
- **Kernel Trace Proof:** Verified `tracelogger` + `traceprinter` capture (**1,061** QNX 8.0 kernel events)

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
```

## License
MIT — see [LICENSE](LICENSE).
