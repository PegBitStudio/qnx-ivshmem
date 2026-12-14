#include <errno.h>
#include <fcntl.h>
#include <pci/pci.h>
#include <pci/pci_ccode.h>
#ifdef IVSHMEM_DOORBELL
#include <pci/cap_msix.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <unistd.h>

#include "ivshmem_ring.h"

typedef enum {
    DRV_MODE_RESMGR = 0,
    DRV_MODE_SINK   = 1,
    DRV_MODE_ECHO   = 2
} drv_mode_t;

static volatile sig_atomic_t g_running = 1;
static volatile drv_mode_t g_mode = DRV_MODE_RESMGR;

static pci_bdf_t g_bdf = PCI_BDF_NONE;
static pci_devhdl_t g_pci_hdl = NULL;
static uint64_t g_bar2_addr = 0;
static uint64_t g_bar2_size = 0;
static ivshmem_shm_t *g_shm = NULL;

static volatile unsigned long g_rx_ok = 0;
static volatile unsigned long g_rx_bad_crc = 0;
static volatile unsigned long g_tx_ok = 0;

#ifdef IVSHMEM_DOORBELL
/* Optional: wake the worker from the ivshmem-doorbell interrupt instead of spinning forever. */
#define SPIN_BEFORE_SLEEP 20000u
#define DOORBELL_WAIT_NS  100000000ULL /* safety-net wake-up every 100 ms */
static volatile uint32_t *g_regs = NULL;
static void *g_regs_ptr = NULL;
static int g_irq = -1;
static int g_doorbell = 0;
#endif

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static const char *mode_str(drv_mode_t m) {
    switch (m) {
        case DRV_MODE_RESMGR: return "resmgr";
        case DRV_MODE_SINK:   return "sink";
        case DRV_MODE_ECHO:   return "echo";
        default:              return "unknown";
    }
}

#ifdef IVSHMEM_DOORBELL
/* Returns after a doorbell, a timeout, or a signal. Must run on the thread that attached the IRQ. */
static volatile unsigned long g_irq_wakes = 0, g_timeouts = 0;
static void doorbell_wait(int iid) {
    uint64_t ns = DOORBELL_WAIT_NS;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_INTR, NULL, &ns, NULL);
    if (InterruptWait(0, NULL) == -1) g_timeouts++; else g_irq_wakes++;
    (void)g_regs[IVSHMEM_REG_INTRSTATUS / 4]; /* read-to-clear drops the INTx line */
    InterruptUnmask(g_irq, iid);
}
#endif

static void *worker_thread(void *arg) {
    (void)arg;
#ifdef IVSHMEM_DOORBELL
    int iid = -1;
    unsigned int idle = 0;
    if (g_doorbell) {
        if (ThreadCtl(_NTO_TCTL_IO_PRIV, 0) == -1) {
            perror("worker ThreadCtl");
            g_doorbell = 0;
        } else {
            struct sigevent ev;
            SIGEV_INTR_INIT(&ev);
            iid = InterruptAttachEvent(g_irq, &ev, _NTO_INTR_FLAGS_TRK_MSK);
            if (iid == -1) {
                perror("InterruptAttachEvent");
                g_doorbell = 0;
            } else {
                g_regs[IVSHMEM_REG_INTRMASK / 4] = 1u; /* enable vector 0 */
            }
        }
    }
#endif
    while (g_running) {
        drv_mode_t m = g_mode;
        if (m == DRV_MODE_RESMGR || g_shm == NULL || g_shm->magic != IVSHMEM_MAGIC) {
            usleep(1000);
            continue;
        }
        uint32_t h = g_shm->l2q.head;
        uint32_t t = g_shm->l2q.tail;
        __sync_synchronize();
        if ((uint32_t)(h - t) > IVSHMEM_RING_CAP) { /* corrupt indices from the peer: resync */
            g_rx_bad_crc++;
            g_shm->l2q.tail = h;
            continue;
        }
        if (h == t) {
#ifdef IVSHMEM_DOORBELL
            if (g_doorbell && ++idle > SPIN_BEFORE_SLEEP) {
                g_shm->qnx_sleeping = 1;
                __sync_synchronize();
                if (g_shm->l2q.head == g_shm->l2q.tail) { /* re-check: avoid lost wake-up */
                    doorbell_wait(iid);
                }
                g_shm->qnx_sleeping = 0;
                idle = 0;
            }
#endif
            continue;
        }
#ifdef IVSHMEM_DOORBELL
        idle = 0;
#endif
        uint32_t idx = t & (IVSHMEM_RING_CAP - 1u);
        ivshmem_msg_t msg = g_shm->l2q.slots[idx];
        __sync_synchronize();
        g_shm->l2q.tail = t + 1u;

        if (msg.len > IVSHMEM_PAYLOAD_MAX || ivshmem_crc32_lite(&msg) != msg.crc) {
            g_rx_bad_crc++;
            continue;
        }
        g_rx_ok++;

        if (m == DRV_MODE_ECHO) {
            while (((g_shm->q2l.head - g_shm->q2l.tail) >= IVSHMEM_RING_CAP) && g_running && g_mode == DRV_MODE_ECHO) {
                /* spin until space */
            }
            if (!g_running || g_mode != DRV_MODE_ECHO) continue;
            uint32_t qh = g_shm->q2l.head;
            uint32_t qidx = qh & (IVSHMEM_RING_CAP - 1u);
            msg.kind = 3; /* ECHO_ACK */
            msg.crc = ivshmem_crc32_lite(&msg);
            g_shm->q2l.slots[qidx] = msg;
            __sync_synchronize();
            g_shm->q2l.head = qh + 1u;
            g_tx_ok++;
        }
    }
    return NULL;
}

