// SPDX-License-Identifier: GPL-2.0-only
/* Both Android ABIs run against the F2FS volume left mounted by storage.c. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <linux/fsverity.h>
#include <linux/incrementalfs.h>
#include <linux/keyctl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { perror(#expr); exit(1); } } while (0)
#define PTR(x) ((uintptr_t)(x))
#define BLOCK INCFS_DATA_FILE_BLOCK_SIZE
#define VIEW "/data/incfs"
#define APK VIEW "/app/base.apk"
#define INCOMPLETE VIEW "/.incomplete/ab000000000000000000000000000000"
#define REQUIRED "/proc/sys/fs/verity/require_signatures"

static unsigned char payload[BLOCK + 117], signature[16384];
static const incfs_uuid_t uuid = { .bytes = { 0xab } };

static size_t load(const char *path, void *buf, size_t capacity)
{
	int fd = open(path, O_RDONLY);
	struct stat st;

	CHECK(fd >= 0 && !fstat(fd, &st) && st.st_size > 0 && (size_t)st.st_size <= capacity);
	CHECK(read(fd, buf, st.st_size) == st.st_size);
	close(fd);
	return st.st_size;
}

static void require_signatures(int enable)
{
	int fd = open(REQUIRED, O_WRONLY);

	CHECK(fd >= 0 && write(fd, enable ? "1" : "0", 1) == 1);
	close(fd);
}

static void fill_apk(int cmd, int fd)
{
	struct incfs_fill_block block = { .data = PTR(payload), .data_len = BLOCK };
	struct incfs_fill_blocks fill = { .count = 1, .fill_blocks = PTR(&block) };
	struct incfs_permit_fill permit = { .file_descriptor = fd };
	struct incfs_get_block_count_args count = {};
	struct incfs_pending_read_info2 pending;
	struct pollfd pfd = { .fd = cmd, .events = POLLIN };
	int status;

	CHECK(!access(INCOMPLETE, F_OK));
	CHECK(ioctl(fd, INCFS_IOC_FILL_BLOCKS, &fill) == -1 && errno == EPERM);
	CHECK(!ioctl(cmd, INCFS_IOC_PERMIT_FILL, &permit));
	CHECK(ioctl(fd, INCFS_IOC_FILL_BLOCKS, &fill) == 1);
	CHECK(!ioctl(fd, INCFS_IOC_GET_BLOCK_COUNT, &count));
	CHECK(count.total_data_blocks_out == 2 && count.filled_data_blocks_out == 1);

	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		unsigned char tail[sizeof(payload) - BLOCK];
		CHECK(pread(fd, tail, sizeof(tail), BLOCK) == sizeof(tail));
		CHECK(!memcmp(tail, payload + BLOCK, sizeof(tail)));
		_exit(0);
	}
	CHECK(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN));
	CHECK(read(cmd, &pending, sizeof(pending)) == sizeof(pending));
	CHECK(!memcmp(&pending.file_id, &uuid, sizeof(uuid)) && pending.uid == getuid() && pending.block_index == 1);
	block.block_index = 1;
	block.data = PTR(payload + BLOCK);
	block.data_len = sizeof(payload) - BLOCK;
	CHECK(ioctl(fd, INCFS_IOC_FILL_BLOCKS, &fill) == 1);
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	CHECK(!ioctl(fd, INCFS_IOC_GET_BLOCK_COUNT, &count) && count.filled_data_blocks_out == 2);
	CHECK(access(INCOMPLETE, F_OK) == -1 && errno == ENOENT);
}

static void mapped_slice(int cmd)
{
	struct incfs_create_mapped_file_args map = {
		.source_file_id = uuid, .source_offset = BLOCK, .size = UINT64_MAX,
		.mode = 0444, .file_name = PTR("slice"),
	};

	CHECK(ioctl(cmd, INCFS_IOC_CREATE_MAPPED_FILE, &map) == -1 && errno == EINVAL);
	map.size = 37;
	CHECK(!ioctl(cmd, INCFS_IOC_CREATE_MAPPED_FILE, &map));
	int fd = open(VIEW "/slice", O_RDONLY);
	CHECK(fd >= 0);
	unsigned char *p = mmap(NULL, BLOCK, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(p != MAP_FAILED && !memcmp(p, payload + BLOCK, map.size));
	for (size_t i = map.size; i < BLOCK; i++)
		CHECK(p[i] == 0);
	CHECK(!munmap(p, BLOCK));
	close(fd);
}

static size_t sign_apk(int fd)
{
	struct fsverity_enable_arg enable = {
		.version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256, .block_size = BLOCK,
	};
	int flags;

	require_signatures(1);
	CHECK(ioctl(fd, FS_IOC_ENABLE_VERITY, &enable) == -1 && errno == EPERM);
	enable.sig_ptr = PTR(signature);
	enable.sig_size = load("/other.sig", signature, sizeof(signature));
	CHECK(ioctl(fd, FS_IOC_ENABLE_VERITY, &enable) == -1 && errno == EKEYREJECTED);
	flags = FS_VERITY_FL;
	CHECK(ioctl(fd, FS_IOC_SETFLAGS, &flags) == -1);
	CHECK(!ioctl(fd, FS_IOC_GETFLAGS, &flags) && !(flags & FS_VERITY_FL));
	enable.sig_size = load("/incfs.sig", signature, sizeof(signature));
	CHECK(!ioctl(fd, FS_IOC_ENABLE_VERITY, &enable));
	CHECK(ioctl(fd, FS_IOC_ENABLE_VERITY, &enable) == -1 && errno == EEXIST);
	return enable.sig_size;
}

static void verify_apk(size_t siglen)
{
	unsigned char buf[sizeof(signature)];
	struct fsverity_read_metadata_arg meta = {
		.metadata_type = FS_VERITY_METADATA_TYPE_SIGNATURE, .buf_ptr = PTR(buf), .length = sizeof(buf),
	};
	union {
		struct fsverity_digest digest;
		unsigned char bytes[sizeof(struct fsverity_digest) + 32];
	} measured = {};
	int flags, fd = open(APK, O_RDONLY);

	CHECK(fd >= 0 && !ioctl(fd, FS_IOC_GETFLAGS, &flags) && (flags & FS_VERITY_FL));
	measured.digest.digest_size = 32;
	CHECK(!ioctl(fd, FS_IOC_MEASURE_VERITY, &measured));
	CHECK(measured.digest.digest_algorithm == FS_VERITY_HASH_ALG_SHA256 && measured.digest.digest_size == 32);
	CHECK(ioctl(fd, FS_IOC_READ_VERITY_METADATA, &meta) == (int)siglen && !memcmp(buf, signature, siglen));
	meta.metadata_type = FS_VERITY_METADATA_TYPE_MERKLE_TREE;
	CHECK(ioctl(fd, FS_IOC_READ_VERITY_METADATA, &meta) == BLOCK);
	CHECK(read(fd, buf, sizeof(buf)) == sizeof(payload) && !memcmp(buf, payload, sizeof(payload)));
	close(fd);
}

int main(void)
{
	const char *opts = "report_uid,read_timeout_ms=10000,readahead=0";
	struct incfs_new_file_args args = {
		.file_id = uuid, .size = sizeof(payload), .mode = 0444,
		.file_name = PTR("base.apk"), .directory_path = PTR("app"),
	};
	char backing[64];
	unsigned int bits = sizeof(void *) * CHAR_BIT;

	snprintf(backing, sizeof(backing), "/data/ce/incfs%u", bits);
	CHECK(load("/incfs-payload", payload, sizeof(payload)) == sizeof(payload));
	CHECK(!access("/sys/fs/" INCFS_NAME "/features/v2", R_OK));
	CHECK(!mkdir(backing, 0700) && !mkdir(VIEW, 0700));
	CHECK(mount("/data/nonexistent", VIEW, INCFS_NAME, MS_NOSUID | MS_NODEV, opts) == -1 && errno == ENOENT);
	CHECK(!mount(backing, VIEW, INCFS_NAME, MS_NOSUID | MS_NODEV, opts));
	CHECK(!mkdir(VIEW "/app", 0700));
	int cmd = open(VIEW "/" INCFS_PENDING_READS_FILENAME, O_RDONLY);
	CHECK(cmd >= 0 && !ioctl(cmd, INCFS_IOC_CREATE_FILE, &args));
	CHECK(ioctl(cmd, INCFS_IOC_CREATE_FILE, &args) == -1 && errno == EEXIST);
	int fd = open(APK, O_RDONLY);
	CHECK(fd >= 0);
	fill_apk(cmd, fd);
	size_t certlen = load("/incfs-cert.der", signature, sizeof(signature));
	long key = syscall(SYS_add_key, "asymmetric", NULL, signature, certlen, KEY_SPEC_FS_VERITY_KEYRING);
	CHECK(key > 0);
	size_t siglen = sign_apk(fd);
	mapped_slice(cmd);
	close(fd);
	close(cmd);
	CHECK(!umount(VIEW));
	CHECK(!mount(backing, VIEW, INCFS_NAME, MS_NOSUID | MS_NODEV, opts));
	verify_apk(siglen);
	CHECK(!umount(VIEW));
	/* A fresh inode must check the signature again, not trust a disk bit. */
	CHECK(!syscall(SYS_keyctl, KEYCTL_UNLINK, key, KEY_SPEC_FS_VERITY_KEYRING));
	CHECK(!mount(backing, VIEW, INCFS_NAME, MS_NOSUID | MS_NODEV, opts));
	CHECK(open(APK, O_RDONLY) == -1 && errno == ENOKEY);
	CHECK(!umount(VIEW) && !rmdir(VIEW));
	require_signatures(0);
	printf("%u-bit IncFS: deferred read, mapped range, signed reopen and signature rejection passed\n", bits);
	return 0;
}
