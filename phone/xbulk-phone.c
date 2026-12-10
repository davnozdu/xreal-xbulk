/*
 * xbulk-phone - phone side of the xbulk tunnel (PROTOCOL.md), for rooted phones.
 * Runs from the cast-cancel Magisk/KernelSU module; without root XREAL Stream does
 * the same for its own sessions.
 *
 *  - finds XREAL glasses that expose the tunnel interface (ff/58/01), claims it via
 *    usbfs (root: no permission dialog), says HELLO and keeps the link with PINGs;
 *  - CONNECT from the glasses (libxtun: apps' internet) -> TCP connect from the phone;
 *  - OPEN :8765 from the glasses (XREAL Stream media) -> this phone's 127.0.0.1:8765;
 *  - 127.0.0.1:18764 here -> the glasses' launcher :8764 (XREAL Stream control);
 *  - 127.0.0.1:8022 here -> the glasses' ssh :22 (adb forward tcp:N tcp:8022, then ssh -p N);
 *  - idles on kernel uevents (NETLINK_KOBJECT_UEVENT): a plug, a replug or the glasses
 *    adding the tunnel interface to their gadget wakes it up, so there is no sysfs scan
 *    while nothing is attached; a 30 s fallback rescan covers a missed event.
 *
 *  - UDP flows of the glasses' apps (T_UDPOPEN/T_UDP) -> a connected UDP socket here;
 *  - DNS queries from the glasses (T_DNSQ) -> Android's own resolver (private DNS, VPN).
 *
 * Build (NDK): aarch64-linux-android29-clang -O2 -o xbulk-phone xbulk-phone.c -landroid
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <android/multinetwork.h>
#include <linux/usbdevice_fs.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { T_HELLO = 1, T_OPEN = 2, T_CONNECT = 3, T_OPENED = 4, T_DATA = 5, T_CLOSE = 6, T_CREDIT = 7,
       T_RESET = 8, T_PAD = 9, T_PING = 10, T_DNSQ = 11, T_DNSA = 12,
       T_UDPOPEN = 13, T_UDP = 14 };
#define HELLO_DNS 1u
#define HELLO_UDP 2u
#define MAXU 256
#define UDP_IDLE_MS 180000
#define HDR 8
#define WINDOW (1024 * 1024)
#define READ_MAX (16 * 1024)
#define CTL_PORT 18764
#define MEDIA_PORT 8765
#define MAXS 256

static int ufd = -1, ep_out, ep_in, ifnum;
static size_t wmax = 256 * 1024;
static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tlock = PTHREAD_MUTEX_INITIALIZER;
static volatile int linked, dead;
static volatile int64_t last_rx, last_tx;
static uint32_t peer_window = 256 * 1024;
static int verbose;

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void logm(const char *fmt, ...)
{
	char t[32];
	time_t now = time(NULL);
	strftime(t, sizeof(t), "%m-%d %H:%M:%S", localtime(&now));
	va_list ap;
	fprintf(stderr, "%s xbulk-phone: ", t);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---------------- streams ---------------- */
struct stream {
	int used, fd, refs;
	uint16_t sid;
	pthread_mutex_t m;
	pthread_cond_t c;
	uint32_t credit;          /* DATA we may send */
	char *q;                  /* DATA from the glasses waiting for the socket */
	size_t qlen;
	int got_close, sent_close, gone;
};
static struct stream st[MAXS];

static struct stream *st_get(uint16_t sid)
{
	struct stream *r = NULL;
	pthread_mutex_lock(&tlock);
	for (int i = 0; i < MAXS; i++)
		if (st[i].used && st[i].sid == sid && !st[i].gone) { r = &st[i]; r->refs++; break; }
	pthread_mutex_unlock(&tlock);
	return r;
}

static void st_put(struct stream *s)
{
	pthread_mutex_lock(&tlock);
	if (--s->refs == 0) {
		close(s->fd);
		free(s->q);
		pthread_mutex_destroy(&s->m);
		pthread_cond_destroy(&s->c);
		memset(s, 0, sizeof(*s));
	}
	pthread_mutex_unlock(&tlock);
}

