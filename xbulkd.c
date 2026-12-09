/*
 * xbulkd - raw USB bulk channel for XREAL One Pro, glasses side.
 *
 * Adds nothing to the kernel: it drives a FunctionFS instance (built into the
 * vendor kernel, the same mechanism the vendor MTP daemon uses). The host sees
 * one extra vendor-specific interface (class 0xff) with a bulk OUT and a bulk
 * IN endpoint next to the usual NCM/ECM/HID/UAC functions; hosts without our
 * app ignore it.
 *
 * Throughput comes from keeping the controller busy: NREQ asynchronous
 * requests of BUFSZ bytes are always queued on each endpoint (Linux native AIO
 * on the FunctionFS endpoint files), so the next transfer is already armed when
 * the previous one completes and the host never sees NAKs while we copy.
 *
 * Data path:
 *   host --bulk OUT--> ep1 --> local client (unix socket, raw byte stream)
 *   local client --> ep2 --bulk IN--> host
 * One client at a time (the player). Without a client OUT data is dropped.
 *
 *   xbulkd -m /dev/usb-ffs/xbulk [-s /tmp/xbulk.sock] [-b]
 *     -b  bench: discard OUT, feed IN with zeros, print MB/s every second
 *     -e  echo: every OUT transfer is written back on IN (latency test)
 *     -q N  requests queued per direction (1..32, default 4)
 *     -z KB bytes per request (default 256)
 *
 * Build: aarch64-linux-gnu-gcc -O2 -static -pthread -o xbulkd xbulkd.c
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* the glasses are little-endian aarch64; glibc htole32 is not a constant expression */
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error little-endian only
#endif
#define LE16(x) ((__le16)(x))
#define LE32(x) ((__le32)(x))

#define MAXREQ 32
static int NREQ = 4;               /* -q: requests queued per direction */
static size_t BUFSZ = 256 * 1024;  /* -z KB: bytes per request (one IRQ each) */
static int echo;                   /* -e: send every OUT transfer straight back on IN */
static int ep_in_fd = -1;

static const char *mnt = "/dev/usb-ffs/xbulk";
static const char *sock_path = "/tmp/xbulk.sock";
static int bench;

static volatile int enabled;          /* host configured the function */
static volatile int client_fd = -1;   /* local consumer, -1 = none */
static pthread_mutex_t client_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t en_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t en_cond = PTHREAD_COND_INITIALIZER;
static volatile uint64_t out_bytes, in_bytes;

