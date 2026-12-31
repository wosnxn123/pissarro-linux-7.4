// SPDX-License-Identifier: GPL-2.0-only
/* Runs in the CI initramfs only. Test data and both keys are new on each boot. */
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <linux/fsverity.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { perror(#expr); exit(1); } } while (0)
#define MIB (1024 * 1024)
#define DATA_SIZE (256 * MIB)
#define MOUNT_FLAGS (MS_NOSUID | MS_NODEV | MS_NOATIME)
#define DATA_OPTIONS "discard,noflush_merge,fsync_mode=nobarrier,reserve_root=134217,resgid=1065,inlinecrypt"
#define TEST_FILE "/data/ce/payload"

static void create_mapper(const char *backing)
{
	struct {
		struct dm_ioctl io;
		struct dm_target_spec target;
		char params[256];
	} req = {};
	struct dm_ioctl header = {
		.version = { DM_VERSION_MAJOR }, .name = "userdata",
		.data_start = sizeof(header), .data_size = sizeof(header),
	};
	unsigned char key[64];
	char hex[2 * sizeof(key) + 1];
	int ctl = open("/dev/mapper/control", O_RDWR);

	CHECK(ctl >= 0);
	req.io = header;
	CHECK(ioctl(ctl, DM_DEV_CREATE, &req.io) == 0);
	CHECK(getrandom(key, sizeof(key), 0) == sizeof(key));
	for (size_t i = 0; i < sizeof(key); i++)
		sprintf(hex + 2 * i, "%02x", key[i]);
	req.io = header;
	req.io.flags = DM_SECURE_DATA_FLAG;
	req.io.data_size = sizeof(req);
	req.io.target_count = 1;
	req.target.length = DATA_SIZE / 512;
	req.target.next = sizeof(req) - sizeof(header);
	strcpy(req.target.target_type, "default-key");
	int n = snprintf(req.params, sizeof(req.params),
		"aes-xts-plain64 %s 0 %s 0 3 allow_discards sector_size:4096 iv_large_sectors",
		hex, backing);
	CHECK(n > 0 && (size_t)n < sizeof(req.params));
	CHECK(ioctl(ctl, DM_TABLE_LOAD, &req) == 0);
	explicit_bzero(key, sizeof(key));
	explicit_bzero(hex, sizeof(hex));
	explicit_bzero(&req, sizeof(req));
	req.io = header;
	CHECK(ioctl(ctl, DM_DEV_SUSPEND, &req.io) == 0 && (req.io.flags & DM_ACTIVE_PRESENT_FLAG));
	close(ctl);
}

static void check_ufs(int fd)
{
	char line[256];
	int shift, sector;
	unsigned long long count;
	FILE *f = fopen("/sys/block/sda/device/unit_descriptor/logical_block_size", "r");

	CHECK(f && fscanf(f, "%i", &shift) == 1 && shift == 12);
	fclose(f);
	f = fopen("/sys/block/sda/device/unit_descriptor/logical_block_count", "r");
	CHECK(f && fscanf(f, "%llx", &count) == 1 && count == DATA_SIZE / 4096);
	fclose(f);
	CHECK(ioctl(fd, BLKSSZGET, &sector) == 0 && sector == (1 << shift));
	f = fopen("/sys/block/sda/queue/scheduler", "r");
	CHECK(f && fgets(line, sizeof(line), f) && strstr(line, "[bfq]"));
	fclose(f);
	puts("UFS: LU0 descriptor, 4096-byte sectors and BFQ verified");
}

/* Copy a fresh Android-format filesystem through the mapping, not under it. */
static void prepare_disks(void)
{
	static char buf[MIB];
	int ufs = getenv("CI_UFS") != NULL;
	const char *paths[] = { "/dev/vda", "/dev/vdb", ufs ? "/dev/sda" : "/dev/vdc" };
	const char *metadata = NULL, *scratch = NULL;
	int source = -1;

	/* Probe order depends on the virtio-mmio bus numbering. */
	for (size_t i = 0; i < 3; i++) {
		unsigned long long bytes;
		char attr[32];
		int ro, fd;

		snprintf(attr, sizeof(attr), "/sys/block/%s/dev", paths[i] + 5);
		/* ufshcd scans the LUs asynchronously, even with synchronous SCSI. */
		if (ufs && i == 2)
			for (int tries = 0; tries < 500 && access(attr, F_OK); ++tries)
				usleep(10000);
		CHECK(device_node(attr, paths[i], S_IFBLK) == 0);
		fd = open(paths[i], O_RDONLY);

		CHECK(fd >= 0 && ioctl(fd, BLKGETSIZE64, &bytes) == 0 && ioctl(fd, BLKROGET, &ro) == 0);
		if (bytes == 32 * MIB && !ro)
			metadata = paths[i];
		else if (bytes == DATA_SIZE && !ro) {
			if (ufs) {
				CHECK(i == 2);
				check_ufs(fd);
			}
			scratch = paths[i];
		} else if (bytes == DATA_SIZE && ro) {
			source = fd;
			continue;
		}
		close(fd);
	}
	CHECK(metadata && scratch && source >= 0);
	CHECK(mount(metadata, "/metadata", "ext4", MOUNT_FLAGS, "discard") == 0);
	CHECK(mkdir("/metadata/vold", 0700) == 0 && mkdir("/metadata/vold/metadata_encryption", 0700) == 0);
	CHECK(umount("/metadata") == 0);
	create_mapper(scratch);
	CHECK(device_node("/sys/block/dm-0/dev", "/dev/dm-0", S_IFBLK) == 0);
	int dst = open("/dev/dm-0", O_WRONLY);
	CHECK(dst >= 0);
	for (off_t pos = 0; pos < DATA_SIZE; pos += sizeof(buf)) {
		CHECK(pread(source, buf, sizeof(buf), pos) == sizeof(buf));
		/* Even a zero SIT block needs its sector-specific ciphertext. */
		CHECK(pwrite(dst, buf, sizeof(buf), pos) == sizeof(buf));
	}
	CHECK(fsync(dst) == 0);
	close(dst);
	close(source);
	puts("ext4 /metadata and dm-default-key 4096-byte sectors ready");
}

static void mount_data(const unsigned char *key, struct fscrypt_policy_v2 *policy)
{
	union {
		struct fscrypt_add_key_arg arg;
		unsigned char buf[sizeof(struct fscrypt_add_key_arg) + 64];
	} add = {};

	CHECK(mount("/dev/dm-0", "/data", "f2fs", MOUNT_FLAGS, DATA_OPTIONS) == 0);
	int dir = open("/data", O_RDONLY | O_DIRECTORY);
	CHECK(dir >= 0);
	add.arg.key_spec.type = FSCRYPT_KEY_SPEC_TYPE_IDENTIFIER;
	add.arg.raw_size = 64;
	memcpy(add.arg.raw, key, 64);
	CHECK(ioctl(dir, FS_IOC_ADD_ENCRYPTION_KEY, &add.arg) == 0);
	memcpy(policy->master_key_identifier, add.arg.key_spec.u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE);
	explicit_bzero(&add, sizeof(add));
	close(dir);
}

int main(void)
{
	struct fscrypt_policy_v2 policy = {
		.version = FSCRYPT_POLICY_V2,
		.contents_encryption_mode = FSCRYPT_MODE_AES_256_XTS,
		.filenames_encryption_mode = FSCRYPT_MODE_AES_256_CTS,
		.flags = FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64 | FSCRYPT_POLICY_FLAGS_PAD_16,
	};
	struct fsverity_enable_arg enable = {
		.version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256, .block_size = 4096,
	};
	union {
		struct fsverity_digest digest;
		unsigned char buf[sizeof(struct fsverity_digest) + 32];
	} measured = {};
	unsigned char key[64], payload[8193], result[sizeof(payload)];
	int fd;

	prepare_disks();
	CHECK(getrandom(key, sizeof(key), 0) == sizeof(key));
	mount_data(key, &policy);
	CHECK(mkdir("/data/ce", 0700) == 0);
	fd = open("/data/ce", O_RDONLY | O_DIRECTORY);
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_SET_ENCRYPTION_POLICY, &policy) == 0);
	close(fd);
	for (size_t i = 0; i < sizeof(payload); i++)
		payload[i] = i ^ (i >> 8);
	fd = open(TEST_FILE, O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0 && write(fd, payload, sizeof(payload)) == sizeof(payload) && fsync(fd) == 0);
	close(fd);
	fd = open(TEST_FILE, O_RDONLY);
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_ENABLE_VERITY, &enable) == 0);
	close(fd);
	CHECK(umount("/data") == 0);
	mount_data(key, &policy);
	explicit_bzero(key, sizeof(key));
	fd = open(TEST_FILE, O_RDONLY);
	measured.digest.digest_size = 32;
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_MEASURE_VERITY, &measured) == 0);
	CHECK(measured.digest.digest_algorithm == FS_VERITY_HASH_ALG_SHA256 && measured.digest.digest_size == 32);
	CHECK(read(fd, result, sizeof(result)) == sizeof(result) && !memcmp(payload, result, sizeof(result)));
	close(fd);
	CHECK(umount("/data") == 0);
	puts("F2FS /data: v2 inlinecrypt_optimized + fs-verity read back after remount");
	return 0;
}