static struct stream *st_new(uint16_t sid, int fd)
{
	struct stream *r = NULL;
	pthread_mutex_lock(&tlock);
	for (int i = 0; i < MAXS; i++) {
		if (st[i].used) continue;
		r = &st[i];
		memset(r, 0, sizeof(*r));
		r->used = 1;
		r->fd = fd;
		r->sid = sid;
		r->refs = 1;          /* the table */
		r->credit = peer_window;
		pthread_mutex_init(&r->m, NULL);
		pthread_cond_init(&r->c, NULL);
		break;
	}
	pthread_mutex_unlock(&tlock);
	return r;
}

/* mark gone, wake the threads, drop the table reference */
static void st_kill(struct stream *s)
{
	pthread_mutex_lock(&s->m);
	int was = s->gone;
	s->gone = 1;
	pthread_cond_broadcast(&s->c);
	pthread_mutex_unlock(&s->m);
	if (was) return;
	shutdown(s->fd, SHUT_RDWR);
	st_put(s);
}

/* ---------------- USB ---------------- */
static int bulk(int ep, void *buf, size_t len, int timeout)
{
	struct usbdevfs_bulktransfer bt = { .ep = (unsigned)ep, .len = (unsigned)len, .timeout = (unsigned)timeout, .data = buf };
	return ioctl(ufd, USBDEVFS_BULK, &bt);
}

static int send_frame(int type, uint16_t sid, const void *pay, uint32_t len)
{
	size_t total = HDR + len, pad = total % 512 == 0 ? HDR + 1 : 0;
	char stackbuf[64], *buf = total + pad <= sizeof(stackbuf) ? stackbuf : malloc(total + pad);
	if (!buf) return -1;
	buf[0] = (char)type; buf[1] = 0;
	memcpy(buf + 2, &sid, 2);
	memcpy(buf + 4, &len, 4);
	if (len) memcpy(buf + HDR, pay, len);
	if (pad) {
		uint32_t one = 1;
		buf[total] = T_PAD; buf[total + 1] = 0; buf[total + 2] = 0; buf[total + 3] = 0;
		memcpy(buf + total + 4, &one, 4);
		buf[total + 8] = 0;
	}
	int rc = 0;
	pthread_mutex_lock(&wlock);
	for (size_t pos = 0; pos < total + pad && !dead;) {
		size_t n = total + pad - pos < wmax ? total + pad - pos : wmax;
		int w = bulk(ep_out, buf + pos, n, 5000);
		if (w < 0 && wmax > READ_MAX && (errno == EINVAL || errno == ENOMEM)) { wmax = READ_MAX; continue; }
		if (w <= 0) { rc = -1; dead = 1; break; }
		pos += (size_t)w;
	}
	last_tx = now_ms();
	pthread_mutex_unlock(&wlock);
	if (buf != stackbuf) free(buf);
	return rc;
}

/* ---------------- stream threads ---------------- */
static void *pump(void *arg)   /* socket -> DATA */
{
	struct stream *s = arg;
	size_t cap = 256 * 1024 - 64;
	char *buf = malloc(cap);
	while (buf) {
		pthread_mutex_lock(&s->m);
		while (!s->credit && !s->gone) pthread_cond_wait(&s->c, &s->m);
		size_t n = s->credit < cap ? s->credit : cap;
		int gone = s->gone;
		pthread_mutex_unlock(&s->m);
		if (gone) break;
		ssize_t r = read(s->fd, buf, n);
		if (r == 0) {
			send_frame(T_CLOSE, s->sid, NULL, 0);
			pthread_mutex_lock(&s->m);
			s->sent_close = 1;
			int done = s->got_close && !s->qlen;
			pthread_mutex_unlock(&s->m);
			if (done) st_kill(s);
			break;
		}
		if (r < 0) {
			if (errno == EINTR) continue;
			pthread_mutex_lock(&s->m);
			int g = s->gone;
			pthread_mutex_unlock(&s->m);
			if (!g) { send_frame(T_RESET, s->sid, NULL, 0); st_kill(s); }
			break;
		}
		pthread_mutex_lock(&s->m);
		s->credit -= (uint32_t)r;
		pthread_mutex_unlock(&s->m);
		if (send_frame(T_DATA, s->sid, buf, (uint32_t)r) < 0) break;
	}
	free(buf);
	st_put(s);
	return NULL;
}

