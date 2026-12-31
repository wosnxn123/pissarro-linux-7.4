// SPDX-License-Identifier: GPL-2.0-only
/* AOA2: real configfs, EP0, ALSA and usbfs I/O on the isolated CI bus. */
#define _GNU_SOURCE
#include "usb_host.h"
#include "pcm_params.h"
#include <linux/usb/f_accessory.h>

#define ACC GADGET "functions/accessory.gs2"
#define AUDIO GADGET "functions/audio_source.gs3"
#define AUDIO_LINK GADGET "configs/b.1/f2"
#define PCM_ADDR "/sys/class/android_usb/f_audio_source/pcm"
#define ACCESSORY_NODE "/dev/usb_accessory"
#define NOTIFICATION "change@/devices/virtual/misc/usb_accessory"

static int control(int host, int type, int request, int val, int index, void *data, int len)
{
	struct usbdevfs_ctrltransfer xfer = {
		.bRequestType = type, .bRequest = request, .wValue = val, .wIndex = index,
		.wLength = len, .timeout = 3000, .data = data,
	};

	return ioctl(host, USBDEVFS_CONTROL, &xfer);
}

static void detach(int host)
{
	close(host);
	put(GADGET "UDC", "none");
	while (!access(PORT "devnum", F_OK))
		usleep(10000);
}

static void negotiate(int acc)
{
	static const char * const strings[] = {
		"Accessory lab", "Pissarro", "Virtual dock", "2", "https://example.invalid/", "TEST",
	};
	char buf[257] = { 0 };
	uint16_t protocol = 0;
	int events = usb_events();

	/* The accessory function exists but is NOT linked during negotiation. */
	CHECK(symlink(GADGET "functions/mtp.gs0", LINK) == 0);
	put(GADGET "UDC", "dummy_udc.0");
	int host = usb_host_open();
	CHECK(control(host, 0xc0, ACCESSORY_GET_PROTOCOL, 0, 0, &protocol, 2) == 2 && protocol == 2);
	expect_uevent(events, NOTIFICATION, "ACCESSORY=", "GETPROTOCOL");
	CHECK(ioctl(acc, ACCESSORY_GET_AUDIO_MODE) == 0 && ioctl(acc, ACCESSORY_IS_START_REQUESTED) == 0);
	CHECK(control(host, 0x40, ACCESSORY_SEND_STRING, 0, 6, buf, 1) == -1 && errno == EPIPE);
	CHECK(control(host, 0x40, ACCESSORY_SEND_STRING, 0, 0, buf, sizeof(buf)) == -1 && errno == EPIPE);
	CHECK(control(host, 0x40, ACCESSORY_SET_AUDIO_MODE, 2, 0, NULL, 0) == -1 && errno == EPIPE);
	for (int i = 0; i <= ACCESSORY_STRING_SERIAL; i++) {
		int n = strlen(strings[i]) + 1;
		memcpy(buf, strings[i], n);
		CHECK(control(host, 0x40, ACCESSORY_SEND_STRING, 0, i, buf, n) == n);
	}
	CHECK(control(host, 0x40, ACCESSORY_SET_AUDIO_MODE, 1, 0, NULL, 0) == 0);
	CHECK(control(host, 0x40, ACCESSORY_START, 0, 0, NULL, 0) == 0);
	for (int i = 0; i <= ACCESSORY_STRING_SERIAL; i++) {
		expect_uevent(events, NOTIFICATION, "ACCESSORY=", "SENDSTRING");
		memset(buf, 0xa5, sizeof(buf));
		int n = strlen(strings[i]) + 1;
		CHECK(ioctl(acc, ACCESSORY_GET_STRING_MANUFACTURER + i, buf) == n);
		CHECK(!memcmp(strings[i], buf, n) && (unsigned char)buf[n] == 0xa5);
	}
	expect_uevent(events, NOTIFICATION, "ACCESSORY=", "START");
	close(events);
	CHECK(ioctl(acc, ACCESSORY_IS_START_REQUESTED) == 1 && ioctl(acc, ACCESSORY_GET_AUDIO_MODE) == 1);
	detach(host);
	CHECK(unlink(LINK) == 0);
	CHECK(ioctl(acc, ACCESSORY_GET_STRING_MODEL, buf) == 9 && !strcmp(buf, "Pissarro"));
}

struct endpoints {
	unsigned int in, out, iso, stream;
};

