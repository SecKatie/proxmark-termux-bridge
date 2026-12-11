#include <sys/ioctl.h>

/* Compile the bridge with a fake USB fd so these tests need no hardware. */
static int fake_ioctl(int fd, unsigned long request, ...);
#define ioctl fake_ioctl
#define main bridge_main
#include "../src/pm3-bridge.c"
#undef main
#undef ioctl

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
		exit(1); \
	} \
} while (0)

static const unsigned char config[] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 50,
	9, 4, 1, 0, 2, 0x0a, 0, 0, 0,
	7, 5, 0x81, 2, 64, 0, 0,
	7, 5, 0x01, 2, 64, 0, 0,
};

static int in_error;
static int out_error;
static bool short_config;

static int fake_ioctl(int fd, unsigned long request, ...)
{
	(void)fd;
	va_list ap;
	va_start(ap, request);
	if (request == USBDEVFS_CONTROL) {
		struct usbdevfs_ctrltransfer *t = va_arg(ap, struct usbdevfs_ctrltransfer *);
		va_end(ap);
		unsigned char *dst = t->data;
		if (t->bRequest == 0x08 && t->wLength == 1) {
			dst[0] = 7; /* Active configuration value, not its index. */
			return 1;
		}
		CHECK(t->bRequest == 0x06 && (t->wValue == 0x0200 || t->wValue == 0x0201));
		CHECK(t->wLength == 9 || t->wLength == sizeof config);
		int size = t->wLength;
		if (short_config && size == sizeof config)
			size--;
		memcpy(dst, config, size);
		if (t->wValue == 0x0201) {
			dst[5] = 7;
			if (size > 20)
				dst[20] = 0x82;
		}
		return size;
	}
	CHECK(request == USBDEVFS_BULK);
	struct usbdevfs_bulktransfer *t = va_arg(ap, struct usbdevfs_bulktransfer *);
	va_end(ap);
	if (t->ep == data_iface.in_ep) {
		if (in_error == ETIMEDOUT) {
			struct timespec wait = { .tv_nsec = 1000000 };
			nanosleep(&wait, NULL);
		}
		errno = in_error;
	} else {
		CHECK(t->ep == data_iface.out_ep);
		errno = out_error;
	}
	return -1;
}

static void test_descriptors(void)
{
	struct cdc_data found;
	CHECK(parse_cdc_data(config, sizeof config, &found));
	CHECK(found.iface == 1 && found.in_ep == 0x81 && found.out_ep == 0x01);
	for (size_t n = 0; n < sizeof config; n++)
		CHECK(!parse_cdc_data(config, n, &found));

	unsigned char bad[sizeof config + 1];
	memcpy(bad, config, sizeof config);
	bad[9] = 5; /* Interface descriptor too short. */
	CHECK(!parse_cdc_data(bad, sizeof config, &found));
	memcpy(bad, config, sizeof config);
	bad[18] = 3; /* Endpoint descriptor too short. */
	CHECK(!parse_cdc_data(bad, sizeof config, &found));
	memcpy(bad, config, sizeof config);
	bad[25] = 8; /* Descriptor extends past the buffer. */
	CHECK(!parse_cdc_data(bad, sizeof config, &found));
	memcpy(bad, config, sizeof config);
	bad[12] = 1; /* Non-default alternate setting. */
	CHECK(!parse_cdc_data(bad, sizeof config, &found));
	memcpy(bad, config, sizeof config);
	bad[2] = sizeof bad;
	bad[sizeof config] = 1; /* Trailing byte has no descriptor type. */
	CHECK(!parse_cdc_data(bad, sizeof bad, &found));

	const unsigned char split[] = {
		9, 2, 41, 0, 2, 1, 0, 0x80, 50,
		9, 4, 1, 0, 1, 0x0a, 0, 0, 0,
		7, 5, 0x81, 2, 64, 0, 0,
		9, 4, 2, 0, 1, 0x0a, 0, 0, 0,
		7, 5, 0x01, 2, 64, 0, 0,
	};
	CHECK(!parse_cdc_data(split, sizeof split, &found));

	CHECK(find_cdc_data(2, &found));
	CHECK(found.in_ep == 0x82);
	short_config = true;
	CHECK(!find_cdc_data(2, &found));
}

static void test_connection(int rx_error, int tx_error, bool send_byte,
                            bool expect_device_gone)
{
	int sockets[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	in_error = rx_error;
	out_error = tx_error;
	if (send_byte)
		CHECK(write(sockets[1], "x", 1) == 1);
	/* Keep the peer open: a USB error must end the session by itself. */
	CHECK(serve_connection(sockets[0]) == expect_device_gone);
	char byte;
	CHECK(read(sockets[1], &byte, 1) == 0);
	close(sockets[1]);
}

int main(void)
{
	alarm(10); /* Fail rather than hanging if a worker can't shut down. */
	test_descriptors();
	data_iface = (struct cdc_data){ .iface = 1, .in_ep = 0x81, .out_ep = 1 };
	test_connection(EIO, 0, false, false);
	test_connection(ENODEV, 0, false, true);
	test_connection(ETIMEDOUT, EIO, true, false);
	test_connection(ETIMEDOUT, ENODEV, true, true);
	puts("bridge tests passed");
	return 0;
}