static void *drain(void *arg)  /* queued DATA -> socket, CREDIT back */
{
	struct stream *s = arg;
	char *buf = malloc(WINDOW);
	while (buf) {
		pthread_mutex_lock(&s->m);
		while (!s->qlen && !s->gone && !(s->got_close)) pthread_cond_wait(&s->c, &s->m);
		if (s->gone) { pthread_mutex_unlock(&s->m); break; }
		if (!s->qlen && s->got_close) {
			int done = s->sent_close;
			pthread_mutex_unlock(&s->m);
			shutdown(s->fd, SHUT_WR);
			if (done) st_kill(s);
			break;
		}
		size_t n = s->qlen;
		memcpy(buf, s->q, n);
		s->qlen = 0;
		pthread_mutex_unlock(&s->m);
		size_t off = 0;
		while (off < n) {
			ssize_t w = write(s->fd, buf + off, n - off);
			if (w < 0 && errno == EINTR) continue;
			if (w <= 0) break;
			off += (size_t)w;
		}
		if (off < n) { send_frame(T_RESET, s->sid, NULL, 0); st_kill(s); break; }
		uint32_t a = (uint32_t)n;
		send_frame(T_CREDIT, s->sid, &a, 4);
	}
	free(buf);
	st_put(s);
	return NULL;
}

static void st_start(struct stream *s)
{
	int one = 1;
	setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_mutex_lock(&tlock);
	s->refs += 2;
	pthread_mutex_unlock(&tlock);
	pthread_create(&t, &a, pump, s);
	pthread_create(&t, &a, drain, s);
	pthread_attr_destroy(&a);
}

/* ---------------- opening connections ---------------- */
struct opener { uint16_t sid; int fam, port; unsigned char addr[16]; int connect_frame; };

static int tcp_connect(int fam, const unsigned char *addr, int port_be, int timeout_ms, int *err)
{
	int fd = socket(fam == 6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) { *err = errno; return -1; }
	struct sockaddr_storage ss;
	socklen_t len;
	memset(&ss, 0, sizeof(ss));
	if (fam == 6) {
		struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
		a->sin6_family = AF_INET6;
		a->sin6_port = (in_port_t)port_be;
		memcpy(&a->sin6_addr, addr, 16);
		len = sizeof(*a);
	} else {
		struct sockaddr_in *a = (struct sockaddr_in *)&ss;
		a->sin_family = AF_INET;
		a->sin_port = (in_port_t)port_be;
		memcpy(&a->sin_addr, addr, 4);
		len = sizeof(*a);
	}
	if (connect(fd, (struct sockaddr *)&ss, len) < 0 && errno != EINPROGRESS) { *err = errno; close(fd); return -1; }
	struct pollfd p = { .fd = fd, .events = POLLOUT };
	if (poll(&p, 1, timeout_ms) <= 0) { *err = ETIMEDOUT; close(fd); return -1; }
	int e = 0;
	socklen_t el = sizeof(e);
	getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
	if (e) { *err = e; close(fd); return -1; }
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	*err = 0;
	return fd;
}

static void *opener(void *arg)
{
	struct opener *o = arg;
	int err = 0;
	int fd = tcp_connect(o->fam, o->addr, o->port, 15000, &err);
	if (verbose) {
		char a[64] = "?";
		inet_ntop(o->fam == 6 ? AF_INET6 : AF_INET, o->addr, a, sizeof(a));
		logm("stream %04x: %s %s:%d -> %s", o->sid, o->connect_frame ? "internet" : "media", a,
		     ntohs((uint16_t)o->port), err ? strerror(err) : "ok");
	}
	struct stream *s = fd >= 0 ? st_new(o->sid, fd) : NULL;
	if (fd >= 0 && !s) { close(fd); err = EMFILE; }
	if (o->connect_frame) {
		int32_t e = err;
		send_frame(T_OPENED, o->sid, &e, 4);
	} else if (!s) {
		send_frame(T_RESET, o->sid, NULL, 0);
	}
	if (s) st_start(s);
	free(o);
	return NULL;
}

