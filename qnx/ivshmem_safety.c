#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ivshmem_ring.h"

#define WATCHDOG_TIMEOUT_MS 25
#define LOOP_PERIOD_US      5000
#define STARTUP_GRACE_MS    500  /* no frame this long after start -> SAFE_STOP */
#define RECOVERY_FRAMES     3    /* consecutive valid frames needed to leave SAFE_STOP */

typedef enum {
    STATE_INIT = 0,
    STATE_CRUISE = 1,
    STATE_SAFE_STOP = 2
} safety_state_t;

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static long ms_diff(const struct timespec *a, const struct timespec *b) {
    return (b->tv_sec - a->tv_sec) * 1000L +
           (b->tv_nsec - a->tv_nsec) / 1000000L;
}

static void send_ack(int fd, uint32_t seq, const char *state_name, int v_cms) {
    ivshmem_msg_t ack;
    memset(&ack, 0, sizeof(ack));
    ack.seq = seq;
    ack.kind = 5; /* SAFETY_ACK */
    int len = snprintf((char *)ack.data, IVSHMEM_PAYLOAD_MAX,
                       "state=%s;v_cms=%d", state_name, v_cms);
    ack.len = (len > 0) ? (uint32_t)len : 0;
    (void)write(fd, &ack, sizeof(ack));
}

int main(int argc, char **argv) {
    int run_ms = (argc > 1) ? atoi(argv[1]) : 2500;
    if (run_ms <= 0) run_ms = 2500;

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    int fd = open(IVSHMEM_DEV_PATH, O_RDWR);
    if (fd < 0) {
        perror("open(" IVSHMEM_DEV_PATH ")");
        return EXIT_FAILURE;
    }

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 20;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        perror("sched_setscheduler(SCHED_FIFO, 20)");
        fprintf(stderr, "[qnx_safety] cannot verify real-time scheduling; refusing safety demo\n");
        close(fd);
        return EXIT_FAILURE;
    }
    int active_policy = sched_getscheduler(0);
    if (active_policy != SCHED_FIFO) {
        fprintf(stderr, "[qnx_safety] requested SCHED_FIFO but active policy=%d; refusing safety demo\n",
                active_policy);
        close(fd);
        return EXIT_FAILURE;
    }

    ivshmem_stats_t st;
    if (devctl(fd, DCMD_IVSHMEM_GET_STATS, &st, sizeof(st), NULL) == 0) {
        printf("[qnx_safety] devctl BAR2=0x%llx (%llu KB) verified_policy=SCHED_FIFO prio=%d\n",
               (unsigned long long)st.bar2_addr,
               (unsigned long long)(st.bar2_size / 1024),
               sp.sched_priority);
    }

    struct timespec start_ts, last_rx_ts, now_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    last_rx_ts = start_ts;

    safety_state_t state = STATE_INIT;
    unsigned long malformed = 0, frames_ok = 0, bad_crc = 0, safe_stops = 0, recoveries = 0;
    uint32_t last_seq = 0;
    unsigned int good_streak = 0;

    printf("[qnx_safety] supervising %s (watchdog=%dms)\n",
           IVSHMEM_DEV_PATH, WATCHDOG_TIMEOUT_MS);
    fflush(stdout);

    while (g_running) {
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        if (ms_diff(&start_ts, &now_ts) >= run_ms) {
            break;
        }

        ivshmem_msg_t msg;
        ssize_t n = read(fd, &msg, sizeof(msg));
        if (n == (ssize_t)sizeof(msg)) {
            int dist = 0, v_cms = 0;
            /* CRC already validated len <= IVSHMEM_PAYLOAD_MAX; terminate at len, not at the end. */
            char text[IVSHMEM_PAYLOAD_MAX + 1];
            uint32_t tl = (msg.len <= IVSHMEM_PAYLOAD_MAX) ? msg.len : IVSHMEM_PAYLOAD_MAX;
            memcpy(text, msg.data, tl);
            text[tl] = '\0';
            if (msg.kind == 4 &&
                sscanf(text, "dist=%d;v_cms=%d", &dist, &v_cms) == 2 &&
                dist >= 50 && v_cms >= 0 && v_cms <= 300) {
                frames_ok++;
                last_seq = msg.seq;
                last_rx_ts = now_ts;
                if (state == STATE_SAFE_STOP && ++good_streak < RECOVERY_FRAMES) {
                    goto next_iter; /* debounce: stay in SAFE_STOP */
                }
                if (state == STATE_SAFE_STOP) {
                    recoveries++;
                    printf("[%5ldms] [qnx_safety] RECOVERED seq=%u dist=%dcm v=%dcms -> CRUISE\n",
                           ms_diff(&start_ts, &now_ts), msg.seq, dist, v_cms);
                    fflush(stdout);
                } else if (state == STATE_INIT) {
                    printf("[%5ldms] [qnx_safety] ONLINE seq=%u dist=%dcm v=%dcms -> CRUISE\n",
                           ms_diff(&start_ts, &now_ts), msg.seq, dist, v_cms);
                    fflush(stdout);
                }
                state = STATE_CRUISE;
                good_streak = 0;
                send_ack(fd, msg.seq, "CRUISE", v_cms);
            } else {
                malformed++;
            }
        } else if (n < 0 && errno == EBADMSG) {
            bad_crc++;
            good_streak = 0;
            if (state != STATE_SAFE_STOP) {
                safe_stops++;
                state = STATE_SAFE_STOP;
            }
            printf("[%5ldms] [qnx_safety] REJECT_BAD_CRC -> SAFE_STOP (v=0)\n",
                   ms_diff(&start_ts, &now_ts));
            fflush(stdout);
            send_ack(fd, last_seq, "SAFE_STOP", 0);
        }

        if (state == STATE_INIT && ms_diff(&start_ts, &now_ts) > STARTUP_GRACE_MS) {
            safe_stops++;
            state = STATE_SAFE_STOP;
            good_streak = 0;
            printf("[%5ldms] [qnx_safety] NO_LINUX_HEARTBEAT at startup (> %dms) -> SAFE_STOP (v=0)\n",
                   ms_diff(&start_ts, &now_ts), STARTUP_GRACE_MS);
            fflush(stdout);
            send_ack(fd, last_seq, "SAFE_STOP", 0);
        }

        if (state == STATE_CRUISE) {
            long age = ms_diff(&last_rx_ts, &now_ts);
            if (age > WATCHDOG_TIMEOUT_MS) {
                safe_stops++;
                state = STATE_SAFE_STOP;
                good_streak = 0;
                printf("[%5ldms] [qnx_safety] LINUX_HEARTBEAT_TIMEOUT (%ldms > %dms) -> SAFE_STOP (v=0)\n",
                       ms_diff(&start_ts, &now_ts), age, WATCHDOG_TIMEOUT_MS);
                fflush(stdout);
                send_ack(fd, last_seq, "SAFE_STOP", 0);
            }
        }

next_iter:
        usleep(LOOP_PERIOD_US);
    }

    close(fd);
    printf("[qnx_safety] summary: frames_ok=%lu bad_crc=%lu malformed=%lu safe_stops=%lu recoveries=%lu\n",
           frames_ok, bad_crc, malformed, safe_stops, recoveries);
    return EXIT_SUCCESS;
}
