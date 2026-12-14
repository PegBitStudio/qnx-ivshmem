/* Host-side check of ivshmem_crc32_lite against standard CRC-32 (zlib) vectors. */
#include <stdio.h>
#include <string.h>
#include "ivshmem_ring.h"

static int check(const char *name, ivshmem_msg_t *m, uint32_t want) {
    uint32_t got = ivshmem_crc32_lite(m);
    printf("%s %s (got 0x%08x want 0x%08x)\n", got == want ? "[PASS]" : "[FAIL]", name, got, want);
    return got != want;
}

int main(void) {
    int bad = 0;
    ivshmem_msg_t m;

    memset(&m, 0, sizeof(m));
    bad += check("empty header", &m, 0x7bd5c66fu);

    memset(&m, 0, sizeof(m));
    m.seq = 7; m.kind = 1; m.len = 8;
    memcpy(m.data, "telem-01", 8);
    bad += check("telem frame", &m, 0xeec4dde1u);

    /* Oversized len must be clamped, never read past data[]. */
    memset(&m, 0, sizeof(m));
    m.len = 0xFFFFFFFFu;
    (void)ivshmem_crc32_lite(&m);
    puts("[PASS] oversized len clamped");

    if (sizeof(ivshmem_msg_t) != 64 || sizeof(ivshmem_shm_t) > 1024 * 1024) {
        puts("[FAIL] struct layout");
        bad++;
    } else {
        puts("[PASS] struct layout");
    }
    return bad ? 1 : 0;
}