/* ---------------- UDP flows ---------------- */
static struct uflow { int used, fd, gone; uint16_t sid; int64_t last; } uf[MAXU];

static void *udp_thread(void *arg)
{
	struct uflow *u = arg;
	unsigned char b[65536];
	for (;;) {
		pthread_mutex_lock(&tlock);
		int gone = u->gone || dead, fd = u->fd;
		int64_t last = u->last;
		pthread_mutex_unlock(&tlock);
		if (gone) break;
		if (now_ms() - last > UDP_IDLE_MS) { send_frame(T_RESET, u->sid, NULL, 0); break; }
		struct pollfd p = { .fd = fd, .events = POLLIN };
		if (poll(&p, 1, 1000) <= 0) continue;
		ssize_t n = recv(fd, b, sizeof(b), MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR || errno == ECONNREFUSED) continue;  /* ICMP: keep the flow */
			break;
		}
		pthread_mutex_lock(&tlock);
		u->last = now_ms();
		pthread_mutex_unlock(&tlock);
		send_frame(T_UDP, u->sid, b, (uint32_t)n);
	}
	pthread_mutex_lock(&tlock);
	close(u->fd);
	memset(u, 0, sizeof(*u));
	pthread_mutex_unlock(&tlock);
	return NULL;
}

static struct uflow *ufind_locked(uint16_t sid)
{
	for (int i = 0; i < MAXU; i++) if (uf[i].used && !uf[i].gone && uf[i].sid == sid) return &uf[i];
	return NULL;
}

static void udp_open(uint16_t sid, const unsigned char *p, uint32_t len)
{
	int32_t err = EINVAL;
	if (len >= 8 && (p[0] == 4 || (p[0] == 6 && len >= 20))) {
		int fam = p[0] == 6 ? AF_INET6 : AF_INET;
		struct sockaddr_storage ss;
		socklen_t sl;
		memset(&ss, 0, sizeof(ss));
		if (fam == AF_INET6) {
			struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
			a->sin6_family = AF_INET6;
			memcpy(&a->sin6_port, p + 2, 2);
			memcpy(&a->sin6_addr, p + 4, 16);
			sl = sizeof(*a);
		} else {
			struct sockaddr_in *a = (struct sockaddr_in *)&ss;
			a->sin_family = AF_INET;
			memcpy(&a->sin_port, p + 2, 2);
			memcpy(&a->sin_addr, p + 4, 4);
			sl = sizeof(*a);
		}
		int fd = socket(fam, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (fd < 0 || connect(fd, (struct sockaddr *)&ss, sl) < 0) {
			err = errno;
			if (fd >= 0) close(fd);
		} else {
			struct uflow *u = NULL;
			pthread_mutex_lock(&tlock);
			if (!ufind_locked(sid))
				for (int i = 0; i < MAXU && !u; i++)
					if (!uf[i].used) { u = &uf[i]; *u = (struct uflow){ .used = 1, .fd = fd, .sid = sid, .last = now_ms() }; }
			pthread_mutex_unlock(&tlock);
			pthread_t t;
			pthread_attr_t a;
			pthread_attr_init(&a);
			pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
			if (!u) { close(fd); err = EMFILE; }
			else if (pthread_create(&t, &a, udp_thread, u) != 0) {
				pthread_mutex_lock(&tlock); memset(u, 0, sizeof(*u)); pthread_mutex_unlock(&tlock);
				close(fd);
				err = EAGAIN;
			} else err = 0;
			pthread_attr_destroy(&a);
		}
	}
	send_frame(T_OPENED, sid, &err, 4);
}

/* true when sid was a UDP flow (now closed) */
static int udp_close(uint16_t sid)
{
	pthread_mutex_lock(&tlock);
	struct uflow *u = ufind_locked(sid);
	if (u) { u->gone = 1; shutdown(u->fd, SHUT_RDWR); }
	pthread_mutex_unlock(&tlock);
	return u != NULL;
}

/* ---------------- DNS ---------------- */
struct dnsq { uint16_t tag; uint32_t len; unsigned char q[]; };

static void *dns_thread(void *arg)
{
	struct dnsq *d = arg;
	unsigned char ans[4096];
	int n = 0, rcode = 0;
	int fd = android_res_nsend(0 /* default network */, d->q, d->len, 0);
	if (fd >= 0) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		if (poll(&p, 1, 5000) == 1) n = android_res_nresult(fd, &rcode, ans, sizeof(ans));
		else android_res_cancel(fd);
	}
	if (verbose) logm("dns %04x: %d bytes, rcode %d", d->tag, n, rcode);
	/* nothing back on failure: the glasses' resolver times out / retries as usual */
	if (n > 0) send_frame(T_DNSA, d->tag, ans, (uint32_t)n);
	free(d);
	return NULL;
}

