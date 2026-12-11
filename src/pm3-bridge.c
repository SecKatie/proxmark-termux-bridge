/*
 * pm3-bridge - Proxmark3 USB bridge for Termux (no root required)
 *
 * Takes an open usbfs file descriptor (handed over by `termux-usb -e`) for a
 * Proxmark3 and re-exposes its CDC bulk endpoints as a TCP server on
 * 127.0.0.1, so the stock pm3 client can connect with:
 *
 *     proxmark3 -p tcp:127.0.0.1:51935
 *
 * Why this exists: Android's kernel binds the device fine (cdc_acm ->
 * /dev/ttyACM0), but that node is root:root mode 0600 and unprivileged
 * Termux apps cannot open it. The usbfs ioctls on the fd that termux-usb
 * passes us work without root, so we bridge USB -> loopback TCP instead.
 *
 * Build with `make`. In Termux, start it with `pm3-usb`.
 *
 * The process daemonizes itself (double fork), writes its port to
 * $PM3_BRIDGE_DIR/ready (default ~/.pm3-bridge), logs to $PM3_BRIDGE_DIR/log,
 * and keeps serving connections until killed (pm3-usb-stop) or the device
 * disappears.
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* configuration                                                      */
/* ------------------------------------------------------------------ */

#define XFER_BUF       4096   /* bulk transfer buffer size */
#define IN_POLL_MS     2000   /* max wait per bulk-IN poll */
#define OUT_TIMEOUT_MS 5000   /* bulk-OUT timeout */
#define CTRL_TIMEOUT_MS 2000  /* control transfer timeout */
#define DEFAULT_PORT   51935
#define DEFAULT_DIR    "/data/data/com.termux/files/home/.pm3-bridge"

static int usb_fd = -1;
static int log_fd = -1;
static char dir_path[512];
static char ready_path[640];
static char pid_path[640];
static char log_path[640];

struct cdc_data {
	unsigned int iface;
	unsigned int in_ep;
	unsigned int out_ep;
};

static struct cdc_data data_iface;

/* ------------------------------------------------------------------ */
/* logging                                                           */
/* ------------------------------------------------------------------ */

static void logmsg(const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;

	char ts[32];
	struct timespec tp;
	clock_gettime(CLOCK_REALTIME, &tp);
	struct tm tm;
	localtime_r(&tp.tv_sec, &tm);
	strftime(ts, sizeof ts, "%m-%d %H:%M:%S", &tm);

	char line[640];
	int ln = snprintf(line, sizeof line, "[%s] %s\n", ts, buf);
	if (ln > 0 && log_fd >= 0) {
		ssize_t w = write(log_fd, line, (size_t)ln);
		(void)w;
	}
}

static void die(const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	logmsg("FATAL: %s", buf);
	unlink(ready_path);
	unlink(pid_path);
	_exit(1);
}

/* ------------------------------------------------------------------ */
/* usb helpers                                                       */
/* ------------------------------------------------------------------ */

/* Control transfer. Returns the actual byte count or -1 on error. */
static int ctrl_xfer(unsigned char rt, unsigned char req, unsigned short val,
                     unsigned short idx, void *data, unsigned short len)
{
	struct usbdevfs_ctrltransfer t;

	memset(&t, 0, sizeof t);
	t.bRequestType = rt;
	t.bRequest     = req;
	t.wValue       = val;
	t.wIndex       = idx;
	t.wLength      = len;
	t.timeout      = CTRL_TIMEOUT_MS;
	t.data         = data;

	return ioctl(usb_fd, USBDEVFS_CONTROL, &t);
}

/* Bulk transfer. Returns bytes transferred (>= 0) or -1 with errno set. */
static ssize_t bulk_xfer(unsigned int ep, void *buf, unsigned int len,
                         unsigned int timeout_ms)
{
	struct usbdevfs_bulktransfer t;

	t.ep      = ep;
	t.len     = len;
	t.timeout = timeout_ms;
	t.data    = buf;

	errno = 0;
	int rc = ioctl(usb_fd, USBDEVFS_BULK, &t);
	if (rc < 0)
		return -1;
	return (ssize_t)rc;
}

static void clear_halt(unsigned int ep)
{
	ioctl(usb_fd, USBDEVFS_CLEAR_HALT, &ep);
}

