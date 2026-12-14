QNX_CC = qcc
# DOORBELL=1 enables the optional ivshmem-doorbell interrupt path (needs ivshmem-server).
DB_FLAGS = $(if $(DOORBELL),-DIVSHMEM_DOORBELL,)
QNX_CFLAGS = -Vgcc_ntox86_64 -Wall -Wextra -O2 -Iinclude $(DB_FLAGS)
HOST_CC = gcc
HOST_CFLAGS = -Wall -Wextra -O2 -Iinclude $(DB_FLAGS)

QNX_BINS = build/qnx/ivshmem_drv build/qnx/ivshmem_client build/qnx/ivshmem_safety
HOST_BINS = build/linux/ivshmem_host

all: $(QNX_BINS) $(HOST_BINS)

build/qnx:
	mkdir -p build/qnx

build/linux:
	mkdir -p build/linux

build/qnx/ivshmem_drv: qnx/ivshmem_drv.c include/ivshmem_ring.h | build/qnx
	$(QNX_CC) $(QNX_CFLAGS) -o $@ $< -lpci

build/qnx/ivshmem_client: qnx/ivshmem_client.c include/ivshmem_ring.h | build/qnx
	$(QNX_CC) $(QNX_CFLAGS) -o $@ $<

build/qnx/ivshmem_safety: qnx/ivshmem_safety.c include/ivshmem_ring.h | build/qnx
	$(QNX_CC) $(QNX_CFLAGS) -o $@ $<

build/linux/ivshmem_host: linux/ivshmem_host.c include/ivshmem_ring.h | build/linux
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $<

build/linux/test_crc: tests/test_crc.c include/ivshmem_ring.h | build/linux
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $<

test: build/linux/test_crc build/linux/ivshmem_host
	./build/linux/test_crc

audit: all
	bash scripts/audit.sh

stress: all
	bash scripts/stress.sh

clean:
	rm -rf build

.PHONY: all audit stress clean test