static void logm(const char *fmt, ...)
{
	struct timespec ts;
	va_list ap;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(stderr, "%5ld.%03ld xbulkd: ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---- raw AIO syscalls (no libaio in a static build) ---- */
static long io_setup_(unsigned n, aio_context_t *c) { return syscall(SYS_io_setup, n, c); }
static long io_submit_(aio_context_t c, long n, struct iocb **p) { return syscall(SYS_io_submit, c, n, p); }
static long io_getevents_(aio_context_t c, long mn, long n, struct io_event *e, struct timespec *t)
{ return syscall(SYS_io_getevents, c, mn, n, e, t); }

/* ---- descriptors ---- */
#define STR_INTERFACE "XREAL bulk channel"

static const struct {
	struct usb_functionfs_descs_head_v2 header;
	__le32 fs_count;
	__le32 hs_count;
	struct {
		struct usb_interface_descriptor intf;
		struct usb_endpoint_descriptor_no_audio out, in;
	} __attribute__((packed)) fs, hs;
} __attribute__((packed)) descriptors = {
	.header = {
		.magic = LE32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
		.flags = LE32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC),
		.length = LE32(sizeof(descriptors)),
	},
	.fs_count = LE32(3),
	.hs_count = LE32(3),
	.fs = {
		.intf = { .bLength = sizeof(struct usb_interface_descriptor),
			  .bDescriptorType = USB_DT_INTERFACE, .bNumEndpoints = 2,
			  .bInterfaceClass = USB_CLASS_VENDOR_SPEC, .bInterfaceSubClass = 0x58,
			  .bInterfaceProtocol = 0x01, .iInterface = 1 },
		.out = { .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT,
			 .bEndpointAddress = 1 | USB_DIR_OUT, .bmAttributes = USB_ENDPOINT_XFER_BULK,
			 .wMaxPacketSize = LE16(64) },
		.in = { .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT,
			.bEndpointAddress = 2 | USB_DIR_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK,
			.wMaxPacketSize = LE16(64) },
	},
	.hs = {
		.intf = { .bLength = sizeof(struct usb_interface_descriptor),
			  .bDescriptorType = USB_DT_INTERFACE, .bNumEndpoints = 2,
			  .bInterfaceClass = USB_CLASS_VENDOR_SPEC, .bInterfaceSubClass = 0x58,
			  .bInterfaceProtocol = 0x01, .iInterface = 1 },
		.out = { .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT,
			 .bEndpointAddress = 1 | USB_DIR_OUT, .bmAttributes = USB_ENDPOINT_XFER_BULK,
			 .wMaxPacketSize = LE16(512) },
		.in = { .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT,
			.bEndpointAddress = 2 | USB_DIR_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK,
			.wMaxPacketSize = LE16(512) },
	},
};

static const struct {
	struct usb_functionfs_strings_head header;
	struct {
		__le16 code;
		const char str1[sizeof(STR_INTERFACE)];
	} __attribute__((packed)) lang0;
} __attribute__((packed)) strings = {
	.header = {
		.magic = LE32(FUNCTIONFS_STRINGS_MAGIC),
		.length = LE32(sizeof(strings)),
		.str_count = LE32(1),
		.lang_count = LE32(1),
	},
	.lang0 = { LE16(0x0409), STR_INTERFACE },
};

/* ---- helpers ---- */
static int write_all(int fd, const void *p, size_t n)
{
	const char *b = p;
	while (n) {
		ssize_t w = write(fd, b, n);
		if (w < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		b += w;
		n -= (size_t)w;
	}
	return 0;
}

static void wait_enabled(void)
{
	pthread_mutex_lock(&en_lock);
	while (!enabled)
		pthread_cond_wait(&en_cond, &en_lock);
	pthread_mutex_unlock(&en_lock);
}

static void drop_client(int fd)
{
	pthread_mutex_lock(&client_lock);
	if (client_fd == fd) {
		close(fd);
		client_fd = -1;
		logm("client gone");
	}
	pthread_mutex_unlock(&client_lock);
}

/* ---- ep0: control events ---- */
static void *ep0_thread(void *arg)
{
	int ep0 = (int)(intptr_t)arg;
	struct usb_functionfs_event ev[4];
	for (;;) {
		ssize_t n = read(ep0, ev, sizeof(ev));
		if (n < 0) {
			if (errno == EINTR) continue;
			logm("ep0 read: %s", strerror(errno));
			sleep(1);
			continue;
		}
		for (int i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
			switch (ev[i].type) {
			case FUNCTIONFS_ENABLE:
				logm("enabled");
				pthread_mutex_lock(&en_lock);
				enabled = 1;
				pthread_cond_broadcast(&en_cond);
				pthread_mutex_unlock(&en_lock);
				break;
			case FUNCTIONFS_DISABLE:
				logm("disabled");
				enabled = 0;
				break;
			case FUNCTIONFS_BIND:   logm("bind"); break;
			case FUNCTIONFS_UNBIND: logm("unbind"); enabled = 0; break;
			case FUNCTIONFS_SUSPEND: break;
			case FUNCTIONFS_RESUME: break;
			case FUNCTIONFS_SETUP:
				/* no vendor control requests: stall them */
				if (ev[i].u.setup.bRequestType & USB_DIR_IN) {
					if (write(ep0, NULL, 0) < 0) {}
				} else {
					if (read(ep0, NULL, 0) < 0) {}
				}
				break;
			}
		}
	}
	return NULL;
}

/* ---- OUT: host -> glasses ---- */
static void *out_thread(void *arg)
{
	int ep = (int)(intptr_t)arg;
	aio_context_t ctx = 0;
	char *bufs[MAXREQ];
	struct iocb cb[MAXREQ], *cbp[MAXREQ];
	struct io_event evs[MAXREQ];
	for (int i = 0; i < NREQ; i++)
		if (posix_memalign((void **)&bufs[i], 4096, BUFSZ)) { logm("oom"); exit(1); }

	if (io_setup_(NREQ, &ctx) < 0) { logm("out io_setup: %s", strerror(errno)); exit(1); }
	for (;;) {
		wait_enabled();
		int queued = 0;
		for (int i = 0; i < NREQ; i++) {
			memset(&cb[i], 0, sizeof(cb[i]));
			cb[i].aio_fildes = (uint32_t)ep;
			cb[i].aio_lio_opcode = IOCB_CMD_PREAD;
			cb[i].aio_buf = (uint64_t)(uintptr_t)bufs[i];
			cb[i].aio_nbytes = BUFSZ;
			cb[i].aio_data = (uint64_t)i;
			cbp[i] = &cb[i];
		}
		if (io_submit_(ctx, NREQ, cbp) != NREQ) {
			logm("out submit: %s", strerror(errno));
			sleep(1);
			continue;
		}
		queued = NREQ;
		while (queued) {
			long n = io_getevents_(ctx, 1, NREQ, evs, NULL);
			if (n < 0) {
				if (errno == EINTR) continue;
				logm("out getevents: %s", strerror(errno));
				break;
			}
			for (long k = 0; k < n; k++) {
				int i = (int)evs[k].data;
				long res = (long)evs[k].res;
				queued--;
				if (res < 0) {
					/* -ESHUTDOWN etc: link went away, drain the rest */
					continue;
				}
				out_bytes += (uint64_t)res;
				if (echo) {
					if (write_all(ep_in_fd, bufs[i], (size_t)res) == 0)
						in_bytes += (uint64_t)res;
				} else if (!bench) {
					int fd = client_fd;
					if (fd >= 0 && write_all(fd, bufs[i], (size_t)res) < 0)
						drop_client(fd);
				}
				if (enabled && io_submit_(ctx, 1, &cbp[i]) == 1)
					queued++;
			}
		}
		logm("out: queue drained, waiting for the host");
		usleep(100000);
	}
	return NULL;
}

/* ---- IN: glasses -> host ---- */
static void *in_thread(void *arg)
{
	int ep = (int)(intptr_t)arg;
	aio_context_t ctx = 0;
	char *bufs[MAXREQ];
	struct iocb cb[MAXREQ], *cbp[MAXREQ];
	struct io_event evs[MAXREQ];
	for (int i = 0; i < NREQ; i++)
		if (posix_memalign((void **)&bufs[i], 4096, BUFSZ)) { logm("oom"); exit(1); }
	int free_slot[MAXREQ], nfree;

	if (io_setup_(NREQ, &ctx) < 0) { logm("in io_setup: %s", strerror(errno)); exit(1); }
	for (int i = 0; i < NREQ; i++) {
		memset(&cb[i], 0, sizeof(cb[i]));
		cb[i].aio_fildes = (uint32_t)ep;
		cb[i].aio_lio_opcode = IOCB_CMD_PWRITE;
		cb[i].aio_buf = (uint64_t)(uintptr_t)bufs[i];
		cb[i].aio_data = (uint64_t)i;
		cbp[i] = &cb[i];
	}
	for (;;) {
		wait_enabled();
		nfree = NREQ;
		for (int i = 0; i < NREQ; i++) free_slot[i] = i;
		int inflight = 0;
		while (enabled || inflight) {
			/* fill free slots */
			while (nfree && enabled) {
				int i = free_slot[nfree - 1];
				ssize_t got;
				if (bench) {
					got = BUFSZ;
				} else {
					int fd = client_fd;
					if (fd < 0) break;
					got = read(fd, bufs[i], BUFSZ);
					if (got <= 0) { drop_client(fd); break; }
				}
				cb[i].aio_nbytes = (uint64_t)got;
				if (io_submit_(ctx, 1, &cbp[i]) != 1) break;
				nfree--;
				inflight++;
				if (!bench) break;  /* do not block on the client with idle slots in flight */
			}
			if (!inflight) {
				if (!enabled) break;
				usleep(bench ? 1000 : 2000);
				continue;
			}
			struct timespec t = { 0, 20 * 1000000 };
			long n = io_getevents_(ctx, 1, NREQ, evs, &t);
			if (n < 0 && errno != EINTR) break;
			for (long k = 0; k < n; k++) {
				int i = (int)evs[k].data;
				inflight--;
				free_slot[nfree++] = i;
				if ((long)evs[k].res > 0) in_bytes += (uint64_t)evs[k].res;
			}
		}
		usleep(100000);
	}
	return NULL;
}

/* ---- local client socket ---- */
static void *accept_thread(void *arg)
{
	(void)arg;
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strncpy(a.sun_path, sock_path, sizeof(a.sun_path) - 1);
	unlink(sock_path);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 1) < 0) {
		logm("socket %s: %s", sock_path, strerror(errno));
		return NULL;
	}
	chmod(sock_path, 0666);
	for (;;) {
		int c = accept(s, NULL, NULL);
		if (c < 0) continue;
		int sz = 1 << 20;
		setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
		setsockopt(c, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
		pthread_mutex_lock(&client_lock);
		if (client_fd >= 0) close(client_fd);   /* newest client wins */
		client_fd = c;
		pthread_mutex_unlock(&client_lock);
		logm("client connected");
	}
	return NULL;
}

static int open_ep(const char *name, int flags)
{
	char p[256];
	snprintf(p, sizeof(p), "%s/%s", mnt, name);
	int fd = open(p, flags);
	if (fd < 0) logm("open %s: %s", p, strerror(errno));
	return fd;
}

int main(int argc, char **argv)
{
	int opt;
	while ((opt = getopt(argc, argv, "m:s:beq:z:")) != -1) {
		switch (opt) {
		case 'm': mnt = optarg; break;
		case 's': sock_path = optarg; break;
		case 'b': bench = 1; break;
		case 'e': echo = 1; break;
		case 'q': NREQ = atoi(optarg); if (NREQ < 1) NREQ = 1; if (NREQ > MAXREQ) NREQ = MAXREQ; break;
		case 'z': BUFSZ = (size_t)atoi(optarg) * 1024; if (BUFSZ < 512) BUFSZ = 512; break;
		default:
			fprintf(stderr, "usage: %s [-m ffs_mount] [-s socket] [-b]\n", argv[0]);
			return 2;
		}
	}
	signal(SIGPIPE, SIG_IGN);

	int ep0 = open_ep("ep0", O_RDWR);
	if (ep0 < 0) return 1;
	if (write_all(ep0, &descriptors, sizeof(descriptors)) < 0) { logm("descriptors: %s", strerror(errno)); return 1; }
	if (write_all(ep0, &strings, sizeof(strings)) < 0) { logm("strings: %s", strerror(errno)); return 1; }
	logm("descriptors written, %d x %zu KB queued per direction%s", NREQ, BUFSZ / 1024,
	     echo ? ", ECHO" : bench ? ", BENCH" : "");

	int ep1 = open_ep("ep1", O_RDWR);
	int ep2 = open_ep("ep2", O_RDWR);
	if (ep1 < 0 || ep2 < 0) return 1;

	pthread_t t;
	pthread_create(&t, NULL, ep0_thread, (void *)(intptr_t)ep0);
	pthread_create(&t, NULL, out_thread, (void *)(intptr_t)ep1);
	ep_in_fd = ep2;
	if (!echo) pthread_create(&t, NULL, in_thread, (void *)(intptr_t)ep2);
	if (!bench && !echo) pthread_create(&t, NULL, accept_thread, NULL);

	uint64_t po = 0, pi = 0;
	for (;;) {
		sleep(1);
		uint64_t o = out_bytes, i = in_bytes;
		if (o != po || i != pi)
			logm("out %.1f MB/s  in %.1f MB/s", (o - po) / 1048576.0, (i - pi) / 1048576.0);
		po = o; pi = i;
	}
}
