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
 * Build (inside Termux):
 *     clang -O2 -Wall -Wextra -o pm3-bridge pm3-bridge.c
 *
 * Usage:
 *     termux-usb -r -e pm3-bridge /dev/bus/usb/BBB/NNN [port]
 *
 * The process daemonizes itself (double fork), writes its port to
 * $PM3_BRIDGE_DIR/ready (default ~/.pm3-bridge), logs to $PM3_BRIDGE_DIR/log,
 * and keeps serving connections until killed (pm3-usb-stop) or the device
 * disappears.
 */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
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
/* usbfs ABI (linux/usbdevice_fs.h; verified against kernel 6.12)    */
/* ------------------------------------------------------------------ */

struct usbdevfs_ctrltransfer {
	unsigned char  bRequestType;
	unsigned char  bRequest;
	unsigned short wValue;
	unsigned short wIndex;
	unsigned short wLength;
	unsigned int   timeout; /* milliseconds */
	void          *data;
};

struct usbdevfs_bulktransfer {
	unsigned int ep;
	unsigned int len;
	unsigned int timeout; /* milliseconds */
	void        *data;
};

struct usbdevfs_disconnect_claim {
	unsigned int interface;
	unsigned int flags;
	char         driver[256];
};

#define USBDEVFS_CONTROL          _IOWR('U', 0,  struct usbdevfs_ctrltransfer)
#define USBDEVFS_BULK             _IOWR('U', 2,  struct usbdevfs_bulktransfer)
#define USBDEVFS_CLAIMINTERFACE   _IOR ('U', 15, unsigned int)
#define USBDEVFS_CLEAR_HALT       _IOR ('U', 21, unsigned int)
#define USBDEVFS_DISCONNECT_CLAIM _IOR ('U', 27, struct usbdevfs_disconnect_claim)

/* The structs must match the kernel layout exactly (the ioctl numbers
 * encode their sizes). ctrltransfer/bulktransfer put the pointer at
 * offset 16 due to 8-byte alignment of void*. */
_Static_assert(sizeof(struct usbdevfs_ctrltransfer) == 24, "ctrltransfer ABI");
_Static_assert(sizeof(struct usbdevfs_bulktransfer) == 24, "bulktransfer ABI");
_Static_assert(sizeof(struct usbdevfs_disconnect_claim) == 264, "disconnect_claim ABI");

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

static volatile int fatal = 0;
static const char *fatal_msg = "";

static int g_iface = -1;
static unsigned int g_in_ep = 0;
static unsigned int g_out_ep = 0;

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

/*
 * Control transfer. We always request exactly the number of bytes we
 * expect (usbdevfs does not report short counts), so device->host
 * transfers are only used where the size is known exactly.
 */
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

	if (ioctl(usb_fd, USBDEVFS_CONTROL, &t) < 0)
		return -1;
	return 0;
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

static void note_fatal_if_permanent(int err)
{
	if (err == ENODEV || err == ENOTTY || err == ESHUTDOWN || err == ENOENT) {
		fatal = 1;
		fatal_msg = "usb device disappeared";
	}
}

/*
 * Find the CDC-data interface (class 0x0a) and its bulk endpoints by
 * parsing the active configuration descriptor.
 */
static int find_cdc_data(int *iface_out, unsigned int *in_ep_out,
                         unsigned int *out_ep_out)
{
	unsigned char desc[XFER_BUF];
	static const int cfgs[] = { 1, 0, 2, 3 };

	for (size_t i = 0; i < sizeof cfgs / sizeof cfgs[0]; i++) {
		int cfg = cfgs[i];
		unsigned short val = (unsigned short)((cfg << 8) | 0x02);

		/* first 18 bytes give us wTotalLength (offset 2..3) */
		if (ctrl_xfer(0x80, 0x06, val, 0, desc, 18) < 0)
			continue;
		int total = desc[2] | (desc[3] << 8);
		if (total < 9 || total > (int)sizeof desc)
			continue;
		if (total > 18) {
			if (ctrl_xfer(0x80, 0x06, val, 0, desc, (unsigned short)total) < 0)
				continue;
		}

		/* walk descriptors */
		int off = 9; /* skip configuration header */
		int cur_iface = -1;
		int found_iface = -1;
		while (off < total) {
			int len  = desc[off];
			int type = desc[off + 1];
			if (len < 2)
				break;
			if (type == 0x04) { /* interface descriptor */
				int cls = desc[off + 5];
				cur_iface = (cls == 0x0a) ? desc[off + 2] : -1;
			} else if (type == 0x05 && cur_iface >= 0) { /* endpoint */
				unsigned char addr = desc[off + 2];
				unsigned char attr = desc[off + 3];
				if ((attr & 3) == 2) { /* bulk */
					if (found_iface < 0)
						found_iface = cur_iface;
					if (addr & 0x80) {
						if (!*in_ep_out)
							*in_ep_out = addr;
					} else {
						if (!*out_ep_out)
							*out_ep_out = addr;
					}
				}
			}
			off += len;
		}

		if (*in_ep_out && *out_ep_out && found_iface >= 0) {
			*iface_out = found_iface;
			return 0;
		}
		/* config read fine but nothing usable: keep trying others */
	}
	return -1;
}

/* ------------------------------------------------------------------ */
/* connection serving                                                */
/* ------------------------------------------------------------------ */

struct conn {
	int sock;
	volatile int active;
	int done_count; /* guarded by mtx/cv */
	pthread_mutex_t mtx;
	pthread_cond_t cv;
};

