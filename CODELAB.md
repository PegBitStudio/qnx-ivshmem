# Codelab: Building a QNX 8.0 PCI Shared-Memory Driver (`ivshmem`) for Linux ↔ QNX Communication

**Target OS:** QNX OS 8.0.0 (`x86_64` QEMU)  
**What you'll learn:** How to enumerate a PCI device in QNX 8.0 (`libpci`), why `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)` is required for `pci_device_read_ba()`, how to map PCI BAR2 physical memory with `mmap_device_memory()`, and how to expose lock-free Linux↔QNX ring buffers as `/dev/ivshmem0`.

---

## 1. Why `ivshmem` Matters for QNX
Modern automotive and robotics systems run **mixed-criticality** stacks: Linux handles high-throughput AI/perception, while QNX handles deterministic real-time control. Passing telemetry over TCP/IP adds serialization and network stack overhead. With QEMU's `ivshmem-plain` PCI device (`0x1af4:0x1110`), Linux and QNX share a contiguous region of physical RAM.

---

## 2. QNX 8.0 PCI Enumeration & BAR2 Mapping

In `qnx/ivshmem_drv.c`:
1. Request I/O privilege for `pci_hw` config-space access: `ThreadCtl(_NTO_TCTL_IO_PRIV, 0)`.
2. Find the device: `pci_device_find(0, 0x1af4, 0x1110, PCI_CCODE_ANY)`.
3. Attach as exclusive owner: `pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err)`.
4. Read BARs: `pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED)` → locates BAR2 (`1 MB`).
5. Map BAR2 into virtual memory: `mmap_device_memory(NULL, bar2_size, PROT_READ | PROT_WRITE, MAP_SHARED, bar2_addr)`.

---

## 3. Running the Lab & Audit

```bash
source ~/qnx800/qnxsdp-env.sh
make
bash scripts/run_demo.sh   # POSIX /dev/ivshmem0 echo + 100k blast + 10k RTT
make audit                 # Automated 16+ check verification + tracelogger proof
```