static bool usb_gone(int err)
{
	return err == ENODEV || err == ENOTTY || err == ESHUTDOWN || err == ENOENT;
}

/* Parse one complete configuration. Both bulk endpoints must belong to
 * the same CDC-data interface and its default alternate setting (0). */
static bool parse_cdc_data(const unsigned char *desc, size_t size,
                           struct cdc_data *out)
{
	if (size < 9 || desc[0] != 9 || desc[1] != 0x02 ||
	    size != (size_t)(desc[2] | (desc[3] << 8)))
		return false;

	bool is_data = false;
	struct cdc_data cur = {0};
	struct cdc_data found = {0};
	for (size_t off = 9; off < size; ) {
		const unsigned char *d = desc + off;
		if (size - off < 2 || d[0] < 2 || d[0] > size - off)
			return false;

		if (d[1] == 0x04) { /* interface */
			if (d[0] < 9)
				return false;
			cur = (struct cdc_data){ .iface = d[2] };
			is_data = d[3] == 0 && d[5] == 0x0a;
		} else if (d[1] == 0x05) { /* endpoint */
			if (d[0] < 7)
				return false;
			unsigned int addr = d[2];
			if (is_data && (d[3] & 3) == 2 && (addr & 0x0f) &&
			    !(addr & 0x70)) {
				if ((addr & 0x80) && !cur.in_ep)
					cur.in_ep = addr;
				else if (!(addr & 0x80) && !cur.out_ep)
					cur.out_ep = addr;
				if (cur.in_ep && cur.out_ep && !found.in_ep)
					found = cur;
			}
		}
		off += d[0];
	}

	if (!found.in_ep)
		return false;
	*out = found;
	return true;
}

static bool find_cdc_data(unsigned int num_configs, struct cdc_data *out)
{
	unsigned char active;
	if (ctrl_xfer(0x80, 0x08, 0, 0, &active, 1) != 1 || !active)
		return false;

	unsigned char desc[XFER_BUF];
	for (unsigned int i = 0; i < num_configs; i++) {
		unsigned short val = (unsigned short)(0x0200 | i);
		if (ctrl_xfer(0x80, 0x06, val, 0, desc, 9) != 9 ||
		    desc[0] != 9 || desc[1] != 0x02 || desc[5] != active)
			continue;
		unsigned short total = (unsigned short)(desc[2] | (desc[3] << 8));
		if (total < 9 || total > sizeof desc ||
		    ctrl_xfer(0x80, 0x06, val, 0, desc, total) != total ||
		    desc[5] != active)
			return false;
		return parse_cdc_data(desc, total, out);
	}
	return false;
}

/* ------------------------------------------------------------------ */
/* connection serving                                                */
/* ------------------------------------------------------------------ */

struct conn {
	int sock;
	atomic_bool active;
	atomic_bool device_gone;
};

static void conn_finish(struct conn *c)
{
	atomic_store(&c->active, false);
	/* Either worker can finish first. Wake its peer if it is blocked on TCP. */
	shutdown(c->sock, SHUT_RDWR);
}

static void conn_usb_error(struct conn *c, const char *direction, int err)
{
	if (usb_gone(err))
		atomic_store(&c->device_gone, true);
	if (atomic_load(&c->active))
		logmsg("bulk %s: %s", direction, strerror(err));
}

/* client -> device */
static void *out_thread(void *arg)
{
	struct conn *c = arg;
	unsigned char buf[XFER_BUF];

	while (atomic_load(&c->active)) {
		ssize_t n = read(c->sock, buf, sizeof buf);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break; /* client hung up or socket error */

		int off = 0;
		int stall_retries = 0;
		while (off < (int)n && atomic_load(&c->active)) {
			ssize_t rc = bulk_xfer(data_iface.out_ep, buf + off,
			                          (unsigned int)(n - off),
			                          OUT_TIMEOUT_MS);
			if (rc > 0) {
				off += (int)rc;
				stall_retries = 0;
				continue;
			}
			if (rc == 0) {
				/* zero-byte transfer: treat like a stall */
				if (stall_retries++ < 3) {
					clear_halt(data_iface.out_ep);
					continue;
				}
				logmsg("bulk OUT: repeated zero-byte transfers");
				break;
			}
			/* rc < 0 */
			if (errno == EPIPE && stall_retries++ < 3) {
				clear_halt(data_iface.out_ep);
				continue;
			}
			conn_usb_error(c, "OUT", errno);
			break;
		}
		if (off < (int)n)
			break; /* failed to deliver this chunk */
	}

	conn_finish(c);
	return NULL;
}