static void conn_finish(struct conn *c)
{
	c->active = 0;
	pthread_mutex_lock(&c->mtx);
	c->done_count++;
	if (c->done_count >= 2)
		pthread_cond_broadcast(&c->cv);
	pthread_mutex_unlock(&c->mtx);
}

/* client -> device */
static void *out_thread(void *arg)
{
	struct conn *c = arg;
	unsigned char buf[XFER_BUF];

	while (c->active) {
		ssize_t n = read(c->sock, buf, sizeof buf);
		if (n <= 0)
			break; /* client hung up or socket error */

		int off = 0;
		int stall_retries = 0;
		while (off < (int)n) {
			ssize_t rc = bulk_xfer(g_out_ep, buf + off,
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
					clear_halt(g_out_ep);
					continue;
				}
				break;
			}
			/* rc < 0 */
			if (errno == EPIPE && stall_retries++ < 3) {
				clear_halt(g_out_ep);
				continue;
			}
			note_fatal_if_permanent(errno);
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

	while (c->active && !dead) {
		ssize_t rc = bulk_xfer(g_in_ep, buf, sizeof buf, IN_POLL_MS);

		if (rc > 0) {
			stall_retries = 0;
			int off = 0;
			while (off < (int)rc) {
				ssize_t w = write(c->sock, buf + off,
				                   (size_t)(rc - off));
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
				clear_halt(g_in_ep);
				continue;
			}
		}
		note_fatal_if_permanent(errno);
		dead = 1;
	}

	if (fatal)  /* unblock the other thread so it can exit */
		shutdown(c->sock, SHUT_RDWR); /* unblock the other thread */
	conn_finish(c);
	return NULL;
}

static void serve_connection(int sock)
{
	struct conn c;

	c.sock = sock;
	c.active = 1;
	c.done_count = 0;
	pthread_mutex_init(&c.mtx, NULL);
	pthread_cond_init(&c.cv, NULL);

	pthread_t t_out, t_in;
	pthread_create(&t_out, NULL, out_thread, &c);
	pthread_create(&t_in, NULL, in_thread, &c);

	pthread_mutex_lock(&c.mtx);
	while (c.done_count < 2)
		pthread_cond_wait(&c.cv, &c.mtx);
	pthread_mutex_unlock(&c.mtx);

	pthread_join(t_out, NULL);
	pthread_join(t_in, NULL);
	close(sock);
	pthread_mutex_destroy(&c.mtx);
	pthread_cond_destroy(&c.cv);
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

	/* identify the device (best effort, for the log) */
	{
		unsigned char desc[18];
		if (ctrl_xfer(0x80, 0x06, 0x0100, 0, desc, 18) == 0)
			logmsg("device: VID:%04x PID:%04x",
			       (unsigned)(desc[8] | (desc[9] << 8)),
			       (unsigned)(desc[10] | (desc[11] << 8)));
		else
			logmsg("warning: cannot read device descriptor: %s",
			       strerror(errno));
	}

	/* locate the CDC-data interface + bulk endpoints */
	if (find_cdc_data(&g_iface, &g_in_ep, &g_out_ep) != 0)
		die("no CDC-data interface with bulk endpoints found - "
		    "is this a Proxmark3?");
	logmsg("CDC-data: interface %d, bulk-in ep 0x%02x, bulk-out ep 0x%02x",
	       g_iface, g_in_ep, g_out_ep);

	/* detach the kernel driver (cdc_acm) and claim the interface */
	{
		struct usbdevfs_disconnect_claim dc;
		memset(&dc, 0, sizeof dc);
		dc.interface = (unsigned)g_iface;
		dc.flags = 0; /* disconnect whatever is bound, then claim */
		if (ioctl(usb_fd, USBDEVFS_DISCONNECT_CLAIM, &dc) < 0) {
			logmsg("DISCONNECT_CLAIM failed (%s), trying CLAIMINTERFACE",
			       strerror(errno));
			unsigned int ifn = (unsigned)g_iface;
			if (ioctl(usb_fd, USBDEVFS_CLAIMINTERFACE, &ifn) < 0)
				logmsg("CLAIMINTERFACE failed too (%s); continuing",
				       strerror(errno));
			else
				logmsg("interface %d claimed", g_iface);
		} else {
			logmsg("interface %d claimed", g_iface);
		}
	}

	/* mimic what cdc_acm does when a port is opened (best effort) */
	{
		unsigned char coding[7] = {
			0x00, 0xc2, 0x01, 0x00, /* 115200 */
			0x00,                   /* 1 stop bit */
			0x00,                   /* no parity */
			0x00,                   /* data bits: as supplied */
		};
		if (ctrl_xfer(0x21, 0x20, 0, (unsigned short)g_iface, coding, 7) < 0)
			logmsg("note: SET_LINE_CODING failed: %s", strerror(errno));
		if (ctrl_xfer(0x21, 0x22, 0x0003, (unsigned short)g_iface, NULL, 0) < 0)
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

	while (!fatal) {
		int c = accept(lsock, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			logmsg("accept failed: %s", strerror(errno));
			break;
		}
		int one = 1;
		setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		logmsg("client connected");
		serve_connection(c);
		logmsg("client disconnected");
	}

	close(lsock);
	unlink(ready_path);
	unlink(pid_path);
	if (fatal)
		logmsg("exiting: %s", fatal_msg);
	else
		logmsg("exiting");
	return fatal ? 1 : 0;
}