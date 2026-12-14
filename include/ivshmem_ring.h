#ifndef IVSHMEM_RING_H
#define IVSHMEM_RING_H

#include <stdint.h>
#include <stddef.h>

#define IVSHMEM_VENDOR_ID   0x1AF4u
#define IVSHMEM_DEVICE_ID   0x1110u
#define IVSHMEM_DEV_PATH    "/dev/ivshmem0"
#define IVSHMEM_CTL_PATH    "/dev/ivshmem0_ctl"
#define IVSHMEM_MAGIC       0x514E5838u /* "QNX8" */
#define IVSHMEM_RING_CAP    4096u       /* Power of 2: 4096 * 64B = 256 KB per ring */
#define IVSHMEM_PAYLOAD_MAX 48u

typedef struct {
    uint32_t seq;
    uint32_t kind;      /* 1=TELEM, 2=ECHO_REQ, 3=ECHO_ACK */
    uint32_t len;
    uint32_t crc;
    uint8_t  data[IVSHMEM_PAYLOAD_MAX];
} ivshmem_msg_t;        /* 64 bytes */

typedef struct {
    volatile uint32_t head;
    volatile uint32_t tail;
    uint8_t _pad[56];
    ivshmem_msg_t slots[IVSHMEM_RING_CAP];
} ivshmem_spsc_t;

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t qnx_ready;
    volatile uint32_t linux_ready;
    uint32_t ring_cap;
    volatile uint32_t qnx_sleeping; /* 1 = QNX worker is blocked waiting for a doorbell */
    uint32_t _reserved[3];
    uint8_t _pad[32];
    ivshmem_spsc_t l2q; /* Linux -> QNX */
    ivshmem_spsc_t q2l; /* QNX -> Linux */
} ivshmem_shm_t;        /* ~512 KB, fits comfortably in 1 MB BAR2 */

static inline uint32_t ivshmem_crc32_lite(const ivshmem_msg_t *m) {
    /* CRC-32/ISO-HDLC (poly 0xEDB88320, reflected), fields encoded little-endian. */
    uint32_t crc = 0xFFFFFFFFu;
    const uint32_t fields[3] = { m->seq, m->kind, m->len };
    for (size_t f = 0; f < 3; f++) {
        for (unsigned int b = 0; b < 4; b++) {
            crc ^= (fields[f] >> (b * 8)) & 0xFFu;
            for (unsigned int bit = 0; bit < 8; bit++) {
                crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
            }
        }
    }
    uint32_t n = (m->len <= IVSHMEM_PAYLOAD_MAX) ? m->len : IVSHMEM_PAYLOAD_MAX;
    for (uint32_t i = 0; i < n; i++) {
        crc ^= m->data[i];
        for (unsigned int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

/* ivshmem-doorbell register BAR (BAR0, 256 B). Only present with -device ivshmem-doorbell. */
#define IVSHMEM_REG_INTRMASK    0x00u
#define IVSHMEM_REG_INTRSTATUS  0x04u  /* read-to-clear in INTx mode */
#define IVSHMEM_REG_IVPOSITION  0x08u
#define IVSHMEM_REG_DOORBELL    0x0Cu
#define IVSHMEM_REG_BAR_SIZE    256u

typedef struct {
    uint32_t bdf;
    uint32_t l2q_depth;
    uint32_t q2l_depth;
    uint32_t _pad;
    uint64_t bar2_addr;
    uint64_t bar2_size;
    uint64_t rx_ok;
    uint64_t rx_bad_crc;
    uint64_t tx_ok;
} ivshmem_stats_t;

#ifdef __QNX__
#include <devctl.h>
#define DCMD_IVSHMEM_GET_STATS __DIOF(_DCMD_MISC, 1, ivshmem_stats_t)
#endif

#endif /* IVSHMEM_RING_H */
