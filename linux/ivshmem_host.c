#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef IVSHMEM_DOORBELL
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ivshmem_ring.h"

static long long ns_diff(const struct timespec *a, const struct timespec *b) {
    return (long long)(b->tv_sec - a->tv_sec) * 1000000000LL +
           (long long)(b->tv_nsec - a->tv_nsec);
}

static int cmp_ll(const void *a, const void *b) {
    long long va = *(const long long *)a;
    long long vb = *(const long long *)b;
    return (va > vb) - (va < vb);
}

#define CAP_JUNK (IVSHMEM_RING_CAP + 1000u)

/* Deterministic, seq-dependent test frame (len 1..47, pseudo-random payload). */
static void fill_verify_msg(ivshmem_msg_t *m, uint32_t seq) {
    memset(m, 0, sizeof(*m));
    m->seq = seq;
    m->kind = 2;
    m->len = 1u + (seq % 47u);
    for (uint32_t j = 0; j < m->len; j++) m->data[j] = (uint8_t)(seq * 31u + j * 7u);
    m->crc = ivshmem_crc32_lite(m);
}

static void init_shm(ivshmem_shm_t *shm) {
    memset((void *)&shm->l2q, 0, sizeof(shm->l2q));
    memset((void *)&shm->q2l, 0, sizeof(shm->q2l));
    shm->ring_cap = IVSHMEM_RING_CAP;
    shm->linux_ready = 1;
    __sync_synchronize();
    shm->magic = IVSHMEM_MAGIC;
}

#define PUSH_TIMEOUT_NS 2000000000LL

#ifdef IVSHMEM_DOORBELL
/* Doorbell via QEMU ivshmem-server: IVSHMEM_SOCK=/path/to/socket. We learn the QNX peer's
 * eventfd from the server and write to it when the QNX worker is sleeping. Without the env
 * var (or on any error) we silently fall back to pure polling. */
static int g_db_sock = -1;
static int g_db_shm_fd = -1;
static int64_t g_db_my_id = -1;
static int g_db_peer_fd = -1;

static int db_recv(int sock, int64_t *val, int *fd) {
    struct iovec iov = { val, sizeof(*val) };
    char ctl[CMSG_SPACE(sizeof(int))];
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov; mh.msg_iovlen = 1;
    mh.msg_control = ctl; mh.msg_controllen = sizeof(ctl);
    ssize_t n = recvmsg(sock, &mh, MSG_DONTWAIT);
    if (n != (ssize_t)sizeof(*val)) return -1;
    *fd = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            memcpy(fd, CMSG_DATA(c), sizeof(int));
    }
    return 0;
}

/* Drain pending server messages; keep the first eventfd that belongs to another peer (QNX). */
static void db_drain(void) {
    int64_t id; int fd;
    while (db_recv(g_db_sock, &id, &fd) == 0) {
        if (fd < 0) continue;
        if (id < 0) { close(fd); continue; }
        if (id != g_db_my_id && g_db_peer_fd < 0) g_db_peer_fd = fd;
        else close(fd);
    }
}

static int db_connect(const char *path) {
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    g_db_sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_db_sock < 0 || connect(g_db_sock, (struct sockaddr *)&sa, sizeof(sa)) != 0) return -1;
    struct pollfd p = { g_db_sock, POLLIN, 0 };
    int64_t v; int fd;
    for (int stage = 0; stage < 3; stage++) { /* version, my id, (-1 + shm fd) */
        if (poll(&p, 1, 2000) <= 0) return -1;
        p.revents = 0;
        if (db_recv(g_db_sock, &v, &fd) != 0) return -1;
        if (stage == 1) g_db_my_id = v;
        if (stage == 2) g_db_shm_fd = fd;
    }
    if (g_db_shm_fd < 0) return -1;
    /* The server sends existing peers' eventfds right after the handshake; wait briefly for the
     * QNX peer's so the very first ring is not lost. If QNX is not connected yet, db_ring() keeps
     * draining later. */
    for (int i = 0; i < 20 && g_db_peer_fd < 0; i++) {
        if (poll(&p, 1, 10) > 0) db_drain();
    }
    return 0;
}