/* --- /dev/ivshmem0 Resource Manager handlers --- */

static int dev_io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb) {
    int status, nonblock = 0;
    if ((status = iofunc_read_verify(ctp, msg, ocb, &nonblock)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    size_t nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes < sizeof(ivshmem_msg_t)) return EINVAL;

    /* Rings are SPSC: only one QNX-side consumer of l2q at a time. */
    if (g_mode != DRV_MODE_RESMGR) return EBUSY;
    if (g_shm == NULL || g_shm->magic != IVSHMEM_MAGIC) return EAGAIN;

    uint32_t h = g_shm->l2q.head;
    uint32_t t = g_shm->l2q.tail;
    __sync_synchronize();
    if ((uint32_t)(h - t) > IVSHMEM_RING_CAP) { /* corrupt indices from the peer: resync */
        g_rx_bad_crc++;
        g_shm->l2q.tail = h;
        return EBADMSG;
    }
    if (h == t) {
        return EAGAIN;
    }

    uint32_t idx = t & (IVSHMEM_RING_CAP - 1u);
    ivshmem_msg_t pkt = g_shm->l2q.slots[idx];
    __sync_synchronize();
    g_shm->l2q.tail = t + 1u;

    if (pkt.len > IVSHMEM_PAYLOAD_MAX || ivshmem_crc32_lite(&pkt) != pkt.crc) {
        g_rx_bad_crc++;
        return EBADMSG;
    }
    g_rx_ok++;

    MsgReply(ctp->rcvid, (int)sizeof(pkt), &pkt, sizeof(pkt));
    return _RESMGR_NOREPLY;
}

static int dev_io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb) {
    int status, nonblock = 0;
    if ((status = iofunc_write_verify(ctp, msg, ocb, &nonblock)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes != sizeof(ivshmem_msg_t)) return EINVAL;

    /* Echo mode owns the q2l producer side; a second producer would corrupt the ring. */
    if (g_mode != DRV_MODE_RESMGR) return EBUSY;
    if (g_shm == NULL || g_shm->magic != IVSHMEM_MAGIC) return EAGAIN;

    ivshmem_msg_t pkt;
    ssize_t r = resmgr_msgread(ctp, &pkt, sizeof(pkt), sizeof(msg->i));
    if (r != (ssize_t)sizeof(pkt)) return EIO;
    if (pkt.len > IVSHMEM_PAYLOAD_MAX) return EINVAL;

    uint32_t h = g_shm->q2l.head;
    uint32_t qt = g_shm->q2l.tail;
    __sync_synchronize();
    if ((h - qt) >= IVSHMEM_RING_CAP) {
        return EAGAIN;
    }

    uint32_t idx = h & (IVSHMEM_RING_CAP - 1u);
    pkt.crc = ivshmem_crc32_lite(&pkt);
    g_shm->q2l.slots[idx] = pkt;
    __sync_synchronize();
    g_shm->q2l.head = h + 1u;
    g_tx_ok++;

    _IO_SET_WRITE_NBYTES(ctp, (int)sizeof(pkt));
    return EOK;
}

static int dev_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb) {
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    if ((unsigned)msg->i.dcmd == DCMD_IVSHMEM_GET_STATS) {
        ivshmem_stats_t *st = (ivshmem_stats_t *)_DEVCTL_DATA(msg->o);
        memset(st, 0, sizeof(*st));
        st->bdf = g_bdf;
        st->bar2_addr = g_bar2_addr;
        st->bar2_size = g_bar2_size;
        st->l2q_depth = (g_shm && g_shm->magic == IVSHMEM_MAGIC) ? (g_shm->l2q.head - g_shm->l2q.tail) : 0;
        st->q2l_depth = (g_shm && g_shm->magic == IVSHMEM_MAGIC) ? (g_shm->q2l.head - g_shm->q2l.tail) : 0;
        st->rx_ok = g_rx_ok;
        st->rx_bad_crc = g_rx_bad_crc;
        st->tx_ok = g_tx_ok;
        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.nbytes = sizeof(*st);
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(*st));
    }
    return ENOSYS;
}

