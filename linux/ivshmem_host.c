#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

static void init_shm(ivshmem_shm_t *shm) {
    memset((void *)&shm->l2q, 0, sizeof(shm->l2q));
    memset((void *)&shm->q2l, 0, sizeof(shm->q2l));
    shm->ring_cap = IVSHMEM_RING_CAP;
    shm->linux_ready = 1;
    __sync_synchronize();
    shm->magic = IVSHMEM_MAGIC;
}

#define PUSH_TIMEOUT_NS 2000000000LL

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

    int fd = open(shm_path, O_RDWR);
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
    if (strcmp(mode, "corrupt") != 0 && strcmp(mode, "actuator") != 0) {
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