static void db_ring(void) {
    if (g_db_sock < 0) return;
    if (getenv("IVSHMEM_NORING")) return; /* test knob: prove the QNX side relies on the doorbell */
    if (g_db_peer_fd < 0) db_drain();
    if (g_db_peer_fd >= 0) {
        uint64_t one = 1;
        if (write(g_db_peer_fd, &one, sizeof(one)) != (ssize_t)sizeof(one)) { /* best effort */ }
    }
}
#endif

/* Returns 0 on success, -1 if the ring stayed full for 2 s (QNX consumer dead). */
static int push_l2q(ivshmem_shm_t *shm, const ivshmem_msg_t *m) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while ((shm->l2q.head - shm->l2q.tail) >= IVSHMEM_RING_CAP) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (ns_diff(&start, &now) > PUSH_TIMEOUT_NS) {
            fprintf(stderr, "[linux_host] l2q full for 2s; is the QNX driver running?\n");
            return -1;
        }
    }
    uint32_t h = shm->l2q.head;
    uint32_t idx = h & (IVSHMEM_RING_CAP - 1u);
    shm->l2q.slots[idx] = *m;
    __sync_synchronize();
    shm->l2q.head = h + 1u;
#ifdef IVSHMEM_DOORBELL
    __sync_synchronize(); /* pairs with the consumer's sleeping=1; barrier; re-check */
    if (shm->qnx_sleeping) db_ring();
#endif
    return 0;
}

static int pop_q2l(ivshmem_shm_t *shm, ivshmem_msg_t *out, int timeout_ms) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (1) {
        uint32_t h = shm->q2l.head;
        uint32_t t = shm->q2l.tail;
        __sync_synchronize();
        if (h != t) {
            uint32_t idx = t & (IVSHMEM_RING_CAP - 1u);
            *out = shm->q2l.slots[idx];
            __sync_synchronize();
            shm->q2l.tail = t + 1u;
            return 0;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (ns_diff(&start, &now) > (long long)timeout_ms * 1000000LL) {
            return -1;
        }
    }
}

static int run_actuator_sim(ivshmem_shm_t *shm, uint32_t duration_ms) {
    struct timespec start, now;
    char last_state[16] = "";
    int last_speed = -1;
    unsigned long received = 0, safe_stops = 0, cruise_commands = 0, rejected = 0;

    clock_gettime(CLOCK_MONOTONIC, &start);
    printf("[actuator_sim] listening for QNX safety commands (%u ms)\n", duration_ms);
    fflush(stdout);

    while (1) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (ns_diff(&start, &now) >= (long long)duration_ms * 1000000LL) break;
        if (shm->magic != IVSHMEM_MAGIC) {
            usleep(1000);
            continue;
        }

        ivshmem_msg_t ack;
        if (pop_q2l(shm, &ack, 10) != 0) continue;
        if (ack.kind != 5 || ack.len > IVSHMEM_PAYLOAD_MAX ||
            ivshmem_crc32_lite(&ack) != ack.crc) {
            rejected++;
            fprintf(stderr, "[actuator_sim] rejected malformed or bad-checksum QNX command\n");
            continue;
        }

        char payload[IVSHMEM_PAYLOAD_MAX + 1];
        memcpy(payload, ack.data, ack.len);
        payload[ack.len] = '\0';
        char state[16] = "";
        int speed = -1;
        if (sscanf(payload, "state=%15[^;];v_cms=%d", state, &speed) != 2 ||
            !((strcmp(state, "SAFE_STOP") == 0 && speed == 0) ||
              (strcmp(state, "CRUISE") == 0 && speed >= 0 && speed <= 300))) {
            rejected++;
            fprintf(stderr, "[actuator_sim] rejected invalid safety command: %s\n", payload);
            continue;
        }

        received++;
        if (strcmp(state, "SAFE_STOP") == 0) safe_stops++;
        else cruise_commands++;
        if (strcmp(last_state, state) != 0 || last_speed != speed) {
            printf("[actuator_sim] applied state=%s v_cms=%d seq=%u\n",
                   state, speed, ack.seq);
            fflush(stdout);
            memcpy(last_state, state, strlen(state) + 1);
            last_speed = speed;
        }
    }

    printf("[actuator_sim] summary: commands=%lu safe_stop=%lu cruise=%lu rejected=%lu\n",
           received, safe_stops, cruise_commands, rejected);
    return rejected == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char **argv) {
    const char *shm_path = "/dev/shm/qnx_ivshmem";
    const char *mode = (argc > 1) ? argv[1] : "demo";
    uint32_t count = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 10) : 5u;

    int fd = -1;