static void spawn_opener(struct opener *o)
{
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &a, opener, o) != 0) free(o);
	pthread_attr_destroy(&a);
}

/* ---------------- frames from the glasses ---------------- */
static void handle(int type, uint16_t sid, const unsigned char *p, uint32_t len)
{
	last_rx = now_ms();
	if (type == T_HELLO) {
		uint32_t v, w;
		if (len < 8) return;
		memcpy(&v, p, 4);
		memcpy(&w, p + 4, 4);
		if (v != 1) return;
		peer_window = w;
		linked = 1;
		return;
	}
	if (!linked) return;
	struct stream *s;
	switch (type) {
	case T_DNSQ: {
		if (len < 12 || len > 4096) return;
		struct dnsq *d = malloc(sizeof(*d) + len);
		if (!d) return;
		d->tag = sid; d->len = len;
		memcpy(d->q, p, len);
		pthread_t t;
		pthread_attr_t a;
		pthread_attr_init(&a);
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&t, &a, dns_thread, d) != 0) free(d);
		pthread_attr_destroy(&a);
		return;
	}
	case T_UDPOPEN:
		udp_open(sid, p, len);
		return;
	case T_UDP: {
		pthread_mutex_lock(&tlock);
		struct uflow *u = ufind_locked(sid);
		int fd = u ? u->fd : -1;
		if (u) u->last = now_ms();
		pthread_mutex_unlock(&tlock);
		if (fd < 0) { send_frame(T_RESET, sid, NULL, 0); return; }
		if (send(fd, p, len, MSG_DONTWAIT) < 0) {}
		return;
	}
	case T_CONNECT: {
		if (len < 8 || (p[0] != 4 && p[0] != 6) || (p[0] == 6 && len < 20)) { send_frame(T_OPENED, sid, &(int32_t){ EINVAL }, 4); return; }
		struct opener *o = calloc(1, sizeof(*o));
		if (!o) return;
		o->sid = sid; o->fam = p[0]; o->connect_frame = 1;
		memcpy(&o->port, p + 2, 2);
		memcpy(o->addr, p + 4, p[0] == 4 ? 4 : 16);
		spawn_opener(o);
		return;
	}
	case T_OPEN: {
		uint16_t port = 0;
		if (len >= 2) memcpy(&port, p, 2);
		if (port != MEDIA_PORT || (sid & 0x8000)) { send_frame(T_RESET, sid, NULL, 0); return; }
		/* connect here, before the next frame: the player's request follows OPEN at once
		 * and must find the stream (a loopback connect completes or fails immediately) */
		unsigned char lo[16] = { 127, 0, 0, 1 };
		int err = 0, fd = tcp_connect(4, lo, htons(MEDIA_PORT), 500, &err);
		struct stream *ns = fd >= 0 ? st_new(sid, fd) : NULL;
		if (fd >= 0 && !ns) close(fd);
		if (!ns) { send_frame(T_RESET, sid, NULL, 0); return; }
		st_start(ns);
		return;
	}
	case T_DATA:
		if (!(s = st_get(sid))) { send_frame(T_RESET, sid, NULL, 0); return; }
		pthread_mutex_lock(&s->m);
		if (!s->q) s->q = malloc(WINDOW);
		int bad = !s->q || s->qlen + len > WINDOW;
		if (!bad) { memcpy(s->q + s->qlen, p, len); s->qlen += len; pthread_cond_broadcast(&s->c); }
		pthread_mutex_unlock(&s->m);
		if (bad) { send_frame(T_RESET, sid, NULL, 0); st_kill(s); }
		st_put(s);
		return;
	case T_CLOSE:
		if (!(s = st_get(sid))) return;
		pthread_mutex_lock(&s->m);
		s->got_close = 1;
		pthread_cond_broadcast(&s->c);
		pthread_mutex_unlock(&s->m);
		st_put(s);
		return;
	case T_CREDIT:
		if (len < 4 || !(s = st_get(sid))) return;
		uint32_t n;
		memcpy(&n, p, 4);
		pthread_mutex_lock(&s->m);
		s->credit += n;
		pthread_cond_broadcast(&s->c);
		pthread_mutex_unlock(&s->m);
		st_put(s);
		return;
	case T_RESET:
		if (udp_close(sid)) return;
		if ((s = st_get(sid))) { st_kill(s); st_put(s); }
		return;
	default:
		return;
	}
}

