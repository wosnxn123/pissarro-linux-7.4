// SPDX-License-Identifier: GPL-2.0-only
/* 仅供 CI。每轮生成独立测试数据；两次 UFS 启动共用本轮临时测试密钥。 */
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <linux/fsverity.h>
#include <linux/keyctl.h>
#include <mntent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { perror(#expr); exit(1); } } while (0)
#define MIB (1024 * 1024)
#define DATA_SIZE (256 * MIB)
#define MOUNT_FLAGS (MS_NOSUID | MS_NODEV | MS_NOATIME)
#define DATA_OPTIONS "discard,noflush_merge,fsync_mode=nobarrier,reserve_root=134217,resgid=1065,inlinecrypt"
#define TEST_FILE "/data/ce/payload"
#define MEDIA "/data/media/0"

enum key_slot { METADATA_KEY, CE_KEY, DE_KEY, KEY_SLOTS };

/* 只从本轮专用 initramfs 读取随机样本，不将密钥写到虚拟磁盘或日志。 */
static void test_key(enum key_slot slot, unsigned char *dst)
{
	if (!getenv("CI_UFS")) {
		CHECK(getrandom(dst, 64, 0) == 64);
		return;
	}
	int fd = open("/ufs-test-keys", O_RDONLY | O_NOFOLLOW);
	struct stat st;
	CHECK(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == KEY_SLOTS * 64);
	CHECK(pread(fd, dst, 64, slot * 64) == 64);
	close(fd);
}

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
	test_key(METADATA_KEY, key);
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

/* SCSI scans asynchronously. Resolve LU2 by its SCSI address rather than
 * assuming it will always receive the third disk letter. */
static char ufs_user_disk(void)
{
	static const int size_mib[] = { 4, 8, 384 };
	char path[128], line[256], disk = 0;

	for (int lu = 0; lu < 3; lu++) {
		unsigned long long count;
		int shift;
		FILE *f;

		disk = 0;
		for (int tries = 0; !disk && tries < 500; tries++) {
			for (char d = 'a'; d <= 'c'; d++) {
				snprintf(path, sizeof(path), "/sys/bus/scsi/devices/0:0:0:%d/block/sd%c/dev", lu, d);
				if (!access(path, F_OK)) {
					disk = d;
					break;
				}
			}
			if (!disk)
				usleep(10000);
		}
		CHECK(disk);
		snprintf(path, sizeof(path), "/sys/block/sd%c/device/unit_descriptor/logical_block_size", disk);
		f = fopen(path, "r");
		CHECK(f && fscanf(f, "%i", &shift) == 1 && shift == 12);
		fclose(f);
		snprintf(path, sizeof(path), "/sys/block/sd%c/device/unit_descriptor/logical_block_count", disk);
		f = fopen(path, "r");
		CHECK(f && fscanf(f, "%llx", &count) == 1 && count == (unsigned int)size_mib[lu] * MIB / 4096);
		fclose(f);
	}
	snprintf(path, sizeof(path), "/sys/block/sd%c/queue/scheduler", disk);
	FILE *f = fopen(path, "r");
	CHECK(f && fgets(line, sizeof(line), f) && strstr(line, "[bfq]"));
	fclose(f);
	return disk;
}

static void check_partition(const char *name, const char *number, const char *label)
{
	char path[64], line[128];
	int have_number = 0, have_label = 0;

	snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", name);
	for (int tries = 0; tries < 500 && access(path, F_OK); ++tries)
		usleep(10000);
	FILE *f = fopen(path, "r");
	CHECK(f);
	while (fgets(line, sizeof(line), f)) {
		have_number |= !strcmp(line, number);
		have_label |= !strcmp(line, label);
	}
	CHECK(!ferror(f) && have_number && have_label);
	fclose(f);
}

