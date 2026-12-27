// SPDX-License-Identifier: GPL-2.0-only
/* Run the same Rely userspace ABI exercise as ARM and AArch64 binaries. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "linux/ashmem.h"
#include "linux/ion.h"

#define REQUIRE(expr) do { if (!(expr)) { \
	fprintf(stderr, "%zu-bit: %s:%d: %s (%s)\n", sizeof(void *) * 8, \
		__FILE__, __LINE__, #expr, strerror(errno)); exit(1); } } while (0)

static void ashmem(void)
{
	struct ashmem_pin range = { .len = 4096 };
	char name[ASHMEM_NAME_LEN] = {};
	int fd = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
	char *a, *b, *copy;

	REQUIRE(fd >= 0);
	REQUIRE(ioctl(fd, ASHMEM_SET_NAME, "pissarro-test") == 0);
	REQUIRE(ioctl(fd, ASHMEM_GET_NAME, name) == 0 && !strcmp(name, "pissarro-test"));
	REQUIRE(ioctl(fd, ASHMEM_SET_SIZE, 8192UL) == 0);
	REQUIRE(ioctl(fd, ASHMEM_GET_SIZE) == 8192);
	a = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	REQUIRE(a != MAP_FAILED);
	a[4101] = 42;
	copy = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 4096);
	REQUIRE(copy != MAP_FAILED && copy[5] == 42);
	copy[5] = 7;
	REQUIRE(a[4101] == 42 && copy[5] == 7);
	munmap(copy, 4096);
	REQUIRE(mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 4096) == MAP_FAILED && errno == EINVAL);
	REQUIRE(ioctl(fd, ASHMEM_SET_SIZE, 4096UL) < 0 && errno == EINVAL);
	REQUIRE(ioctl(fd, ASHMEM_UNPIN, &range) == 0);
	REQUIRE(ioctl(fd, ASHMEM_GET_PIN_STATUS, &range) == ASHMEM_IS_UNPINNED);
	REQUIRE(ioctl(fd, ASHMEM_PIN, &range) == ASHMEM_NOT_PURGED);
	REQUIRE(ioctl(fd, ASHMEM_GET_PIN_STATUS, &range) == ASHMEM_IS_PINNED);
	REQUIRE(ioctl(fd, ASHMEM_SET_PROT_MASK, (unsigned long)PROT_READ) == 0);
	REQUIRE(ioctl(fd, ASHMEM_SET_PROT_MASK, (unsigned long)(PROT_READ | PROT_WRITE)) < 0 && errno == EINVAL);
	REQUIRE(mmap(NULL, 8192, PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
	b = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
	REQUIRE(b != MAP_FAILED && b[4101] == 42);
	REQUIRE(mprotect(b, 8192, PROT_WRITE) < 0 && errno == EACCES);
	REQUIRE(mprotect(b, 8192, PROT_EXEC) < 0 && errno == EACCES);
	close(fd);
	a[4101] = 43;
	REQUIRE(b[4101] == 43);
	munmap(a, 8192);
	munmap(b, 8192);
}

static void exchange(int owner, int importer, unsigned mask, unsigned flags)
{
	struct ion_allocation_data a = { .len = 4097, .align = 4096,
		.heap_id_mask = mask, .flags = flags };
	struct ion_fd_data share = {}, in = {}, again;
	struct ion_handle_data release;
	struct {
		unsigned sys_cmd;
		struct {
			union { int handle; void *kernel_handle; };
			void *addr;
			unsigned size, type;
			uint64_t iova;
		} cache;
	} req = {};
	struct ion_custom_data custom = { .arg = (unsigned long)&req };
	unsigned char *p, *q;

	REQUIRE(ioctl(owner, ION_IOC_ALLOC, &a) == 0 && a.handle > 0);
	share.handle = a.handle;
	REQUIRE(ioctl(importer, ION_IOC_SHARE, &share) < 0 && errno == EINVAL);
	REQUIRE(ioctl(owner, ION_IOC_SHARE, &share) == 0);
	REQUIRE(fcntl(share.fd, F_GETFD) & FD_CLOEXEC);
	p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, share.fd, 0);
	REQUIRE(p != MAP_FAILED && !p[0] && !p[8191]);
	p[8191] = 0xad;
	REQUIRE(ioctl(owner, ION_IOC_SYNC, &share) == 0);
	req.cache.handle = a.handle;
	req.cache.size = 8192;
	req.cache.type = 2;
	REQUIRE(ioctl(owner, ION_IOC_CUSTOM, &custom) == 0);
	release.handle = a.handle;
	REQUIRE(ioctl(owner, ION_IOC_FREE, &release) == 0);
	REQUIRE(ioctl(owner, ION_IOC_FREE, &release) < 0 && errno == EINVAL);
	in.fd = share.fd;
	REQUIRE(ioctl(importer, ION_IOC_IMPORT, &in) == 0);
	again.fd = share.fd;
	REQUIRE(ioctl(importer, ION_IOC_IMPORT, &again) == 0 && again.handle == in.handle);
	close(share.fd);
	release.handle = in.handle;
	REQUIRE(ioctl(importer, ION_IOC_FREE, &release) == 0);
	REQUIRE(ioctl(importer, ION_IOC_MAP, &in) == 0);
	REQUIRE(ioctl(importer, ION_IOC_FREE, &release) == 0);
	q = mmap(NULL, 8192, PROT_READ, MAP_SHARED, in.fd, 0);
	REQUIRE(q != MAP_FAILED && q[8191] == 0xad);
	close(in.fd);
	p[4096] = 11;
	REQUIRE(q[4096] == 11);
	munmap(p, 8192);
	munmap(q, 8192);
}

static void ion(void)
{
	int owner = open("/dev/ion", O_RDWR | O_CLOEXEC);
	int importer = open("/dev/ion", O_RDWR | O_CLOEXEC);
	struct ion_heap_data heaps[3];
	struct ion_heap_query query = {};
	struct ion_allocation_data a = { .heap_id_mask = 1 };

	REQUIRE(owner >= 0 && importer >= 0);
	REQUIRE(ioctl(owner, ION_IOC_HEAP_QUERY, &query) == 0 && query.cnt == 3);
	query.heaps = (uintptr_t)heaps;
	REQUIRE(ioctl(owner, ION_IOC_HEAP_QUERY, &query) == 0);
	REQUIRE(heaps[0].heap_id == 12 && heaps[1].heap_id == 10 && heaps[2].heap_id == 0);
	REQUIRE(!strcmp(heaps[1].name, "ion_mm_heap"));
	REQUIRE(ioctl(owner, ION_IOC_ALLOC, &a) < 0 && errno == EINVAL);
	a.len = 4096;
	a.heap_id_mask = (1U << 13) | (1U << 10);
	REQUIRE(ioctl(owner, ION_IOC_ALLOC, &a) < 0 && errno == EOPNOTSUPP);
	a.heap_id_mask = 1U << 16;
	REQUIRE(ioctl(owner, ION_IOC_ALLOC, &a) < 0 && errno == EOPNOTSUPP);
	exchange(owner, importer, 1, ION_FLAG_CACHED);
	exchange(owner, importer, 1U << 10, 0);
	exchange(owner, importer, 1U << 12, ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC);
	exchange(owner, importer, ~0U, 0);
	close(importer);
	close(owner);
}

int main(void)
{
	ashmem();
	ion();
	printf("%zu-bit ashmem mappings, ION handles and DMA-BUF sharing passed\n", sizeof(void *) * 8);
	return 0;
}
