# `qnx-ivshmem` — Mixed-Criticality Linux ↔ QNX 8.0 PCI Shared-Memory Driver & Safety Bridge

**`qnx-ivshmem`** is a **QNX OS 8.0 low-level PCI device driver and Resource Manager** (`/dev/ivshmem0`) for QEMU's Inter-VM Shared Memory (`ivshmem-plain`, PCI `0x1af4:0x1110`) device. It enables zero-copy, lock-free bidirectional communication between a **Linux host** (e.g., AI/perception/planner) and a **QNX 8.0 real-time safety supervisor** over shared physical RAM.

When the simulated Linux planner process freezes (`SIGSTOP`) or writes a corrupt CRC into shared memory, the QNX 8.0 supervisor sends a `SAFE_STOP (v=0)` command to a separate Linux-side simulated controller. The watchdog threshold is `25 ms`; QEMU/KVM runs observed trips at `29–31 ms`, including the supervisor's 5 ms polling interval and scheduling. Recovery requires 3 consecutive valid planner frames, and the supervisor also stops if no Linux frame arrives within 500 ms of start-up. This is a prototype demonstration, not a hardware safety guarantee or a physical actuator controller.

> **Demo video (2:49, recorded run on QNX 8.0 under QEMU):** https://youtu.be/gotyZuQQ_Lw
>
> **Tutorial:** See [CODELAB.md](CODELAB.md) for how QNX 8.0 PCI BAR2 discovery (`pci_device_read_ba`), `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)`, `mmap_device_memory()`, and mixed-criticality fault isolation work.

---

## Verified Results (QNX OS 8.0.0 `x86_64`, QEMU/KVM)

All numbers are from virtualized runs on QNX 8.0 and are not hardware guarantees. `make audit` passed **5 consecutive runs, `PASS=34 FAIL=0`** each time.

| Check | Result |
|---|---|
| Linux `SIGSTOP` → QNX `SAFE_STOP` | detected `29–31 ms` after the freeze (threshold `25 ms`); 20/20 freeze cycles detected and recovered in the stress test |
| Corrupt-CRC frame | rejected (`EBADMSG`) → `SAFE_STOP (v=0)` |
| Separate simulated controller | applies `v_cms=0` on `SAFE_STOP`, observes `CRUISE` after recovery |
| 100,000-message blast (Linux → QNX, 64 B CRC-32 frames) | `3.3–3.8M msg/s`, 0 CRC errors |
| 10,000-sample round trip (Linux ↔ QNX ↔ Linux) | `p50 0.60–0.80 µs`, `p99 0.83–3.2 µs`, max `78–430 µs` |
| 2,000,000-message soak | none lost, 0 CRC errors |
| Kernel trace (`tracelogger` + `traceprinter`) | >1,000 QNX kernel events decoded per run |

### Test suites

| Command | What it does | Needs |
|---|---|---|
| `make test` | CRC-32 vectors + struct-layout unit test (runs in GitHub Actions CI) | host `gcc` only |
| `make audit` | 34 checks: build, PCI discovery, echo round trip, 100k blast, 10k RTT, freeze/corrupt-CRC safety test, kernel trace | QNX VM |
| `make stress` | 11 checks: 200k byte-exact echoes, 25 % bit-flipped/oversize fuzz with exact accept/reject accounting, hostile ring indices (driver must resync), 30 mode flips under load, 20 freeze/resume cycles, driver `SIGKILL` + restart, 2M-message soak | QNX VM |
| `scripts/doorbell_test.sh` | 7 checks for the optional MSI-X doorbell build (see below) | QNX VM + doorbell device |

Hardening found by these tests: the driver resyncs instead of consuming phantom slots when a peer corrupts the ring head/tail, the rings enforce single-producer/single-consumer use (`EBUSY` otherwise), stale shared-memory state is cleared on driver start, and the Linux tool times out instead of hanging when QNX stops reading.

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
- `devctl()` / `io_devctl` (`DCMD_IVSHMEM_GET_STATS`), `sched_setscheduler(SCHED_FIFO)` for the safety supervisor
- Doorbell build only: `pci_device_read_cap()` / `cap_msix_*` / `pci_device_cfg_cap_enable()` / `pci_device_read_irq()`, `InterruptAttachEvent()`, `InterruptWait()`, `InterruptUnmask()`, `TimerTimeout()`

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
make audit   # needs the QNX VM running (see above)
make stress  # fault-injection and soak test
make test    # host-only CRC/layout unit test (no QNX needed; runs in CI)
```

`scripts/launch_qemu.sh` boots the VM with the shared-memory device (`DISK_IMG`, `SSH_PORT` override the defaults). The audit and stress scripts use `QNX_IP`, `QNX_PORT`, `QNX_KEY` (default `~/.ssh/id_ed25519`) and `QNX_BDF` (default `0x20`).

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