/* Copy a fresh Android-format filesystem through the mapping, not under it. */
static void prepare_disks(int reopen)
{
	static char buf[MIB];
	int ufs = getenv("CI_UFS") != NULL;
	const char *paths[] = { "/dev/vda", "/dev/vdb", "/dev/vdc" };
	const char *metadata = NULL, *scratch = NULL;
	char meta_dev[16], data_dev[16];
	int source = -1;

	if (ufs) {
		char disk = ufs_user_disk();

		snprintf(meta_dev, sizeof(meta_dev), "/dev/sd%c13", disk);
		snprintf(data_dev, sizeof(data_dev), "/dev/sd%c74", disk);
		paths[1] = meta_dev;
		paths[2] = data_dev;
		check_partition(meta_dev + 5, "PARTN=13\n", "PARTNAME=metadata\n");
		check_partition(data_dev + 5, "PARTN=74\n", "PARTNAME=userdata\n");
	}

	/* 冷启动来宾没有空白模板，不能重新初始化 userdata。 */
	CHECK(!reopen || (ufs && access("/sys/block/vda", F_OK) && errno == ENOENT));
	for (size_t i = reopen ? 1 : 0; i < 3; i++) {
		unsigned long long bytes;
		char attr[32];
		int ro, fd;

		snprintf(attr, sizeof(attr), "/sys/class/block/%s/dev", paths[i] + 5);
		CHECK(device_node(attr, paths[i], S_IFBLK) == 0);
		fd = open(paths[i], O_RDONLY);

		CHECK(fd >= 0 && ioctl(fd, BLKGETSIZE64, &bytes) == 0 && ioctl(fd, BLKROGET, &ro) == 0);
		if (ufs && i) {
			int sector;
			CHECK(ioctl(fd, BLKSSZGET, &sector) == 0 && sector == 4096);
			CHECK(!ro && bytes == (i == 1 ? 32 * MIB : DATA_SIZE));
		}
		if (bytes == 32 * MIB && !ro)
			metadata = paths[i];
		else if (bytes == DATA_SIZE && !ro)
			scratch = paths[i];
		else if (bytes == DATA_SIZE && ro) {
			source = fd;
			continue;
		}
		close(fd);
	}
	CHECK(metadata && scratch && (reopen ? source == -1 : source >= 0));
	if (ufs)
		puts("UFS: LU2 metadata #13 and userdata #74, 4096-byte sectors and BFQ verified");
	CHECK(mount(metadata, "/metadata", "ext4", MOUNT_FLAGS, "discard") == 0);
	if (reopen) {
		struct stat st;
		CHECK(!stat("/metadata/vold/metadata_encryption", &st) && S_ISDIR(st.st_mode));
	} else {
		CHECK(!mkdir("/metadata/vold", 0700) && !mkdir("/metadata/vold/metadata_encryption", 0700));
	}
	CHECK(umount("/metadata") == 0);
	create_mapper(scratch);
	CHECK(device_node("/sys/block/dm-0/dev", "/dev/dm-0", S_IFBLK) == 0);
	if (reopen)
		return;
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

/* Android 13 vold remounts with the options printed by F2FS, not just
 * those in fstab. This also checks that 7.4 can parse its own output. */
static void checkpoint_options(char *options, size_t size, int disabled)
{
	FILE *f = setmntent("/proc/mounts", "r");
	struct mntent *ent;
	char line[4096];

	CHECK(f);
	while ((ent = getmntent_r(f, &(struct mntent){}, line, sizeof(line)))) {
		if (strcmp(ent->mnt_dir, "/data"))
			continue;
		CHECK(!strcmp(ent->mnt_type, "f2fs") && hasmntopt(ent, "inlinecrypt"));
		CHECK(!!hasmntopt(ent, "checkpoint=disable:0") == disabled);
		CHECK(hasmntopt(ent, "noflush_merge") && hasmntopt(ent, "fsync_mode=nobarrier"));
		char *rest = ent->mnt_opts, *opt;
		size_t used = 0;
		while ((opt = strsep(&rest, ","))) {
			if (!strcmp(opt, "rw") || !strcmp(opt, "nosuid") || !strcmp(opt, "nodev") ||
			    !strcmp(opt, "noatime"))
				continue;
			int n = snprintf(options + used, size - used, "%s%s", used ? "," : "", opt);
			CHECK(n > 0 && (size_t)n < size - used);
			used += n;
		}
		endmntent(f);
		return;
	}
	CHECK(0);
}

static void commit_checkpoint(void)
{
	char opts[4096];

	checkpoint_options(opts, sizeof(opts), 1);
	CHECK(strlen(opts) + sizeof(",checkpoint=enable") <= sizeof(opts));
	strcat(opts, ",checkpoint=enable");
	CHECK(mount("none", "/data", "f2fs", MS_REMOUNT | MOUNT_FLAGS, opts) == 0);
	checkpoint_options(opts, sizeof(opts), 0);
}

static struct fscrypt_key_specifier install_key(int dir, long ring, enum key_slot slot)
{
	union {
		struct fscrypt_add_key_arg arg;
		unsigned char buf[sizeof(struct fscrypt_add_key_arg) + 64];
	} add = {};
	union {
		struct fscrypt_provisioning_key_payload key;
		unsigned char buf[sizeof(struct fscrypt_provisioning_key_payload) + 64];
	} saved = {};

	add.arg.key_spec.type = FSCRYPT_KEY_SPEC_TYPE_IDENTIFIER;
	add.arg.raw_size = 64;
	test_key(slot, add.arg.raw);
	CHECK(ioctl(dir, FS_IOC_ADD_ENCRYPTION_KEY, &add.arg) == 0);
	if (ring > 0) {
		const char *name = slot == CE_KEY ? "ci-ce" : "ci-de";
		saved.key.type = add.arg.key_spec.type;
		memcpy(saved.key.raw, add.arg.raw, 64);
		CHECK(syscall(SYS_add_key, "fscrypt-provisioning", name, &saved, sizeof(saved.buf), ring) > 0);
		explicit_bzero(&saved, sizeof(saved));
	}
	explicit_bzero(add.arg.raw, 64);
	return add.arg.key_spec;
}

static void key_status(int dir, struct fscrypt_key_specifier key, unsigned int status)
{
	struct fscrypt_get_key_status_arg arg = { .key_spec = key };

	CHECK(ioctl(dir, FS_IOC_GET_ENCRYPTION_KEY_STATUS, &arg) == 0 && arg.status == status);
}

static void reload_key(int dir, long ring, const char *name, struct fscrypt_key_specifier key)
{
	long id = syscall(SYS_keyctl, KEYCTL_SEARCH, ring, "fscrypt-provisioning", name, 0);
	struct fscrypt_add_key_arg add = { .key_spec.type = key.type, .key_id = id };

	CHECK(id > 0 && ioctl(dir, FS_IOC_ADD_ENCRYPTION_KEY, &add) == 0);
	CHECK(!memcmp(add.key_spec.u.identifier, key.u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE));
	key_status(dir, key, FSCRYPT_KEY_STATUS_PRESENT);
	CHECK(syscall(SYS_keyctl, KEYCTL_UNLINK, id, ring) == 0);
}

static struct fscrypt_key_specifier policy_for(const char *name, const struct fscrypt_key_specifier *key)
{
	struct fscrypt_key_specifier found = { .type = FSCRYPT_KEY_SPEC_TYPE_IDENTIFIER };
	struct fscrypt_policy_v2 policy = {
		.version = FSCRYPT_POLICY_V2,
		.contents_encryption_mode = FSCRYPT_MODE_AES_256_XTS,
		.filenames_encryption_mode = FSCRYPT_MODE_AES_256_CTS,
		.flags = FSCRYPT_POLICY_FLAG_IV_INO_LBLK_64 | FSCRYPT_POLICY_FLAGS_PAD_16,
	};
	struct fscrypt_get_policy_ex_arg get = { .policy_size = sizeof(get.policy) };

	if (key)
		CHECK(!mkdir(name, 0700));
	int fd = open(name, O_RDONLY | O_DIRECTORY);
	CHECK(fd >= 0);
	if (key) {
		memcpy(policy.master_key_identifier, key->u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE);
		CHECK(!ioctl(fd, FS_IOC_SET_ENCRYPTION_POLICY, &policy));
	}
	CHECK(!ioctl(fd, FS_IOC_GET_ENCRYPTION_POLICY_EX, &get) && get.policy_size == sizeof(policy));
	memcpy(found.u.identifier, get.policy.v2.master_key_identifier, FSCRYPT_KEY_IDENTIFIER_SIZE);
	if (!key)
		memcpy(policy.master_key_identifier, found.u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE);
	CHECK(!memcmp(&policy, &get.policy.v2, sizeof(policy)));
	close(fd);
	return found;
}

static void shared_storage(struct fscrypt_key_specifier ce)
{
	struct fsxattr attr;
	int flags, fd;

	CHECK(mkdir("/data/media", 0700) == 0);
	policy_for(MEDIA, &ce);
	fd = open(MEDIA, O_RDONLY | O_DIRECTORY);
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0);
	flags |= FS_CASEFOLD_FL;
	CHECK(ioctl(fd, FS_IOC_SETFLAGS, &flags) == 0);
	CHECK(ioctl(fd, FS_IOC_FSGETXATTR, &attr) == 0);
	attr.fsx_projid = 10123;
	attr.fsx_xflags |= FS_XFLAG_PROJINHERIT;
	CHECK(ioctl(fd, FS_IOC_FSSETXATTR, &attr) == 0);
	close(fd);
	fd = open(MEDIA "/Photo.JPG", O_CREAT | O_EXCL | O_WRONLY, 0600);
	CHECK(fd >= 0 && write(fd, "image", 5) == 5);
	close(fd);
}