/* ---------------- control listener for XREAL Stream ---------------- */
static uint16_t next_sid = 0x8001;
static pthread_mutex_t sid_lock = PTHREAD_MUTEX_INITIALIZER;
struct fwd { int fd; uint16_t local, remote; };
static struct fwd fwds[] = { { -1, CTL_PORT, 8764 }, { -1, 8022, 22 } };

static void *ctl_thread(void *arg)
{
	struct fwd *f = arg;
	int ctl_fd = f->fd;
	/* the listener lives as long as the daemon: XREAL Stream sees that the daemon is
	 * installed (and leaves USB to it) even while no glasses are linked */
	for (;;) {
		int c = accept4(ctl_fd, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) { usleep(100000); continue; }
		if (!linked || dead) {
			/* RST, not FIN: XREAL Stream tells "daemon here, no tunnel" from a launcher refusal */
			struct linger lg = { 1, 0 };
			setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
			close(c);
			continue;
		}
		pthread_mutex_lock(&sid_lock);
		uint16_t sid = next_sid;
		next_sid = next_sid >= 0xffff ? 0x8001 : next_sid + 1;
		pthread_mutex_unlock(&sid_lock);
		struct stream *s = st_new(sid, c);
		if (!s) { close(c); continue; }
		uint16_t port = f->remote;
		send_frame(T_OPEN, sid, &port, 2);
		st_start(s);
	}
	return NULL;
}

static void *ping_thread(void *arg)
{
	(void)arg;
	while (!dead) {
		usleep(500000);
		if (now_ms() - last_tx >= 1000) send_frame(T_PING, 0, NULL, 0);
	}
	return NULL;
}

/* ---------------- device discovery ---------------- */
static int read_hex(const char *dir, const char *name)
{
	char p[512], b[32];
	snprintf(p, sizeof(p), "%s/%s", dir, name);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	return (int)strtol(b, NULL, 16);
}

static int read_dec(const char *dir, const char *name)
{
	char p[512], b[32];
	snprintf(p, sizeof(p), "%s/%s", dir, name);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	return atoi(b);
}