/* device -> client */
static void *in_thread(void *arg)
{
	struct conn *c = arg;
	unsigned char buf[XFER_BUF];
	int stall_retries = 0;
	int dead = 0;

	while (atomic_load(&c->active) && !dead) {
		ssize_t rc = bulk_xfer(data_iface.in_ep, buf, sizeof buf, IN_POLL_MS);

		if (rc > 0) {
			stall_retries = 0;
			int off = 0;
			while (off < (int)rc && atomic_load(&c->active)) {
				ssize_t w = send(c->sock, buf + off,
				                 (size_t)(rc - off), MSG_NOSIGNAL);
				if (w > 0) {
					off += (int)w;
					continue;
				}
				if (w < 0 && errno == EINTR)
					continue;
				dead = 1; /* client gone */
				break;
			}
			continue;
		}

		if (rc == 0)
			continue; /* nothing within the poll window; keep waiting */

		/* rc < 0 */
		if (errno == ETIMEDOUT)
			continue; /* device has not answered yet */
		if (errno == EPIPE) {
			if (stall_retries++ < 3) {
				clear_halt(data_iface.in_ep);
				continue;
			}
		}
		conn_usb_error(c, "IN", errno);
		break;
	}

	conn_finish(c);
	return NULL;
}

/* True if the USB device disappeared and the listener should exit. */
static bool serve_connection(int sock)
{
	struct conn c = { .sock = sock };
	atomic_init(&c.active, true);
	atomic_init(&c.device_gone, false);

	pthread_t t_out, t_in;
	int err = pthread_create(&t_out, NULL, out_thread, &c);
	if (err) {
		logmsg("start TCP-to-USB worker: %s", strerror(err));
	} else {
		err = pthread_create(&t_in, NULL, in_thread, &c);
		if (err) {
			logmsg("start USB-to-TCP worker: %s", strerror(err));
			conn_finish(&c);
		} else {
			pthread_join(t_in, NULL);
		}
		pthread_join(t_out, NULL);
	}

	close(sock);
	return atomic_load(&c.device_gone);
}

/* ------------------------------------------------------------------ */
/* signal handling                                                   */
/* ------------------------------------------------------------------ */

static void on_term(int sig)
{
	(void)sig;
	unlink(ready_path);
	unlink(pid_path);
	_exit(0);
}

