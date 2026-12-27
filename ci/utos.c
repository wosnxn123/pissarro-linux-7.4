// SPDX-License-Identifier: GPL-2.0-only
/* Rely uTOS 400 daemon and private GP ABI. Do not issue secure-world calls. */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <linux/ioctl.h>
#include <linux/types.h>
#ifndef __aligned
#define __aligned(n) __attribute__((aligned(n)))
#endif
#include <tee.h>
#include <utos_protocol.h>
#include <k16_fp_protocol.h>

_Static_assert(GF_INIT == 0x80016700U && GF_ENABLE_SPI_CLK == 0x40046705U &&
	       GF_GET_FW_INFO == 0x8001670bU && GF_CHIP_INFO == 0x4008670dU &&
	       GF_NAV_EVENT == 0x4004670eU, "K16 fingerprint ioctl layout changed");

_Static_assert(sizeof(struct init_param) == 1000 && offsetof(struct init_param, uuid_count) == 992,
	       "teei_config array padding");
_Static_assert(TEEI_CONFIG_IOCTL_INIT_TEEI == 0xc3e85403U && TEEI_CONFIG_IOCTL_UNLOCK == 0xc0045404U,
	       "uTOS init or unlock ioctl changed");
_Static_assert(CMD_KM_MEM_SEND == 0x5402 && CMD_KM_NOTIFY_UTD == 0x5403 &&
	       CMD_FP_CMD == 0x5402 && CMD_TEEI_SET_PRI == 0x5405, "HAL operation changed");
_Static_assert(TEE_IOC_OPEN_SESSION == 0x8010a402U && TEE_IOC_INVOKE == 0x8010a403U &&
	       TEE_IOC_SET_HOSTNAME == 0x8010a408U && TEE_IOC_SHM_RELEASE == 0x8010a40cU &&
	       TEE_IOC_SHM_ID == 0x8010a40dU, "private GP operation changed");
_Static_assert(sizeof(struct tee_ioctl_param) == 32 &&
	       offsetof(struct tee_ioctl_open_session_arg, params) == 56 &&
	       offsetof(struct tee_ioctl_invoke_arg, params) == 24, "GP wire layout changed");

#define REQUIRE(test) do { if (!(test)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); return 1; } } while (0)

int main(void)
{
	const char *nodes[] = {
		"/sys/class/misc/teei_client", "/sys/class/misc/teei_config",
		"/sys/class/misc/rpmb0", "/sys/class/isee_tee", "/sys/class/tz_vfs",
		"/sys/class/ut_keymaster", "/sys/class/teei_fp",
		"/sys/class/misc/goodix_fp", "/sys/bus/platform/devices/fingerprint/irq",
	};
	struct init_param p = { .uuid_count = MAX_DRV_UUIDS };

	/* A UFS tag or tee_type=2 alone does not identify a Pissarro. */
	for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
		REQUIRE(access(nodes[i], F_OK) == -1 && errno == ENOENT);
	for (size_t i = 0; i < MAX_DRV_UUIDS; i++)
		memcpy(p.uuids[i], "93feffccd8ca11e796c7c7a21acb4932", UUID_LEN);
	REQUIRE(utos_valid_init(&p));
	p.uuids[MAX_DRV_UUIDS - 1][UUID_LEN] = 'f';
	REQUIRE(!utos_valid_init(&p));
	p.uuids[MAX_DRV_UUIDS - 1][UUID_LEN] = 0;
	p.uuids[0][0] = 'z';
	REQUIRE(!utos_valid_init(&p));
	p.uuids[0][0] = 'A';
	REQUIRE(utos_valid_init(&p));
	p.uuid_count++;
	REQUIRE(!utos_valid_init(&p));
	REQUIRE(utos_valid_pool(0x8f000000, 0xc00000));
	REQUIRE(!utos_valid_pool(0x8f001000, 0xc00000));
	REQUIRE(!utos_valid_pool(0x90000000, 0xc00000));
	REQUIRE(!utos_valid_pool(0x80000000, 0xd00000));
	REQUIRE(utos_contains(0x80000000, 0xc00000, 0x80bff000, 4096));
	REQUIRE(!utos_contains(0x80000000, 0xc00000, 0x80bff000, 4097));
	REQUIRE(!utos_contains(0x80000000, 0xc00000, ~0ULL - 7, 32));
	REQUIRE(!utos_contains(0x80000000, 0xc00000, 0x7fffffff, 1));
	REQUIRE(utos_valid_transfer(5, 4096, 8) && !utos_valid_transfer(5, 4608, 8));
	REQUIRE(utos_valid_transfer(6, 47 * 512, 8) && !utos_valid_transfer(6, 48 * 512, 8));
	REQUIRE(!utos_valid_transfer(6, 0, 8) && !utos_valid_transfer(6, 513, 8));
	REQUIRE(!utos_valid_transfer(1, 512, 8));
	/* All sensor revisions accepted by Rely share SPI5 CS0. An unknown
	 * Goodix response alone is not evidence for an FPC part. */
	for (unsigned int rev = 0; rev < 256; rev++) {
		__u8 reply[4] = { rev, 0x89, 0x10, 0x25 };
		REQUIRE(k16_goodix_id(reply) == (rev == 7 || rev == 8 || rev == 0x10));
		reply[3] = 0;
		REQUIRE(!k16_goodix_id(reply));
		REQUIRE(k16_fpc_id(reply) == (rev == 0x1c || rev == 0x1f || rev == 0x18));
	}
	printf("%zu-bit: K16 fingerprint chip selection, ioctls and non-device isolation passed\n",
	       sizeof(void *) * 8);
	printf("%zu-bit: uTOS 400 daemon + GP layout, pool bounds and non-device isolation passed\n",
	       sizeof(void *) * 8);
	return 0;
}