/* 0 and fills node/ifnum/eps when glasses with the tunnel interface are attached */
static int find_glasses(char *node, size_t nodelen)
{
	DIR *d = opendir("/sys/bus/usb/devices");
	if (!d) return -1;
	struct dirent *e;
	int found = -1;
	while ((e = readdir(d)) && found < 0) {
		if (!strchr(e->d_name, ':')) continue;          /* interfaces are "1-1:1.N" */
		char idir[300], ddir[300];
		snprintf(idir, sizeof(idir), "/sys/bus/usb/devices/%s", e->d_name);
		if (read_hex(idir, "bInterfaceClass") != 0xff || read_hex(idir, "bInterfaceSubClass") != 0x58 ||
		    read_hex(idir, "bInterfaceProtocol") != 0x01)
			continue;
		snprintf(ddir, sizeof(ddir), "/sys/bus/usb/devices/%.*s", (int)(strchr(e->d_name, ':') - e->d_name), e->d_name);
		if (read_hex(ddir, "idVendor") != 0x3318) continue;
		int bus = read_dec(ddir, "busnum"), dev = read_dec(ddir, "devnum");
		ifnum = read_hex(idir, "bInterfaceNumber");
		ep_out = ep_in = 0;
		DIR *x = opendir(idir);
		struct dirent *f;
		while (x && (f = readdir(x))) {
			if (strncmp(f->d_name, "ep_", 3)) continue;
			int a = (int)strtol(f->d_name + 3, NULL, 16);
			if (a & 0x80) ep_in = a; else if (a) ep_out = a;
		}
		if (x) closedir(x);
		if (bus > 0 && dev > 0 && ep_in && ep_out) {
			snprintf(node, nodelen, "/dev/bus/usb/%03d/%03d", bus, dev);
			found = 0;
		}
	}
	closedir(d);
	return found;
}

/* ---------------- session ---------------- */
/* 0 — the interface is not ours to take (absent, or the app holds it), 1 — claimed but no
 * HELLO came, 2 — it was linked and the link just dropped (claim again at once). */
static int session(const char *node)
{
	ufd = open(node, O_RDWR | O_CLOEXEC);
	if (ufd < 0) { logm("open %s: %s", node, strerror(errno)); return 0; }
	unsigned int itf = (unsigned)ifnum;
	if (ioctl(ufd, USBDEVFS_CLAIMINTERFACE, &itf) < 0) {
		/* XREAL Stream may hold it (no root path): leave it to the app */
		if (verbose) logm("claim %s if %d: %s", node, ifnum, strerror(errno));
		close(ufd);
		ufd = -1;
		return 0;
	}
	dead = 0;
	linked = 0;
	int ever = 0;   /* a HELLO arrived at least once: the link dropped, not the glasses */
	wmax = 256 * 1024;
	last_rx = last_tx = now_ms();
	/* HELLO: version, window, features, then the phone's LAN (Wi-Fi) IPv4 and prefix
	 * length, so the glasses can look for servers on that network (file manager) */
	uint32_t h[5] = { 1, WINDOW, HELLO_DNS | HELLO_UDP, 0, 0 };
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) == 0) {
		for (int pass = 0; pass < 2 && !h[3]; pass++)
			for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
				if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !p->ifa_netmask) continue;
				if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
				/* Wi-Fi or Ethernet first; never the glasses' own USB link (169.254) */
				if (pass == 0 && strncmp(p->ifa_name, "wlan", 4) && strncmp(p->ifa_name, "eth", 3)) continue;
				uint32_t a = ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
				uint32_t m = ntohl(((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr);
				if ((ntohl(a) >> 16) == 0xa9fe || ((ntohl(a) >> 24) == 10 && pass == 1)) continue;
				uint32_t bits = 0;
				while (m & 0x80000000u) { bits++; m <<= 1; }
				if (bits < 16 || bits > 30) continue;
				memcpy(&h[3], &a, 4);
				h[4] = bits;
				break;
			}
		freeifaddrs(ifa);
	}
	send_frame(T_HELLO, 0, h, 20);

	unsigned char *rb = malloc(READ_MAX), *acc = malloc(HDR + WINDOW + READ_MAX);
	size_t have = 0;
	pthread_t pt = 0;
	int64_t hello_by = now_ms() + 1500;
	while (rb && acc && !dead) {
		int n = bulk(ep_in, rb, READ_MAX, 1000);
		if (n < 0) {
			if (errno == ENODEV || errno == ESHUTDOWN || errno == EPROTO || errno == EPIPE) break;
			if (!linked && now_ms() > hello_by) { logm("no HELLO from the glasses"); break; }
			if (linked && now_ms() - last_rx > 3000) { logm("glasses silent for 3 s"); break; }
			continue;
		}
		if (have + (size_t)n > HDR + WINDOW + READ_MAX) break;
		memcpy(acc + have, rb, (size_t)n);
		have += (size_t)n;
		size_t off = 0;
		while (have - off >= HDR) {
			uint16_t sid;
			uint32_t len;
			memcpy(&sid, acc + off + 2, 2);
			memcpy(&len, acc + off + 4, 4);
			if (len > WINDOW) { dead = 1; break; }
			if (have - off < HDR + len) break;
			int was = linked;
			handle(acc[off], sid, acc + off + HDR, len);
			off += HDR + len;
			if (!was && linked) {
				ever = 1;
				logm("linked (%s), glasses window %u KB", node, peer_window / 1024);
				pthread_create(&pt, NULL, ping_thread, NULL);
			}
		}
		if (off) { memmove(acc, acc + off, have - off); have -= off; }
	}
	dead = 1;
	linked = 0;
	if (pt) pthread_join(pt, NULL);
	pthread_mutex_lock(&tlock);
	int ids[MAXS], k = 0;
	for (int i = 0; i < MAXS; i++) if (st[i].used && !st[i].gone) ids[k++] = st[i].sid;
	pthread_mutex_unlock(&tlock);
	for (int i = 0; i < k; i++) { struct stream *s = st_get((uint16_t)ids[i]); if (s) { st_kill(s); st_put(s); } }
	pthread_mutex_lock(&tlock);
	for (int i = 0; i < MAXU; i++) if (uf[i].used && !uf[i].gone) { uf[i].gone = 1; shutdown(uf[i].fd, SHUT_RDWR); }
	pthread_mutex_unlock(&tlock);
	free(rb);
	free(acc);
	ioctl(ufd, USBDEVFS_RELEASEINTERFACE, &itf);
	close(ufd);
	ufd = -1;
	logm("session ended");
	return ever ? 2 : 1;
}

