#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ivshmem_ring.h"

int main(int argc, char **argv) {
    int count = (argc > 1) ? atoi(argv[1]) : 5;
    if (count <= 0) count = 5;

    int fd = open(IVSHMEM_DEV_PATH, O_RDWR);
    if (fd < 0) {
        perror("open(" IVSHMEM_DEV_PATH ")");
        return EXIT_FAILURE;
    }

    int received = 0;
    while (received < count) {
        ivshmem_msg_t msg;
        ssize_t n = read(fd, &msg, sizeof(msg));
        if (n < 0) {
            if (errno == EAGAIN) {
                usleep(1000);
                continue;
            }
            perror("read");
            close(fd);
            return EXIT_FAILURE;
        }
        if (n == (ssize_t)sizeof(msg)) {
            received++;
            printf("[qnx_client] rx seq=%u kind=%u len=%u data=\"%.*s\"\n",
                   msg.seq, msg.kind, msg.len,
                   (int)(msg.len < IVSHMEM_PAYLOAD_MAX ? msg.len : IVSHMEM_PAYLOAD_MAX),
                   (const char *)msg.data);

            /* Echo ack back through /dev/ivshmem0 */
            ivshmem_msg_t ack;
            memset(&ack, 0, sizeof(ack));
            ack.seq = msg.seq;
            ack.kind = 3;
            int alen = snprintf((char *)ack.data, IVSHMEM_PAYLOAD_MAX, "qnx-ack-%u", msg.seq);
            ack.len = (alen > 0) ? (uint32_t)alen : 0;
            ssize_t w = write(fd, &ack, sizeof(ack));
            if (w != (ssize_t)sizeof(ack)) {
                perror("write(ack)");
            }
        }
    }

    close(fd);
    printf("[qnx_client] handled %d messages via %s\n", received, IVSHMEM_DEV_PATH);
    return EXIT_SUCCESS;
}