static void read_de(void)
{
	char buf[4];
	int fd = open("/data/de/boot", O_RDONLY);

	CHECK(fd >= 0 && read(fd, buf, 4) == 4 && !memcmp(buf, "boot", 4));
	close(fd);
}

static void populate(long ring, const unsigned char *payload, size_t size)
{
	struct fsverity_enable_arg enable = {
		.version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256, .block_size = 4096,
	};
	int fd, dir;

	CHECK(mount("/dev/dm-0", "/data", "f2fs", MOUNT_FLAGS, DATA_OPTIONS ",checkpoint=disable:0%") == 0);
	dir = open("/data", O_RDONLY | O_DIRECTORY);
	CHECK(dir >= 0);
	struct fscrypt_key_specifier ce = install_key(dir, ring, CE_KEY);
	struct fscrypt_key_specifier de = install_key(dir, ring, DE_KEY);
	policy_for("/data/ce", &ce);
	policy_for("/data/de", &de);
	fd = open("/data/de/boot", O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0 && write(fd, "boot", 4) == 4);
	close(fd);
	shared_storage(ce);
	commit_checkpoint();
	fd = open(TEST_FILE, O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0 && write(fd, payload, size) == (ssize_t)size && fsync(fd) == 0);
	close(fd);
	fd = open(TEST_FILE, O_RDONLY);
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_ENABLE_VERITY, &enable) == 0);
	struct fscrypt_remove_key_arg remove = { .key_spec = ce };
	CHECK(ioctl(dir, FS_IOC_REMOVE_ENCRYPTION_KEY, &remove) == 0);
	CHECK(remove.removal_status_flags == FSCRYPT_KEY_REMOVAL_STATUS_FLAG_FILES_BUSY);
	key_status(dir, ce, FSCRYPT_KEY_STATUS_INCOMPLETELY_REMOVED);
	key_status(dir, de, FSCRYPT_KEY_STATUS_PRESENT);
	read_de();
	close(fd);
	close(dir);
	CHECK(umount("/data") == 0);
}