#ifdef IVSHMEM_DOORBELL
    const char *sock_path = getenv("IVSHMEM_SOCK");
    if (sock_path && db_connect(sock_path) == 0) {
        fd = g_db_shm_fd;
        fprintf(stderr, "[linux_host] doorbell enabled via %s (peer id %lld)\n", sock_path, (long long)g_db_my_id);
    } else if (sock_path) {
        fprintf(stderr, "[linux_host] doorbell setup failed; falling back to %s\n", shm_path);
    }
#endif
    if (fd < 0) fd = open(shm_path, O_RDWR);
    if (fd < 0) {
        perror("open(/dev/shm/qnx_ivshmem)");
        return EXIT_FAILURE;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < (off_t)(1024 * 1024)) {
        fprintf(stderr, "[linux_host] %s must be at least 1 MiB (BAR2 size)\n", shm_path);
        close(fd);
        return EXIT_FAILURE;
    }
    void *ptr = mmap(NULL, 1024 * 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return EXIT_FAILURE;
    }
    ivshmem_shm_t *shm = (ivshmem_shm_t *)ptr;
    if (strcmp(mode, "corrupt") != 0 && strcmp(mode, "actuator") != 0 && strcmp(mode, "hostile") != 0) {
        init_shm(shm);
    }

    if (strcmp(mode, "actuator") == 0) {
        int rc = run_actuator_sim(shm, count == 0 ? 1800u : count);
        munmap(ptr, 1024 * 1024);
        close(fd);
        return rc;
    } else if (strcmp(mode, "demo") == 0) {
        for (uint32_t i = 1; i <= count; i++) {
            ivshmem_msg_t m;
            memset(&m, 0, sizeof(m));
            m.seq = i;
            m.kind = 1;
            int plen = snprintf((char *)m.data, IVSHMEM_PAYLOAD_MAX, "amr-vel=%u.%u", 1 + (i % 3), i % 10);
            m.len = (plen > 0) ? (uint32_t)(plen < (int)IVSHMEM_PAYLOAD_MAX ? plen : (int)IVSHMEM_PAYLOAD_MAX - 1) : 0;
            m.crc = ivshmem_crc32_lite(&m);
            if (push_l2q(shm, &m) != 0) goto fail;

            ivshmem_msg_t ack;
            if (pop_q2l(shm, &ack, 2000) != 0) {
                fprintf(stderr, "[linux_host] timeout waiting for ack seq=%u\n", i);
                munmap(ptr, 1024 * 1024);
                close(fd);
                return EXIT_FAILURE;
            }
            printf("[linux_host] sent seq=%u -> ack=\"%.*s\" (crc_ok=%d)\n",
                   i,
                   (int)(ack.len < IVSHMEM_PAYLOAD_MAX ? ack.len : IVSHMEM_PAYLOAD_MAX),
                   (const char *)ack.data,
                   ivshmem_crc32_lite(&ack) == ack.crc);
        }
    } else if (strcmp(mode, "blast") == 0) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (uint32_t i = 1; i <= count; i++) {
            ivshmem_msg_t m;
            memset(&m, 0, sizeof(m));
            m.seq = i;
            m.kind = 1;
            m.len = 8;
            memcpy(m.data, "telem-01", 8);
            m.crc = ivshmem_crc32_lite(&m);
            if (push_l2q(shm, &m) != 0) goto fail;
        }
        struct timespec w0, w1;
        clock_gettime(CLOCK_MONOTONIC, &w0);
        while (shm->l2q.tail != shm->l2q.head) {
            usleep(50);
            clock_gettime(CLOCK_MONOTONIC, &w1);
            if (ns_diff(&w0, &w1) > PUSH_TIMEOUT_NS) {
                fprintf(stderr, "[linux_host] QNX did not drain l2q within 2s\n");
                goto fail;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms = (double)ns_diff(&t0, &t1) / 1e6;
        printf("[linux_host] BLAST msgs=%u elapsed_ms=%.2f rate=%.0f msg/s\n",
               count, ms, (double)count / (ms / 1000.0));
    } else if (strcmp(mode, "rtt") == 0) {
        if (count == 0) {
            fprintf(stderr, "[linux_host] rtt needs count >= 1\n");
            goto fail;
        }
        long long *samples = calloc(count, sizeof(long long));
        if (!samples) return EXIT_FAILURE;
        for (uint32_t i = 1; i <= count; i++) {
            ivshmem_msg_t m, ack;
            memset(&m, 0, sizeof(m));
            m.seq = i;
            m.kind = 2;
            m.len = 4;
            memcpy(m.data, "ping", 4);
            m.crc = ivshmem_crc32_lite(&m);

            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            if (push_l2q(shm, &m) != 0) goto fail;
            if (pop_q2l(shm, &ack, 2000) != 0 || ack.seq != i || ivshmem_crc32_lite(&ack) != ack.crc) {
                fprintf(stderr, "[linux_host] RTT failed at seq=%u\n", i);
                free(samples);
                munmap(ptr, 1024 * 1024);
                close(fd);
                return EXIT_FAILURE;
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            samples[i - 1] = ns_diff(&t0, &t1);
        }
        qsort(samples, count, sizeof(long long), cmp_ll);
        double p50_us = (double)samples[count / 2] / 1000.0;
        double p99_us = (double)samples[(count * 99) / 100] / 1000.0;
        double max_us = (double)samples[count - 1] / 1000.0;
        printf("[linux_host] RTT samples=%u p50=%.2fus p99=%.2fus max=%.2fus\n",
               count, p50_us, p99_us, max_us);
        free(samples);
    } else if (strcmp(mode, "planner") == 0) {
        /* Stream 100 Hz planner commands for count*10ms */
        for (uint32_t i = 1; i <= count; i++) {
            ivshmem_msg_t m;
            memset(&m, 0, sizeof(m));
            m.seq = i;
            m.kind = 4; /* PLANNER_CMD */
            int plen = snprintf((char *)m.data, IVSHMEM_PAYLOAD_MAX,
                                "dist=%u;v_cms=150", 180 + (i % 60));
            m.len = (plen > 0) ? (uint32_t)(plen < (int)IVSHMEM_PAYLOAD_MAX ? plen : (int)IVSHMEM_PAYLOAD_MAX - 1) : 0;
            m.crc = ivshmem_crc32_lite(&m);
            if (push_l2q(shm, &m) != 0) goto fail;
            usleep(10000); /* 100 Hz */
        }
        printf("[linux_host] planner streamed %u frames (100 Hz)\n", count);
    } else if (strcmp(mode, "verify") == 0) {
        /* Pipelined echo with exact per-message checks (QNX driver must be in mode=echo). */
        const uint32_t window = 32;
        uint32_t sent = 0, got = 0, bad = 0;
        while (got < count) {
            while (sent < count && sent - got < window) {
                ivshmem_msg_t m;
                fill_verify_msg(&m, sent + 1);
                if (push_l2q(shm, &m) != 0) goto fail;
                sent++;
            }
            ivshmem_msg_t ack, want;
            if (pop_q2l(shm, &ack, 2000) != 0) {
                fprintf(stderr, "[linux_host] VERIFY timeout after %u acks\n", got);
                goto fail;
            }
            got++;
            fill_verify_msg(&want, got);
            want.kind = 3;
            want.crc = ivshmem_crc32_lite(&want);
            if (memcmp(&ack, &want, sizeof(ack)) != 0) {
                if (bad++ < 5) fprintf(stderr, "[linux_host] VERIFY mismatch at seq=%u (got seq=%u)\n", got, ack.seq);
            }
        }
        printf("[linux_host] VERIFY msgs=%u mismatches=%u\n", count, bad);
        if (bad) goto fail;
    } else if (strcmp(mode, "fuzz") == 0) {
        /* Mix valid frames with single-bit-flipped / oversize-len frames. CRC-32 detects every
         * single-bit error, so QNX must count exactly `bad` rejects and `good` accepts. */
        uint32_t rng = 0x12345678u, good = 0, badn = 0;
        for (uint32_t i = 1; i <= count; i++) {
            ivshmem_msg_t m;
            fill_verify_msg(&m, i);
            m.kind = 1;
            m.crc = ivshmem_crc32_lite(&m);
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            if ((rng & 3u) == 0) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                if ((rng & 7u) == 0) {
                    m.len = IVSHMEM_PAYLOAD_MAX + 1u + (rng >> 8) % 1000u; /* oversize len */
                } else {
                    uint32_t bit = (rng >> 3) % (8u * 16u + 8u * m.len); /* header or live payload */
                    ((uint8_t *)&m)[bit / 8] ^= (uint8_t)(1u << (bit % 8));
                }
                badn++;
            } else {
                good++;
            }
            if (push_l2q(shm, &m) != 0) goto fail;
        }
        while (shm->l2q.tail != shm->l2q.head) usleep(50);
        printf("[linux_host] FUZZ sent=%u good=%u bad=%u\n", count, good, badn);
    } else if (strcmp(mode, "hostile") == 0) {
        /* Misbehaving peer: leave head/tail impossibly far apart, then repair them. */
        uint32_t t = shm->l2q.tail;
        shm->l2q.head = t - 16u;               /* depth ~ 4 billion */
        usleep(300000);
        t = shm->l2q.tail;
        shm->l2q.head = t + CAP_JUNK;          /* depth just over capacity */
        usleep(300000);
        shm->l2q.head = shm->l2q.tail;         /* repair: empty ring */
        shm->q2l.head = shm->q2l.tail + 0x80000000u; /* corrupt the reverse ring too */
        usleep(100000);
        shm->q2l.tail = shm->q2l.head;
        printf("[linux_host] hostile indices injected and repaired\n");
    } else if (strcmp(mode, "corrupt") == 0) {
        /* Inject a deliberate bad-CRC frame without resetting ring */
        ivshmem_msg_t m;
        memset(&m, 0, sizeof(m));
        m.seq = 9999;
        m.kind = 4;
        int plen = snprintf((char *)m.data, IVSHMEM_PAYLOAD_MAX, "dist=200;v_cms=150");
        m.len = (plen > 0) ? (uint32_t)(plen < (int)IVSHMEM_PAYLOAD_MAX ? plen : (int)IVSHMEM_PAYLOAD_MAX - 1) : 0;
        m.crc = 0xDEADBEEFu; /* Deliberately corrupt CRC */
        if (push_l2q(shm, &m) != 0) goto fail;
        printf("[linux_host] injected 1 bad-CRC frame\n");
    } else {
        fprintf(stderr, "Usage: %s <demo|blast|rtt|planner|corrupt|actuator> [count_or_duration_ms]\n", argv[0]);
        munmap(ptr, 1024 * 1024);
        close(fd);
        return EXIT_FAILURE;
    }

    munmap(ptr, 1024 * 1024);
    close(fd);
    return EXIT_SUCCESS;

fail:
    munmap(ptr, 1024 * 1024);
    close(fd);
    return EXIT_FAILURE;
}