/* ------------------------------------------------------------------ */
/* main                                                             */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: pm3-bridge <usbfs-fd> [port]\n");
		return 2;
	}
	usb_fd = atoi(argv[1]);
	int port = DEFAULT_PORT;
	const char *envport = getenv("PM3_BRIDGE_PORT");
	if (envport && *envport) {
		int p = atoi(envport);
		if (p > 0 && p <= 65535)
			port = p;
	} else if (argc > 2) {
		int p = atoi(argv[2]);
		if (p > 0 && p <= 65535)
			port = p;
	}

	const char *envdir = getenv("PM3_BRIDGE_DIR");
	snprintf(dir_path, sizeof dir_path, "%s",
	         (envdir && *envdir) ? envdir : DEFAULT_DIR);
	snprintf(ready_path, sizeof ready_path, "%s/ready", dir_path);
	snprintf(pid_path, sizeof pid_path, "%s/pid", dir_path);
	snprintf(log_path, sizeof log_path, "%s/log", dir_path);

	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);

	/* daemonize: double fork so `termux-usb -e` returns immediately */
	pid_t pid = fork();
	if (pid < 0)
		return 1;
	if (pid > 0)
		return 0;
	setsid();
	pid = fork();
	if (pid < 0)
		return 1;
	if (pid > 0)
		return 0;

	/* --- daemon from here on --- */
	mkdir(dir_path, 0700);
	log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
	if (log_fd >= 0) {
		dup2(log_fd, STDOUT_FILENO);
		dup2(log_fd, STDERR_FILENO);
	}

	/* pid file */
	{
		int pf = open(pid_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (pf >= 0) {
			char b[16];
			int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
			ssize_t w = write(pf, b, (size_t)n);
			(void)w;
			close(pf);
		}
	}

	logmsg("pm3-bridge started (pid %d, fd %d, port %d)", getpid(),
	       usb_fd, port);

	unsigned char desc[18];
	int n = ctrl_xfer(0x80, 0x06, 0x0100, 0, desc, sizeof desc);
	if (n < 0)
		die("read device descriptor: %s", strerror(errno));
	if (n != sizeof desc || desc[0] != sizeof desc || desc[1] != 0x01)
		die("invalid or short USB device descriptor");
	logmsg("device: VID:%04x PID:%04x",
	       (unsigned)(desc[8] | (desc[9] << 8)),
	       (unsigned)(desc[10] | (desc[11] << 8)));

	if (!find_cdc_data(desc[17], &data_iface))
		die("no usable CDC-data interface in the active USB configuration - "
		    "is this a Proxmark3?");
	logmsg("CDC-data: interface %u, bulk-in ep 0x%02x, bulk-out ep 0x%02x",
	       data_iface.iface, data_iface.in_ep, data_iface.out_ep);

	/* detach the kernel driver (cdc_acm) and claim the interface */
	{
		struct usbdevfs_disconnect_claim dc;
		memset(&dc, 0, sizeof dc);
		dc.interface = data_iface.iface;
		dc.flags = 0; /* disconnect whatever is bound, then claim */
		if (ioctl(usb_fd, USBDEVFS_DISCONNECT_CLAIM, &dc) < 0) {
			logmsg("DISCONNECT_CLAIM failed (%s), trying CLAIMINTERFACE",
			       strerror(errno));
			unsigned int ifn = data_iface.iface;
			if (ioctl(usb_fd, USBDEVFS_CLAIMINTERFACE, &ifn) < 0)
				die("claim USB interface %u: %s", ifn, strerror(errno));
		}
		logmsg("interface %u claimed", data_iface.iface);
	}

	/* mimic what cdc_acm does when a port is opened (best effort) */
	{
		unsigned char coding[7] = {
			0x00, 0xc2, 0x01, 0x00, /* 115200 */
			0x00,                   /* 1 stop bit */
			0x00,                   /* no parity */
			0x00,                   /* data bits: as supplied */
		};
		if (ctrl_xfer(0x21, 0x20, 0, data_iface.iface, coding, 7) < 0)
			logmsg("note: SET_LINE_CODING failed: %s", strerror(errno));
		if (ctrl_xfer(0x21, 0x22, 0x0003, data_iface.iface, NULL, 0) < 0)
			logmsg("note: SET_CONTROL_LINE_STATE failed: %s", strerror(errno));
	}

	/* TCP listener on loopback */
	int lsock = socket(AF_INET, SOCK_STREAM, 0);
	if (lsock < 0)
		die("socket: %s", strerror(errno));
	{
		int one = 1;
		setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof sa);
		sa.sin_family = AF_INET;
		sa.sin_port = htons((uint16_t)port);
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (bind(lsock, (struct sockaddr *)&sa, sizeof sa) < 0)
			die("bind 127.0.0.1:%d: %s", port, strerror(errno));
	}
	if (listen(lsock, 4) < 0)
		die("listen: %s", strerror(errno));

	/* ready marker for the wrapper script */
	{
		int rf = open(ready_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (rf >= 0) {
			char b[16];
			int n = snprintf(b, sizeof b, "%d\n", port);
			ssize_t w = write(rf, b, (size_t)n);
			(void)w;
			close(rf);
		}
	}

	logmsg("listening on 127.0.0.1:%d", port);

	bool device_gone = false;
	int status = 0;
	while (!device_gone) {
		int c = accept(lsock, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			logmsg("accept failed: %s", strerror(errno));
			status = 1;
			break;
		}
		int one = 1;
		setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		logmsg("client connected");
		device_gone = serve_connection(c);
		logmsg("client disconnected");
	}

	close(lsock);
	unlink(ready_path);
	unlink(pid_path);
	logmsg(device_gone ? "exiting: usb device disappeared" : "exiting");
	return device_gone ? 1 : status;
}