static void unlock(int dir, long ring, enum key_slot slot, struct fscrypt_key_specifier expected)
{
	if (ring) {
		reload_key(dir, ring, slot == DE_KEY ? "ci-de" : "ci-ce", expected);
	} else {
		struct fscrypt_key_specifier added = install_key(dir, 0, slot);
		CHECK(!memcmp(added.u.identifier, expected.u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE));
		key_status(dir, expected, FSCRYPT_KEY_STATUS_PRESENT);
	}
}

int main(void)
{
	union {
		struct fsverity_digest digest;
		unsigned char buf[sizeof(struct fsverity_digest) + 32];
	} measured = {};
	unsigned char payload[8193], result[sizeof(payload)];
	int fd, dir, reopen = getenv("CI_REOPEN") != NULL;
	long ring = 0;

	prepare_disks(reopen);
	for (size_t i = 0; i < sizeof(payload); i++)
		payload[i] = i ^ (i >> 8);
	if (!reopen) {
		ring = syscall(SYS_add_key, "keyring", "fscrypt", NULL, 0, KEY_SPEC_SESSION_KEYRING);
		CHECK(ring > 0);
		populate(ring, payload, sizeof(payload));
		CHECK(syscall(SYS_keyctl, KEYCTL_SEARCH, KEY_SPEC_SESSION_KEYRING, "keyring", "fscrypt", 0) == ring);
	}
	CHECK(!mount("/dev/dm-0", "/data", "f2fs", MOUNT_FLAGS, DATA_OPTIONS));
	dir = open("/data", O_RDONLY | O_DIRECTORY);
	CHECK(dir >= 0);
	struct fscrypt_key_specifier ce = policy_for("/data/ce", NULL);
	struct fscrypt_key_specifier de = policy_for("/data/de", NULL);
	struct fscrypt_key_specifier media = policy_for(MEDIA, NULL);
	CHECK(memcmp(ce.u.identifier, de.u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE));
	CHECK(!memcmp(ce.u.identifier, media.u.identifier, FSCRYPT_KEY_IDENTIFIER_SIZE));
	key_status(dir, ce, FSCRYPT_KEY_STATUS_ABSENT);
	key_status(dir, de, FSCRYPT_KEY_STATUS_ABSENT);
	unlock(dir, ring, DE_KEY, de);
	read_de();
	key_status(dir, ce, FSCRYPT_KEY_STATUS_ABSENT);
	CHECK(open(TEST_FILE, O_RDONLY) == -1 && (errno == ENOENT || errno == ENOKEY));
	CHECK(open(MEDIA "/photo.jpg", O_RDONLY) == -1 && (errno == ENOENT || errno == ENOKEY));
	CHECK(open("/data/ce/locked", O_CREAT | O_EXCL | O_WRONLY, 0600) == -1 && errno == ENOKEY);
	unlock(dir, ring, CE_KEY, ce);
	if (getenv("CI_UFS"))
		CHECK(!unlink("/ufs-test-keys"));
	close(dir);
	fd = open(TEST_FILE, O_RDONLY);
	measured.digest.digest_size = 32;
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_MEASURE_VERITY, &measured) == 0);
	CHECK(measured.digest.digest_algorithm == FS_VERITY_HASH_ALG_SHA256 && measured.digest.digest_size == 32);
	CHECK(read(fd, result, sizeof(result)) == sizeof(result) && !memcmp(payload, result, sizeof(result)));
	close(fd);
	puts("F2FS /data: v2 inlinecrypt_optimized + fs-verity read back after remount");
	struct fsxattr attr;
	fd = open(MEDIA "/photo.jpg", O_RDONLY);
	CHECK(fd >= 0 && ioctl(fd, FS_IOC_FSGETXATTR, &attr) == 0 && attr.fsx_projid == 10123);
	CHECK(read(fd, result, 5) == 5 && !memcmp(result, "image", 5));
	close(fd);
	if (reopen)
		puts("UFS cold boot: dm-default-key, DE before CE, encrypted casefold media, project ID and fs-verity passed");
	else
		puts("F2FS /data: CE lock, DE isolation, provisioning reload, casefold, project quota and OTA checkpoint passed");
	return 0;
}