static struct endpoints discover(int host, int bulk, int audio)
{
	struct endpoints eps = { 0 };
	uint8_t desc[512];
	int attr = open(PORT "descriptors", O_RDONLY);
	CHECK(attr >= 0);
	int n = read(attr, desc, sizeof(desc));
	close(attr);
	CHECK(n >= USB_DT_DEVICE_SIZE + USB_DT_CONFIG_SIZE);
	CHECK(desc[8] == 0xd1 && desc[9] == 0x18 && desc[10] == (bulk ? (audio ? 4 : 0) : 2) && desc[11] == 0x2d);
	int ac = 0, alt0 = 0, alt1 = 0, vendor = 0;
	for (int i = 0; i < n; i += desc[i]) {
		const uint8_t *d = desc + i;
		CHECK(d[0] >= 2 && i + d[0] <= n);
		if (d[1] == USB_DT_INTERFACE) {
			CHECK(d[0] >= USB_DT_INTERFACE_SIZE);
			unsigned int id = d[2];
			if (!d[3])
				CHECK(ioctl(host, USBDEVFS_CLAIMINTERFACE, &id) == 0);
			if (d[5] == USB_CLASS_VENDOR_SPEC) {
				CHECK(d[4] == 2 && d[6] == 0xff && !d[7]);
				vendor++;
			} else {
				CHECK(d[5] == USB_CLASS_AUDIO);
				if (d[6] == 1) {
					CHECK(!d[3] && !d[4]);
					ac++;
				} else {
					CHECK(d[6] == 2 && d[3] <= 1 && d[4] == d[3]);
					if (d[3]) {
						CHECK(alt0 && id == eps.stream);
						alt1++;
					} else {
						eps.stream = id;
						alt0++;
					}
				}
			}
		} else if (d[1] == USB_DT_ENDPOINT) {
			CHECK(d[0] >= USB_DT_ENDPOINT_SIZE);
			if ((d[3] & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_ISOC) {
				CHECK(alt1 && (d[2] & USB_DIR_IN) && d[4] == 180 && !d[5] && d[6] == 4);
				eps.iso = d[2];
			} else {
				CHECK(d[3] == USB_ENDPOINT_XFER_BULK);
				if (d[2] & USB_DIR_IN)
					eps.in = d[2];
				else
					eps.out = d[2];
			}
		}
	}
	CHECK(ac == audio && alt0 == audio && alt1 == audio && !!eps.iso == audio);
	CHECK(vendor == bulk && !!eps.in == bulk && !!eps.out == bulk);
	return eps;
}

static void exchange(int host, int acc, struct endpoints eps)
{
	uint8_t packet[16384 + 271], received[sizeof(packet)];
	int status;

	for (size_t i = 0; i < sizeof(packet); ++i)
		packet[i] = (i * 7) ^ (i >> 9);
	CHECK(ioctl(acc, ACCESSORY_IS_START_REQUESTED) == 0);
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		alarm(6);
		transfer(host, eps.out, packet, 271);
		transfer(host, eps.in, received, sizeof(received));
		CHECK(!memcmp(received, packet, sizeof(received)));
		_exit(0);
	}
	/* Reading a short prefix must leave the rest of the USB packet intact. */
	CHECK(read(acc, received, 7) == 7);
	CHECK(read(acc, received + 7, 300) == 264 && !memcmp(packet, received, 271));
	CHECK(write(acc, packet, sizeof(packet)) == sizeof(packet));
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int pcm_address(int bound)
{
	const char *paths[] = { PCM_ADDR, AUDIO "/pcm" };
	int card = -1;

	for (int i = 0; i < 2; ++i) {
		FILE *f = fopen(paths[i], "r");
		int c, d;
		CHECK(f && fscanf(f, "%d %d", &c, &d) == 2);
		fclose(f);
		CHECK(bound ? c >= 0 && d == 0 : c == -1 && d == -1);
		CHECK(!i || c == card);
		card = c;
	}
	return card;
}

static void stream(int host, struct endpoints eps)
{
	enum { FRAMES = 4096, PACKETS = 40, SLOT = 180 };
	static uint16_t samples[FRAMES][2];
	uint8_t data[PACKETS * SLOT], hz[3];
	char node[96];
	int card = pcm_address(1);
	struct usbdevfs_setinterface select = { .interface = eps.stream, .altsetting = 1 };
	struct usbdevfs_urb *done, *urb = calloc(1, sizeof(*urb) + PACKETS * sizeof(urb->iso_frame_desc[0]));

	CHECK(urb);
	snprintf(node, sizeof(node), "/sys/class/sound/pcmC%dD0p/dev", card);
	CHECK(!device_node(node, "/dev/aoa-pcm", S_IFCHR));
	int play = open("/dev/aoa-pcm", O_WRONLY);
	CHECK(play >= 0 && !unlink("/dev/aoa-pcm"));
	prepare_pcm(play, SNDRV_PCM_STREAM_PLAYBACK, card, 0, 44100, 1024, FRAMES);
	for (int i = 0; i < FRAMES; ++i) {
		samples[i][0] = i + 1;
		samples[i][1] = 0xff12 ^ (i * 257);
	}
	struct snd_xferi xfer = { .buf = samples, .frames = FRAMES };
	CHECK(ioctl(play, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer) == 0 && xfer.result == FRAMES);
	CHECK(ioctl(play, SNDRV_PCM_IOCTL_START) == 0);
	CHECK(!ioctl(host, USBDEVFS_SETINTERFACE, &select));
	CHECK(control(host, 0xa2, 0x81, 0x100, eps.iso, hz, 3) == 3 && !memcmp(hz, "\x44\xac\0", 3));
	urb->type = USBDEVFS_URB_TYPE_ISO;
	urb->endpoint = eps.iso;
	urb->flags = USBDEVFS_URB_ISO_ASAP;
	urb->number_of_packets = PACKETS;
	urb->buffer = data;
	urb->buffer_length = sizeof(data);
	for (int i = 0; i < PACKETS; i++)
		urb->iso_frame_desc[i].length = SLOT;
	CHECK(ioctl(host, USBDEVFS_SUBMITURB, urb) == 0);
	CHECK(ioctl(host, USBDEVFS_REAPURB, &done) == 0 && done == urb);
	CHECK(!urb->status && !urb->error_count && urb->actual_length == 1764 * 4);
	int first = 0;
	for (int i = 0; i < PACKETS; i++) {
		struct usbdevfs_iso_packet_desc *pkt = &urb->iso_frame_desc[i];
		unsigned int frames = i % 10 == 9 ? 45 : 44;
		CHECK(!pkt->status && pkt->actual_length == frames * 4);
		CHECK(!memcmp(&data[i * SLOT], samples[first], pkt->actual_length));
		first += frames;
	}
	free(urb);
	select.altsetting = 0;
	CHECK(!ioctl(host, USBDEVFS_SETINTERFACE, &select));
	CHECK(write(play, samples, sizeof(samples[0])) == -1 && errno == EPIPE);
	CHECK(!ioctl(play, SNDRV_PCM_IOCTL_PREPARE));
	CHECK(!close(play));
}

int main(void)
{
	alarm(25);
	put(GADGET "os_desc/use", "0");
	put(GADGET "idVendor", "0x2717");
	put(GADGET "idProduct", "0xff48");
	CHECK(!mkdir(GADGET "configs/b.1", 0770));
	CHECK(!mkdir(GADGET "functions/mtp.gs0", 0770));
	CHECK(!mkdir(ACC, 0770) && !mkdir(AUDIO, 0770));
	pcm_address(0);
	CHECK(!device_node("/sys/class/misc/usb_accessory/dev", ACCESSORY_NODE, S_IFCHR));
	int acc = open(ACCESSORY_NODE, O_RDWR);
	CHECK(acc >= 0 && open(ACCESSORY_NODE, O_RDWR) == -1 && errno == EBUSY);
	CHECK(ioctl(acc, _IO('M', 99)) == -1 && errno == ENOTTY);
	negotiate(acc);
	CHECK(!rmdir(GADGET "functions/mtp.gs0"));
	put(GADGET "idVendor", "0x18d1");
	const char *products[] = { "0x2d04", "0x2d00", "0x2d02" };
	for (int i = 0; i < 3; ++i) {
		int bulk = i != 2, audio = i != 1;
		put(GADGET "idProduct", products[i]);
		if (bulk)
			CHECK(!symlink(ACC, LINK));
		if (audio)
			CHECK(!symlink(AUDIO, AUDIO_LINK));
		put(GADGET "UDC", "dummy_udc.0");
		int host = usb_host_open();
		struct endpoints eps = discover(host, bulk, audio);
		if (bulk) {
			if (i) {
				CHECK(write(acc, "x", 1) == -1 && errno == ENODEV);
				close(acc);
				acc = open(ACCESSORY_NODE, O_RDWR);
				CHECK(acc >= 0);
			}
			exchange(host, acc, eps);
		}
		if (audio)
			stream(host, eps);
		detach(host);
		pcm_address(0);
		if (bulk) {
			CHECK(write(acc, "x", 1) == -1 && errno == ENODEV);
			CHECK(!unlink(LINK));
		}
		if (audio)
			CHECK(!unlink(AUDIO_LINK));
	}
	CHECK(!rmdir(ACC) && !rmdir(AUDIO));
	CHECK(ioctl(acc, ACCESSORY_GET_AUDIO_MODE) == -1 && errno == ENODEV);
	CHECK(access(PCM_ADDR, F_OK) == -1 && errno == ENOENT);
	close(acc);
	CHECK(!unlink(ACCESSORY_NODE));
	CHECK(!rmdir(GADGET "configs/b.1"));
	printf("%zu-bit AOA: events, bulk traffic, teardown and USB audio frames passed\n", sizeof(void *) * 8);
	return 0;
}