/* ---------------- idle: wait for kernel uevents, do not scan ---------------- */
/* The glasses add the tunnel interface to their gadget only while "USB Tunnel" is on, and
 * that re-enumerates the device; a plug is a uevent too. So while there is nothing to claim
 * the daemon can sleep on NETLINK_KOBJECT_UEVENT and wake up on exactly those two events
 * instead of walking /sys/bus/usb/devices once a second (a wakeup a second, all night). */
static int uevent_open(void)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	if (fd < 0) return -1;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int err = errno;
		close(fd);
		errno = err;
		return -1;
	}
	return fd;
}

/* Sleep until a USB change or ms; the timeout is only a fallback for a missed event. */
static void wait_change(int nl, int ms)
{
	if (nl < 0) { poll(NULL, 0, ms); return; }
	struct pollfd p = { .fd = nl, .events = POLLIN };
	if (poll(&p, 1, ms) > 0) {
		char b[2048];
		while (recv(nl, b, sizeof(b), MSG_DONTWAIT) > 0) {}
	}
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "-v")) verbose = 1;
	signal(SIGPIPE, SIG_IGN);
	logm("started");
	for (size_t i = 0; i < sizeof(fwds) / sizeof(fwds[0]); i++) {
		struct fwd *f = &fwds[i];
		f->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		int one = 1;
		setsockopt(f->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(f->local),
					 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		pthread_t ct;
		if (bind(f->fd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(f->fd, 8) == 0)
			pthread_create(&ct, NULL, ctl_thread, f);
		else
			logm("listen 127.0.0.1:%d: %s", f->local, strerror(errno));
	}
	char node[64];
	int nl = uevent_open();
	if (nl < 0) logm("uevent: %s, polling every 4 s instead", strerror(errno));
	for (;;) {
		/* 2 = a link just dropped with the glasses still attached: take it back at once.
		 * 1 = claimed but the glasses never answered: retry in a second.
		 * 0 = nothing to claim: sleep until USB actually changes. */
		int r = find_glasses(node, sizeof(node)) == 0 ? session(node) : 0;
		if (r == 2) continue;
		wait_change(nl, r == 1 ? 1000 : (nl >= 0 ? 30000 : 4000));
	}
}