/* --- /dev/ivshmem0_ctl handlers --- */

static int ctl_io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb) {
    iofunc_ocb_t *iocb = (iofunc_ocb_t *)ocb;
    int status, nonblock = 0;
    if ((status = iofunc_read_verify(ctp, msg, ocb, &nonblock)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (iocb->offset > 0) {
        MsgReply(ctp->rcvid, 0, NULL, 0);
        return _RESMGR_NOREPLY;
    }

    uint32_t l2q_depth = (g_shm && g_shm->magic == IVSHMEM_MAGIC) ? (g_shm->l2q.head - g_shm->l2q.tail) : 0;
    uint32_t q2l_depth = (g_shm && g_shm->magic == IVSHMEM_MAGIC) ? (g_shm->q2l.head - g_shm->q2l.tail) : 0;

    char out[256];
    int len = snprintf(out, sizeof(out),
                       "bdf=0x%x bar2=0x%llx size=0x%llx mode=%s l2q_depth=%u q2l_depth=%u rx_ok=%lu rx_bad_crc=%lu tx_ok=%lu\n",
                       g_bdf,
                       (unsigned long long)g_bar2_addr,
                       (unsigned long long)g_bar2_size,
                       mode_str(g_mode),
                       l2q_depth, q2l_depth,
                       g_rx_ok, g_rx_bad_crc, g_tx_ok);
    if (len < 0) return EIO;

    size_t nbytes = _IO_READ_GET_NBYTES(msg);
    if ((size_t)len > nbytes) len = (int)nbytes;
    iocb->offset += len;
    MsgReply(ctp->rcvid, len, out, (size_t)len);
    return _RESMGR_NOREPLY;
}

static int ctl_io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb) {
    int status, nonblock = 0;
    if ((status = iofunc_write_verify(ctp, msg, ocb, &nonblock)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    char buf[64];
    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0 || nbytes >= sizeof(buf)) return EINVAL;
    ssize_t r = resmgr_msgread(ctp, buf, nbytes, sizeof(msg->i));
    if (r < 0) return errno;
    buf[r] = '\0';
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) buf[--r] = '\0';

    if (strcmp(buf, "mode=resmgr") == 0) {
        g_mode = DRV_MODE_RESMGR;
    } else if (strcmp(buf, "mode=sink") == 0) {
        g_mode = DRV_MODE_SINK;
    } else if (strcmp(buf, "mode=echo") == 0) {
        g_mode = DRV_MODE_ECHO;
    } else if (strcmp(buf, "reset_stats") == 0) {
        g_rx_ok = 0;
        g_rx_bad_crc = 0;
        g_tx_ok = 0;
    } else {
        return EINVAL;
    }

    _IO_SET_WRITE_NBYTES(ctp, (int)nbytes);
    return EOK;
}

int main(void) {
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    if (ThreadCtl(_NTO_TCTL_IO_PRIV, 0) == -1) {
        perror("ThreadCtl(_NTO_TCTL_IO_PRIV)");
        return EXIT_FAILURE;
    }

#ifdef IVSHMEM_DOORBELL
    /* Capability modules (MSI-X) are loaded by the PCI client library from this directory. */
    setenv("PCI_CAP_MODULE_DIR", "/proc/boot", 0);
#endif
    g_bdf = pci_device_find(0, IVSHMEM_VENDOR_ID, IVSHMEM_DEVICE_ID, PCI_CCODE_ANY);
    if (g_bdf == PCI_BDF_NONE) {
        fprintf(stderr, "[ivshmem_drv] PCI %04x:%04x not found\n",
                IVSHMEM_VENDOR_ID, IVSHMEM_DEVICE_ID);
        return EXIT_FAILURE;
    }

    pci_err_t perr;
    g_pci_hdl = pci_device_attach(g_bdf, pci_attachFlags_EXCLUSIVE_OWNER, &perr);
    if (g_pci_hdl == NULL) {
        fprintf(stderr, "[ivshmem_drv] pci_device_attach failed err=%d\n", perr);
        return EXIT_FAILURE;
    }

    pci_ba_t ba[6];
    memset(ba, 0, sizeof(ba));
    int_t nba = 6;
    perr = pci_device_read_ba(g_pci_hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
    if (perr != PCI_ERR_OK) {
        fprintf(stderr, "[ivshmem_drv] pci_device_read_ba failed err=%d\n", perr);
        pci_device_detach(g_pci_hdl);
        return EXIT_FAILURE;
    }

    for (int i = 0; i < nba; i++) {
        if (ba[i].type == pci_asType_e_MEM && ba[i].size >= sizeof(ivshmem_shm_t)) {
            g_bar2_addr = ba[i].addr;
            g_bar2_size = ba[i].size;
            break;
        }
    }
    if (g_bar2_addr == 0) {
        fprintf(stderr, "[ivshmem_drv] no suitable MEM BAR found\n");
        pci_device_detach(g_pci_hdl);
        return EXIT_FAILURE;
    }

    void *ptr = mmap_device_memory(NULL, (size_t)g_bar2_size,
                                   PROT_READ | PROT_WRITE, MAP_SHARED, g_bar2_addr);
    if (ptr == MAP_FAILED) {
        perror("mmap_device_memory");
        pci_device_detach(g_pci_hdl);
        return EXIT_FAILURE;
    }
    g_shm = (ivshmem_shm_t *)ptr;
    /* Drop stale state from a previous run so no consumer reads old slots before Linux re-inits. */
    g_shm->magic = 0;
    g_shm->qnx_sleeping = 0;
    g_shm->qnx_ready = 1;

#ifdef IVSHMEM_DOORBELL
    for (int i = 0; i < nba; i++) {
        if (ba[i].type == pci_asType_e_MEM && ba[i].size == IVSHMEM_REG_BAR_SIZE) {
            g_regs_ptr = mmap_device_memory(NULL, IVSHMEM_REG_BAR_SIZE,
                                            PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_SHARED, ba[i].addr);
            if (g_regs_ptr != MAP_FAILED) g_regs = (volatile uint32_t *)g_regs_ptr;
            break;
        }
    }
    /* Legacy INTx is not routed on this QNX image (IRQ 0); the device offers MSI-X, so use that. */
    pci_irq_t irq[1];
    int_t nirq = 1;
    if (g_regs) {
        int found = 0;
        for (uint_t idx = 0; idx < 8; idx++) {
            pci_capid_t capid;
            if (pci_device_read_capid(g_bdf, &capid, idx) != PCI_ERR_OK) break;
            if (capid != CAPID_MSIX) continue;
            found = 1;
            pci_cap_t cap = NULL;
            pci_err_t e;
            if ((e = pci_device_read_cap(g_bdf, &cap, idx)) != PCI_ERR_OK) { fprintf(stderr, "[ivshmem_drv] read_cap err=%d\n", e); break; }
            if ((e = cap_msix_set_nirq(g_pci_hdl, cap, 1)) != PCI_ERR_OK) { fprintf(stderr, "[ivshmem_drv] msix set_nirq err=%d\n", e); break; }
            if ((e = pci_device_cfg_cap_enable(g_pci_hdl, pci_reqType_e_UNSPECIFIED, cap)) != PCI_ERR_OK) { fprintf(stderr, "[ivshmem_drv] msix enable err=%d\n", e); break; }
            /* Enabling leaves the vector masked: unmask the entry (and function; EALREADY is fine). */
            if ((e = cap_msix_unmask_irq_entry(g_pci_hdl, cap, 0)) != PCI_ERR_OK) { fprintf(stderr, "[ivshmem_drv] msix unmask entry err=%d\n", e); break; }
            e = cap_msix_unmask_irq_all(g_pci_hdl, cap);
            if (e != PCI_ERR_OK && e != PCI_ERR_EALREADY) { fprintf(stderr, "[ivshmem_drv] msix unmask all err=%d\n", e); break; }
            if ((e = pci_device_read_irq(g_pci_hdl, &nirq, irq)) != PCI_ERR_OK) { fprintf(stderr, "[ivshmem_drv] read_irq err=%d\n", e); break; }
            fprintf(stderr, "[ivshmem_drv] msix nirq=%d irq0=%d\n", (int)nirq, nirq >= 1 ? (int)irq[0] : -1);
            if (nirq >= 1 && irq[0] > 0) { g_irq = (int)irq[0]; g_doorbell = 1; }
            break;
        }
        if (!found) fprintf(stderr, "[ivshmem_drv] no MSI-X capability found\n");
    }
    fprintf(stderr, "[ivshmem_drv] doorbell %s (irq=%d)\n", g_doorbell ? "ENABLED" : "unavailable, polling", g_irq);
#endif
    __sync_synchronize();

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    resmgr_connect_funcs_t dev_conn, ctl_conn;
    resmgr_io_funcs_t dev_io, ctl_io;
    iofunc_attr_t dev_attr, ctl_attr;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &dev_conn, _RESMGR_IO_NFUNCS, &dev_io);
    dev_io.read = dev_io_read;
    dev_io.write = dev_io_write;
    dev_io.devctl = dev_io_devctl;
    iofunc_attr_init(&dev_attr, S_IFCHR | 0666, 0, 0);

    int dev_id = resmgr_attach(dpp, &rattr, IVSHMEM_DEV_PATH, _FTYPE_ANY, 0,
                               &dev_conn, &dev_io, &dev_attr);
    if (dev_id == -1) {
        perror("resmgr_attach(" IVSHMEM_DEV_PATH ")");
        return EXIT_FAILURE;
    }

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &ctl_conn, _RESMGR_IO_NFUNCS, &ctl_io);
    ctl_io.read = ctl_io_read;
    ctl_io.write = ctl_io_write;
    iofunc_attr_init(&ctl_attr, S_IFCHR | 0666, 0, 0);

    int ctl_id = resmgr_attach(dpp, &rattr, IVSHMEM_CTL_PATH, _FTYPE_ANY, 0,
                               &ctl_conn, &ctl_io, &ctl_attr);
    if (ctl_id == -1) {
        perror("resmgr_attach(" IVSHMEM_CTL_PATH ")");
        return EXIT_FAILURE;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, worker_thread, NULL) != 0) {
        perror("pthread_create");
        return EXIT_FAILURE;
    }

    printf("[ivshmem_drv] PCI 0x%04x:%04x bdf=0x%x BAR2=0x%llx (%llu KB) -> %s, %s\n",
           IVSHMEM_VENDOR_ID, IVSHMEM_DEVICE_ID, g_bdf,
           (unsigned long long)g_bar2_addr,
           (unsigned long long)(g_bar2_size / 1024),
           IVSHMEM_DEV_PATH, IVSHMEM_CTL_PATH);
    fflush(stdout);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    while (g_running) {
        if (dispatch_block(ctp) == NULL) {
            if (errno == EINTR) continue;
            break;
        }
        dispatch_handler(ctp);
    }

    g_shm->qnx_ready = 0;
    pthread_join(tid, NULL);
    resmgr_detach(dpp, ctl_id, _RESMGR_DETACH_ALL);
    resmgr_detach(dpp, dev_id, _RESMGR_DETACH_ALL);
    munmap_device_memory(ptr, (size_t)g_bar2_size);
    pci_device_detach(g_pci_hdl);
#ifdef IVSHMEM_DOORBELL
    printf("[ivshmem_drv] doorbell wakes: interrupt=%lu timer=%lu\n", g_irq_wakes, g_timeouts);
#endif
    printf("[ivshmem_drv] clean shutdown\n");
    return EXIT_SUCCESS;
}
