/*
 * tunnel.c - xbulkd tunnel mode: TCP streams over the bulk channel.
 * Protocol: PROTOCOL.md. Included by xbulkd.c (shares NREQ, BUFSZ, logm, AIO).
 *
 * One thread, one epoll loop. USB I/O is native AIO whose completions signal an
 * eventfd (IOCB_FLAG_RESFD), sockets are non-blocking, so nothing ever blocks:
 * a slow consumer only stops its own stream (per-stream credit window).
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

enum { T_HELLO = 1, T_OPEN = 2, T_CONNECT = 3, T_OPENED = 4, T_DATA = 5, T_CLOSE = 6, T_CREDIT = 7, T_RESET = 8, T_PAD = 9, T_PING = 10,
       T_DNSQ = 11, T_DNSA = 12, T_UDPOPEN = 13, T_UDP = 14 };
#define HDR 8
#define PROTO_VERSION 1
#define WINDOW (1024 * 1024)          /* what we accept per stream */
#define MAXPAY WINDOW                  /* largest frame payload we accept */
#define CREDIT_STEP (128 * 1024)
#define MAXS 256
#define CTRL_MAX (64 * 1024)
#define PADRES 16                      /* room kept for a PAD frame */
#define APP_FLAG "/tmp/xbulk.app"
#define DNS_FLAG "/tmp/xbulk.dns"   /* libxtun sends DNS queries to us while this exists */
#define DNS_PORT 53                 /* 127.0.0.1:53, first nameserver in /etc/resolv.conf */
#define RESOLV "/etc/resolv.conf"
#define RESOLV_LINE "nameserver 127.0.0.1 # xbulk\n"
#define RESOLV_FAST "options timeout:1 attempts:1 # xbulk\n"
#define HELLO_DNS 1u                 /* HELLO feature bit: the phone answers T_DNSQ */
#define HELLO_UDP 2u                 /* HELLO feature bit: the phone relays UDP flows */
#define HELLO_INET 4u                /* HELLO feature bit: the phone relays internet for the whole system */
#define INET_FLAG "/tmp/xbulk.inet" /* the session can carry internet: xbulk-tun.sh follows this file */
#define UDP_FLAG "/tmp/xbulk.udp"   /* libxtun hands UDP to us while this exists */
#define LAN_FILE "/tmp/xbulk.lan"   /* the phone's LAN, "192.168.0.143/24" (file manager scan) */
#define MAXU 128
#define MAXA 4                      /* SOCKS5 UDP associations (tun2socks keeps one) */
#define UDP_IDLE_MS 120000
#define TAG_EVFD 1
#define TAG_EP0 2
#define TAG_LISTEN 3
#define TAG_REDIR 4
#define TAG_DNS 5
#define TAG_SOCKS 6
#define TAG_SUDP 7                  /* 7 .. 7+MAXA-1: SOCKS5 UDP relay sockets */
#define REDIR_HDR 20           /* libxtun request: u8 ver, u8 family, u16 port (BE), u8 addr[16] */
#define TAG_STREAM 16
#define TAG_UDP (TAG_STREAM + MAXS)

struct stream {
	int used, fd, connecting, port;
	uint16_t sid;
	char *q;                 /* peer DATA not yet written to the socket */
	size_t qoff, qlen;
	uint32_t credit;         /* DATA bytes we may still send */
	uint32_t ack;            /* written to the socket, not yet CREDITed */
	int eof_sent;            /* our socket hit EOF, CLOSE sent */
	int wait_hdr;            /* redirect: still reading the libxtun request */
	int wait_open;           /* redirect: CONNECT sent, waiting for OPENED */
	int async;               /* redirect for a non-blocking connect: no result byte */
	int is_udp;              /* redirect: a UDP flow request (version 3), see uflow */
	int socks;               /* SOCKS5 client (tun2socks for the kernel and static programs): 1 greeting, 2 request */
	int assoc;               /* >0: this stream is a SOCKS5 UDP association's control connection */
	size_t hdr_len;
	unsigned char hdr[64];
	int peer_closed;         /* CLOSE received: shut the socket's write side when q drains */
	int wr_shut;
	uint32_t ev;             /* current epoll mask */
};

static struct stream st[MAXS];
static int epfd, evfd, t_ep0, t_out, t_in, lfd = -1, rfd = -1, dfd = -1, sfd = -1;
static int peer_dns, peer_udp, peer_inet;
/* UDP flows: an app's datagrams to one internet address go to a relay socket here
 * (127.0.0.1:<port>), travel as T_UDP and leave the phone from a socket connected there */
static struct uflow {
	int used, fd, wait;
	uint16_t sid;
	struct sockaddr_storage app;   /* where the app's datagrams came from */
	socklen_t applen;
	int assoc;                     /* >= 0: the flow came in over a SOCKS5 UDP association */
	struct sockaddr_storage dst;   /* its destination (needed to build the reply header) */
	socklen_t dstlen;
	char *pend;                    /* first datagram held while OPENED is on its way */
	size_t pendlen;
	int64_t last;
} uf[MAXU];
/* SOCKS5 UDP ASSOCIATE for tun2socks: one relay socket per client (hev keeps one), datagrams
 * carry their destination in a SOCKS5 header instead of a separate relay port per flow */
static struct sockudp {
	int used, fd;
	struct sockaddr_storage peer;  /* where datagrams come from, replies go back there */
	socklen_t peerlen;
} su[MAXA];
/* DNS queries waiting for the phone: tag (frame sid) -> who asked */
#define DNS_PEND 64
static struct { uint16_t tag; int used; struct sockaddr_storage from; socklen_t fromlen; } dpend[DNS_PEND];
static uint16_t dns_tag;
static int redir_port = 1081;    /* -I: internet redirect port for libxtun (0 = off) */
static int socks_port = 1080;    /* -S: SOCKS5 (CONNECT, IPv4/IPv6) for tun2socks (0 = off) */
static aio_context_t actx;
static int usb_on, linked, tx_full;
static uint32_t peer_window = 256 * 1024;
static uint16_t next_sid = 1;
static int64_t last_rx, last_tx;
static int listen_port = 8765, remote_port = 8765;
static int allow[8] = { 8764, 22 }, nallow = 2;   /* launcher control, ssh */
static int verbose;

static char *inb[MAXREQ], *outb[MAXREQ];
static size_t inlen[MAXREQ];
static int inbusy[MAXREQ], outbusy[MAXREQ];
static int fill = -1;
static char ctrlq[CTRL_MAX];
static size_t ctrlq_len;
static char *carry;
static size_t carry_len;
static struct iocb icb_in[MAXREQ], icb_out[MAXREQ];
static uint64_t t_out_bytes, t_in_bytes;

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static void put_hdr(char *p, int type, uint16_t sid, uint32_t len)
{
	p[0] = (char)type; p[1] = 0;
	memcpy(p + 2, &sid, 2);
	memcpy(p + 4, &len, 4);
}

static void update_all(void);
static void session_end(const char *why);
static void assoc_close(int ai);
static void resolv_mark(int on);

/* ---- IN (glasses -> host) ---- */
static void tx_submit(void)
{
	if (fill < 0 || inlen[fill] == 0) return;
	int i = fill;
	if (inlen[i] % 512 == 0) {
		put_hdr(inb[i] + inlen[i], T_PAD, 0, 1);
		inb[i][inlen[i] + HDR] = 0;
		inlen[i] += HDR + 1;
	}
	struct iocb *p = &icb_in[i];
	memset(p, 0, sizeof(*p));
	p->aio_fildes = (uint32_t)t_in;
	p->aio_lio_opcode = IOCB_CMD_PWRITE;
	p->aio_buf = (uint64_t)(uintptr_t)inb[i];
	p->aio_nbytes = inlen[i];
	p->aio_data = 0x100 | (unsigned)i;
	p->aio_flags = IOCB_FLAG_RESFD;
	p->aio_resfd = (uint32_t)evfd;
	fill = -1;
	if (io_submit_(actx, 1, &p) != 1) {
		logm("in submit: %s", strerror(errno));
		inlen[i] = 0;
		return;
	}
	inbusy[i] = 1;
	last_tx = now_ms();
}

/* Pointer to `need` free bytes at the end of the slot being filled, or NULL. */
static char *tx_room(size_t need)
{
	if (fill >= 0 && inlen[fill] + need + PADRES > BUFSZ) tx_submit();
	if (fill < 0) {
		for (int i = 0; i < NREQ; i++)
			if (!inbusy[i]) { fill = i; inlen[i] = 0; break; }
	}
	if (fill < 0) {
		if (!tx_full) { tx_full = 1; update_all(); }
		return NULL;
	}
	return inb[fill] + inlen[fill];
}

static void tx_frame(int type, uint16_t sid, const void *pay, uint32_t len)
{
	char *p = NULL;
	if (!ctrlq_len) p = tx_room(HDR + len);
	if (!p) {
		if (ctrlq_len + HDR + len > CTRL_MAX) { session_end("control queue overflow"); return; }
		p = ctrlq + ctrlq_len;
		ctrlq_len += HDR + len;
	} else {
		inlen[fill] += HDR + len;
	}
	put_hdr(p, type, sid, len);
	if (len) memcpy(p + HDR, pay, len);
}

static void ctrl_drain(void)
{
	size_t off = 0;
	while (off < ctrlq_len) {
		size_t sz = HDR + rd32(ctrlq + off + 4);
		char *p = tx_room(sz);
		if (!p) break;
		memcpy(p, ctrlq + off, sz);
		inlen[fill] += sz;
		off += sz;
	}
	memmove(ctrlq, ctrlq + off, ctrlq_len - off);
	ctrlq_len -= off;
}

/* ---- streams ---- */
static void st_update(struct stream *s)
{
	uint32_t m = 0;
	if (s->connecting) m = EPOLLOUT;
	else if (s->wait_hdr) m = EPOLLIN;
	else if (s->wait_open) m = 0;
	else {
		if (linked && !s->eof_sent && s->credit > 0 && !tx_full && !ctrlq_len) m |= EPOLLIN;
		if (s->qlen > s->qoff) m |= EPOLLOUT;
	}
	if (m != s->ev) {
		struct epoll_event e = { .events = m, .data.u32 = TAG_STREAM + (uint32_t)(s - st) };
		epoll_ctl(epfd, EPOLL_CTL_MOD, s->fd, &e);
		s->ev = m;
	}
}

static void update_all(void)
{
	for (int i = 0; i < MAXS; i++)
		if (st[i].used) st_update(&st[i]);
}

static void st_free(struct stream *s)
{
	if (verbose) logm("stream %04x closed", s->sid);
	if (s->assoc >= 0) assoc_close(s->assoc);   /* tun2socks is gone: drop its UDP flows */
	close(s->fd);
	free(s->q);
	memset(s, 0, sizeof(*s));
	s->fd = -1;
	s->assoc = -1;
}

static void st_reset(struct stream *s, int tell)
{
	if (tell) tx_frame(T_RESET, s->sid, NULL, 0);
	st_free(s);
}

static struct uflow *ufind(uint16_t sid)
{
	for (int i = 0; i < MAXU; i++)
		if (uf[i].used && uf[i].sid == sid) return &uf[i];
	return NULL;
}

static struct stream *st_find(uint16_t sid);
static int sid_free(uint16_t sid) { return !st_find(sid) && !ufind(sid); }

static void ufree(struct uflow *u, int tell)
{
	if (tell && linked) tx_frame(T_RESET, u->sid, NULL, 0);
	if (verbose) logm("udp %04x closed", u->sid);
	if (u->fd >= 0) close(u->fd);
	free(u->pend);
	memset(u, 0, sizeof(*u));
	u->fd = -1;
}

/* a free flow slot; fd stays -1 until the caller decides (relay socket or SOCKS association) */
static struct uflow *uflow_alloc(uint16_t sid)
{
	for (int i = 0; i < MAXU; i++) {
		if (uf[i].used) continue;
		memset(&uf[i], 0, sizeof(uf[i]));
		uf[i].used = 1;
		uf[i].fd = -1;
		uf[i].sid = sid;
		uf[i].assoc = -1;
		uf[i].wait = 1;
		uf[i].last = now_ms();
		return &uf[i];
	}
	return NULL;
}

/* a relay socket for a new flow: 127.0.0.1:<ephemeral>; 0 port on failure */
static struct uflow *uflow_new(uint16_t sid)
{
	struct uflow *u = uflow_alloc(sid);
	if (!u) return NULL;
	int i = (int)(u - uf);
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		if (fd >= 0) close(fd);
		ufree(u, 0);
		return NULL;
	}
	struct epoll_event e = { .events = EPOLLIN };
	e.data.u32 = TAG_UDP + (uint32_t)i;
	if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &e) < 0) { close(fd); ufree(u, 0); return NULL; }
	u->fd = fd;
	return u;
}

static uint16_t uflow_port(struct uflow *u)
{
	struct sockaddr_in a;
	socklen_t l = sizeof(a);
	return getsockname(u->fd, (struct sockaddr *)&a, &l) == 0 ? ntohs(a.sin_port) : 0;
}

/* ---- SOCKS5 UDP ASSOCIATE (tun2socks: the kernel and static programs) ---- */

static void assoc_close(int ai)
{
	struct sockudp *a = &su[ai];
	if (!a->used) return;
	for (int i = 0; i < MAXU; i++)
		if (uf[i].used && uf[i].assoc == ai) ufree(&uf[i], linked);
	epoll_ctl(epfd, EPOLL_CTL_DEL, a->fd, NULL);
	close(a->fd);
	memset(a, 0, sizeof(*a));
	a->fd = -1;
}

static int assoc_new(void)
{
	for (int i = 0; i < MAXA; i++) {
		if (su[i].used) continue;
		int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
			if (fd >= 0) close(fd);
			return -1;
		}
		struct epoll_event e = { .events = EPOLLIN };
		e.data.u32 = TAG_SUDP + (uint32_t)i;
		if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &e) < 0) { close(fd); return -1; }
		memset(&su[i], 0, sizeof(su[i]));
		su[i].used = 1;
		su[i].fd = fd;
		return i;
	}
	return -1;
}

static struct uflow *ufind_dst(int ai, const struct sockaddr *d, socklen_t dl)
{
	for (int i = 0; i < MAXU; i++)
		if (uf[i].used && uf[i].assoc == ai && uf[i].dstlen == dl &&
		    !memcmp(&uf[i].dst, d, (size_t)dl)) return &uf[i];
	return NULL;
}

/* a flow for one destination of an association: no relay socket, replies carry a header */
static struct uflow *uflow_new_socks(int ai, const struct sockaddr *dst, socklen_t dl)
{
	uint16_t sid = 0;
	for (int k = 0; k < 0x7fff && !sid; k++) {
		uint16_t c = next_sid;
		next_sid = next_sid >= 0x7fff ? 1 : next_sid + 1;
		if (sid_free(c)) sid = c;
	}
	if (!sid) return NULL;
	struct uflow *u = uflow_alloc(sid);
	if (!u) return NULL;
	memcpy(&u->dst, dst, (size_t)dl);
	u->dstlen = dl;
	u->assoc = ai;
	unsigned char pay[20];
	int fam = dst->sa_family;
	pay[0] = (unsigned char)(fam == AF_INET ? 4 : 6);
	pay[1] = 0;
	if (fam == AF_INET) {
		const struct sockaddr_in *s4 = (const struct sockaddr_in *)dst;
		memcpy(pay + 2, &s4->sin_port, 2);
		memcpy(pay + 4, &s4->sin_addr, 4);
	} else {
		const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)dst;
		memcpy(pay + 2, &s6->sin6_port, 2);
		memcpy(pay + 4, &s6->sin6_addr, 16);
	}
	tx_frame(T_UDPOPEN, sid, pay, fam == AF_INET ? 8 : 20);
	return u;
}

/* datagrams from tun2socks: a SOCKS5 UDP header (RSV, FRAG, ATYP, addr, port) then the payload */
static void socks_udp_event(int ai)
{
	struct sockudp *a = &su[ai];
	unsigned char b[65536 + 32];
	for (;;) {
		struct sockaddr_storage from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(a->fd, b, 65536 + 32, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
		if (n < 0) return;
		if (!linked || n < 10 || b[0] || b[1] || b[2]) continue;   /* no fragmentation */
		struct sockaddr_storage dst;
		socklen_t dl;
		memset(&dst, 0, sizeof(dst));
		size_t hl;
		if (b[3] == 1) {
			struct sockaddr_in *d4 = (struct sockaddr_in *)&dst;
			d4->sin_family = AF_INET;
			memcpy(&d4->sin_addr, b + 4, 4);
			memcpy(&d4->sin_port, b + 8, 2);
			dl = sizeof(*d4);
			hl = 10;
		} else if (b[3] == 4 && n >= 22) {
			struct sockaddr_in6 *d6 = (struct sockaddr_in6 *)&dst;
			d6->sin6_family = AF_INET6;
			memcpy(&d6->sin6_addr, b + 4, 16);
			memcpy(&d6->sin6_port, b + 20, 2);
			dl = sizeof(*d6);
			hl = 22;
		} else continue;
		if ((size_t)n <= hl || (size_t)n - hl > 65507) continue;
		if (a->peerlen != fl || memcmp(&a->peer, &from, (size_t)fl)) { a->peer = from; a->peerlen = fl; }
		if (!peer_udp) continue;               /* the peer has no UDP relay */
		struct uflow *u = ufind_dst(ai, (struct sockaddr *)&dst, dl);
		if (!u) {
			u = uflow_new_socks(ai, (struct sockaddr *)&dst, dl);
			if (!u) continue;
		}
		u->last = now_ms();
		if (u->wait) {
			if (!u->pend) {
				u->pend = malloc((size_t)n - hl);
				if (u->pend) { memcpy(u->pend, b + hl, (size_t)n - hl); u->pendlen = (size_t)n - hl; }
			}
			continue;
		}
		tx_frame(T_UDP, u->sid, b + hl, (uint32_t)((size_t)n - hl));
	}
}

/* reply to tun2socks: the SOCKS5 UDP header of the flow's destination, then the datagram */
static void socks_udp_send(struct uflow *u, const char *pay, uint32_t len)
{
	struct sockudp *a = &su[u->assoc];
	if (!a->used || !a->peerlen || len > 65507) return;
	unsigned char b[10 + 65507];
	size_t hl;
	if (u->dst.ss_family == AF_INET) {
		const struct sockaddr_in *d4 = (const struct sockaddr_in *)&u->dst;
		b[0] = 0; b[1] = 0; b[2] = 0; b[3] = 1;
		memcpy(b + 4, &d4->sin_addr, 4);
		memcpy(b + 8, &d4->sin_port, 2);
		hl = 10;
	} else {
		const struct sockaddr_in6 *d6 = (const struct sockaddr_in6 *)&u->dst;
		b[0] = 0; b[1] = 0; b[2] = 0; b[3] = 4;
		memcpy(b + 4, &d6->sin6_addr, 16);
		memcpy(b + 20, &d6->sin6_port, 2);
		hl = 22;
	}
	memcpy(b + hl, pay, len);
	if (sendto(a->fd, b, hl + len, MSG_DONTWAIT, (struct sockaddr *)&a->peer, a->peerlen) < 0) {}
}

/* datagrams from the app -> T_UDP; dropped (as UDP may be) when the queue is busy */
static void udp_event(struct uflow *u)
{
	unsigned char b[65536];
	for (;;) {
		struct sockaddr_storage from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(u->fd, b, sizeof(b), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
		if (n < 0) return;
		if (!linked || u->wait) continue;
		u->app = from;
		u->applen = fl;
		u->last = now_ms();
		if (ctrlq_len + HDR + (size_t)n > CTRL_MAX / 2) continue;
		tx_frame(T_UDP, u->sid, b, (uint32_t)n);
	}
}

static struct stream *st_find(uint16_t sid)
{
	for (int i = 0; i < MAXS; i++)
		if (st[i].used && st[i].sid == sid) return &st[i];
	return NULL;
}

static struct stream *st_new(int fd, uint16_t sid)
{
	for (int i = 0; i < MAXS; i++) {
		struct stream *s = &st[i];
		if (s->used) continue;
		memset(s, 0, sizeof(*s));
		s->used = 1;
		s->fd = fd;
		s->sid = sid;
		s->assoc = -1;
		s->credit = peer_window;
		int one = 1, sz = 1 << 20;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
		struct epoll_event e = { .events = 0, .data.u32 = TAG_STREAM + (uint32_t)i };
		epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &e);
		return s;
	}
	return NULL;
}

static void st_maybe_done(struct stream *s)
{
	if (s->peer_closed && s->qlen == s->qoff && !s->wr_shut && !s->connecting) {
		shutdown(s->fd, SHUT_WR);
		s->wr_shut = 1;
	}
	if (s->eof_sent && s->wr_shut) st_free(s);
}

static void st_credit(struct stream *s)
{
	if (s->ack >= CREDIT_STEP || (s->ack && s->qlen == s->qoff)) {
		uint32_t a = s->ack;
		tx_frame(T_CREDIT, s->sid, &a, 4);
		s->ack = 0;
	}
}

/* socket -> DATA frames */
static void st_read(struct stream *s)
{
	if (ctrlq_len || s->credit == 0) return;
	char *p = tx_room(HDR + 1);
	if (!p) return;
	size_t n = BUFSZ - PADRES - inlen[fill] - HDR;
	if (n > s->credit) n = s->credit;
	ssize_t r = read(s->fd, p + HDR, n);
	if (r > 0) {
		put_hdr(p, T_DATA, s->sid, (uint32_t)r);
		inlen[fill] += HDR + (size_t)r;
		s->credit -= (uint32_t)r;
		t_in_bytes += (uint64_t)r;
	} else if (r == 0) {
		if (s->assoc >= 0) { st_free(s); return; }   /* control socket of a UDP association */
		tx_frame(T_CLOSE, s->sid, NULL, 0);
		s->eof_sent = 1;
		st_maybe_done(s);
	} else if (errno != EAGAIN && errno != EINTR) {
		st_reset(s, 1);
	}
}

/* queued DATA -> socket */
static void st_write(struct stream *s)
{
	while (s->qlen > s->qoff) {
		ssize_t w = write(s->fd, s->q + s->qoff, s->qlen - s->qoff);
		if (w < 0) {
			if (errno == EAGAIN || errno == EINTR) break;
			st_reset(s, 1);
			return;
		}
		s->qoff += (size_t)w;
		s->ack += (uint32_t)w;
	}
	if (s->qoff == s->qlen) s->qoff = s->qlen = 0;
	st_credit(s);
	st_maybe_done(s);
}

/* SOCKS5 without authentication, CONNECT to an IPv4/IPv6 address (tun2socks sends
 * addresses; names are resolved by the client through 127.0.0.1:53). The reply waits
 * for the phone's T_OPENED like a libxtun version 1 request. */
static void socks_read(struct stream *s, uint32_t ev)
{
	if (ev & (EPOLLERR | EPOLLHUP)) { st_free(s); return; }
	ssize_t r = read(s->fd, s->hdr + s->hdr_len, sizeof(s->hdr) - s->hdr_len);
	if (r <= 0) { if (r == 0 || (errno != EAGAIN && errno != EINTR)) st_free(s); return; }
	s->hdr_len += (size_t)r;
	if (s->socks == 1) {
		if (s->hdr_len < 2) return;
		size_t need = 2 + s->hdr[1];
		if (s->hdr[0] != 5 || need > sizeof(s->hdr)) { st_free(s); return; }
		if (s->hdr_len < need) return;
		int noauth = 0;
		for (size_t i = 2; i < need; i++) if (s->hdr[i] == 0) noauth = 1;
		unsigned char ans[2] = { 5, (unsigned char)(noauth ? 0 : 0xff) };
		if (write(s->fd, ans, 2) != 2 || !noauth) { st_free(s); return; }
		memmove(s->hdr, s->hdr + need, s->hdr_len - need);
		s->hdr_len -= need;
		s->socks = 2;
	}
	if (s->hdr_len < 4) return;
	int atyp = s->hdr[3], alen = atyp == 1 ? 4 : atyp == 4 ? 16 : -1;
	unsigned char code = 0;
	if (s->hdr[0] != 5) { st_free(s); return; }
	if (s->hdr[1] == 3) {                   /* UDP ASSOCIATE: one relay socket for tun2socks */
		if (alen < 0) code = 8;
		else if (s->hdr_len < (size_t)(4 + alen + 2)) return;
		int ai = code ? -1 : assoc_new();
		if (ai < 0) code = 1;
		unsigned char ans[10] = { 5, code, 0, 1, 127, 0, 0, 1, 0, 0 };
		if (!code) {
			struct sockaddr_in a;
			socklen_t l = sizeof(a);
			if (getsockname(su[ai].fd, (struct sockaddr *)&a, &l) == 0) {
				ans[8] = (unsigned char)(a.sin_port >> 8);
				ans[9] = (unsigned char)(a.sin_port & 0xff);
			}
			if (write(s->fd, ans, 10) != 10) { assoc_close(ai); st_free(s); return; }
			s->assoc = ai;
			s->socks = 0;
			s->wait_hdr = 0;
			if (verbose) logm("stream %04x: socks udp associate, relay port %u", s->sid,
					  (unsigned)(ans[8] << 8 | ans[9]));
			st_update(s);
			return;
		}
		if (write(s->fd, ans, 10) < 0) {}
		st_free(s);
		return;
	}
	if (s->hdr[1] != 1) code = 7;            /* only CONNECT and UDP ASSOCIATE */
	else if (alen < 0) code = 8;             /* no domain names */
	if (!code && s->hdr_len < (size_t)(4 + alen + 2)) return;
	if (code) {
		unsigned char ans[10] = { 5, code, 0, 1 };
		if (write(s->fd, ans, 10) < 0) {}
		st_free(s);
		return;
	}
	unsigned char pay[20];
	pay[0] = (unsigned char)(atyp == 1 ? 4 : 6); pay[1] = 0;
	memcpy(pay + 2, s->hdr + 4 + alen, 2);          /* port, network order */
	memcpy(pay + 4, s->hdr + 4, (size_t)alen);
	s->wait_hdr = 0;
	s->wait_open = 1;
	tx_frame(T_CONNECT, s->sid, pay, atyp == 1 ? 8 : 20);
	if (verbose) {
		char a[64] = "?";
		inet_ntop(atyp == 1 ? AF_INET : AF_INET6, s->hdr + 4, a, sizeof(a));
		logm("stream %04x: socks %s port %u", s->sid, a, (unsigned)(pay[2] << 8 | pay[3]));
	}
	st_update(s);
}

static void st_event(struct stream *s, uint32_t ev)
{
	if (s->connecting) {
		int err = 0;
		socklen_t l = sizeof(err);
		getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &l);
		if (err || (ev & EPOLLERR)) {
			if (verbose) logm("stream %04x: connect :%d: %s", s->sid, s->port, strerror(err));
			st_reset(s, 1);
			return;
		}
		s->connecting = 0;
		st_write(s);
		if (s->used) st_update(s);
		return;
	}
	if (s->wait_hdr && s->socks) { socks_read(s, ev); return; }
	if (s->wait_hdr) {
		if (ev & (EPOLLERR | EPOLLHUP)) { st_free(s); return; }
		ssize_t r = read(s->fd, s->hdr + s->hdr_len, REDIR_HDR - s->hdr_len);
		if (r <= 0) { if (r == 0 || (errno != EAGAIN && errno != EINTR)) st_free(s); return; }
		s->hdr_len += (size_t)r;
		if (s->hdr_len < REDIR_HDR) return;
		int fam = s->hdr[1];
		if (s->hdr[0] < 1 || s->hdr[0] > 3 || (fam != 4 && fam != 6)) { st_free(s); return; }
		if (s->hdr[0] == 3) {
			/* UDP flow: answer later (T_OPENED) with status + relay port */
			struct uflow *u = peer_udp ? uflow_new(s->sid) : NULL;
			if (!u) {
				unsigned char no = 255;
				if (write(s->fd, &no, 1) < 0) {}
				st_free(s);
				return;
			}
			unsigned char pay[20];
			pay[0] = (unsigned char)fam; pay[1] = 0;
			memcpy(pay + 2, s->hdr + 2, 2);
			memcpy(pay + 4, s->hdr + 4, fam == 4 ? 4 : 16);
			s->is_udp = 1;
			s->wait_hdr = 0;
			s->wait_open = 1;
			tx_frame(T_UDPOPEN, s->sid, pay, fam == 4 ? 8 : 20);
			st_update(s);
			return;
		}
		/* version 2 = the app's socket is non-blocking: answer "accepted" now and let the
		 * app's own timeout run; a failed connect then shows up as a reset connection */
		s->async = s->hdr[0] == 2;
		if (s->async) {
			unsigned char ok = 0;
			if (write(s->fd, &ok, 1) != 1) { st_free(s); return; }
		}
		unsigned char pay[20];
		pay[0] = (unsigned char)fam; pay[1] = 0;
		memcpy(pay + 2, s->hdr + 2, 2);            /* port, network order */
		memcpy(pay + 4, s->hdr + 4, fam == 4 ? 4 : 16);
		s->wait_hdr = 0;
		s->wait_open = 1;
		tx_frame(T_CONNECT, s->sid, pay, fam == 4 ? 8 : 20);
		if (verbose) {
			char a[64] = "?";
			inet_ntop(fam == 4 ? AF_INET : AF_INET6, s->hdr + 4, a, sizeof(a));
			logm("stream %04x: internet %s port %u", s->sid, a, (unsigned)(s->hdr[2] << 8 | s->hdr[3]));
		}
		st_update(s);
		return;
	}
	if (s->wait_open) {
		if (ev & (EPOLLERR | EPOLLHUP)) st_reset(s, 1);
		return;
	}
	if (ev & EPOLLERR) { st_reset(s, 1); return; }
	if (ev & EPOLLIN) st_read(s);
	if (s->used && (ev & EPOLLOUT)) st_write(s);
	if (s->used && (ev & EPOLLHUP)) {
		/* both directions closed: only clean if nothing is left */
		if (s->eof_sent && s->qlen == s->qoff) st_free(s);
		else st_reset(s, 1);
	}
	if (s->used) st_update(s);
}

/* ---- frames from the host ---- */
static void frame_data(struct stream *s, const char *pay, uint32_t len)
{
	if (s->eof_sent && s->wr_shut) return;
	if (s->qlen == s->qoff && !s->connecting) {
		ssize_t w = write(s->fd, pay, len);
		if (w < 0) {
			if (errno != EAGAIN && errno != EINTR) { st_reset(s, 1); return; }
			w = 0;
		}
		s->ack += (uint32_t)w;
		pay += w;
		len -= (uint32_t)w;
	}
	if (len) {
		if (!s->q && !(s->q = malloc(WINDOW))) { st_reset(s, 1); return; }
		if (s->qoff) {
			memmove(s->q, s->q + s->qoff, s->qlen - s->qoff);
			s->qlen -= s->qoff;
			s->qoff = 0;
		}
		if (s->qlen + len > WINDOW) {
			logm("stream %04x: peer overran the window", s->sid);
			st_reset(s, 1);
			return;
		}
		memcpy(s->q + s->qlen, pay, len);
		s->qlen += len;
	}
	st_credit(s);
	st_update(s);
}

static void frame_open(uint16_t sid, int port)
{
	int ok = 0;
	for (int i = 0; i < nallow; i++) if (allow[i] == port) ok = 1;
	if (!(sid & 0x8000) || !ok || st_find(sid)) { tx_frame(T_RESET, sid, NULL, 0); return; }
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
				 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct stream *s = fd < 0 ? NULL : st_new(fd, sid);
	if (!s) { if (fd >= 0) close(fd); tx_frame(T_RESET, sid, NULL, 0); return; }
	s->port = port;
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		if (errno != EINPROGRESS) { st_reset(s, 1); return; }
		s->connecting = 1;
	}
	if (verbose) logm("stream %04x: host opened :%d", sid, port);
	st_update(s);
}

static void session_reset_streams(void)
{
	for (int i = 0; i < MAXS; i++)
		if (st[i].used) st_free(&st[i]);
	ctrlq_len = 0;
	if (fill >= 0) inlen[fill] = 0;
	carry_len = 0;
}

static void session_end(const char *why)
{
	if (!linked) return;
	logm("app session ended: %s", why);
	linked = 0;
	peer_dns = 0;
	unlink(DNS_FLAG);
	peer_udp = 0;
	unlink(UDP_FLAG);
	peer_inet = 0;
	unlink(INET_FLAG);
	unlink(LAN_FILE);
	resolv_mark(0);
	for (int i = 0; i < MAXA; i++) if (su[i].used) assoc_close(i);
	for (int i = 0; i < MAXU; i++) if (uf[i].used) ufree(&uf[i], 0);
	session_reset_streams();
	unlink(APP_FLAG);
	update_all();
}

static void handle_frame(const char *f)
{
	int type = (unsigned char)f[0];
	uint16_t sid = rd16(f + 2);
	uint32_t len = rd32(f + 4);
	const char *pay = f + HDR;
	last_rx = now_ms();
	if (type == T_HELLO) {
		if (len < 8 || rd32(pay) != PROTO_VERSION) {
			logm("hello: unsupported version %u", len >= 4 ? rd32(pay) : 0);
			return;
		}
		if (linked) session_end("new hello");
		session_reset_streams();
		peer_window = rd32(pay + 4);
		if (peer_window < 4096) peer_window = 4096;
		uint32_t h[2] = { PROTO_VERSION, WINDOW };
		linked = 1;
		tx_frame(T_HELLO, 0, h, sizeof(h));
		int fd = open(APP_FLAG, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (fd >= 0) close(fd);
		peer_dns = len >= 12 && (rd32(pay + 8) & HELLO_DNS) && dfd >= 0;
		memset(dpend, 0, sizeof(dpend));
		if (peer_dns && (fd = open(DNS_FLAG, O_CREAT | O_WRONLY | O_TRUNC, 0644)) >= 0) close(fd);
		for (int i = 0; i < MAXU; i++) if (uf[i].used) ufree(&uf[i], 0);
		peer_udp = len >= 12 && (rd32(pay + 8) & HELLO_UDP) && rfd >= 0;
		if (peer_udp && (fd = open(UDP_FLAG, O_CREAT | O_WRONLY | O_TRUNC, 0644)) >= 0) close(fd);
		/* the whole-system route (kernel and static programs) only when the peer can carry
		 * internet: an old app or a test host without CONNECT/DNS/UDP must not black-hole
		 * the USB network, so xbulk-tun.sh follows this file instead of the setting alone */
		uint32_t bits = len >= 12 ? rd32(pay + 8) : 0;
		peer_inet = (bits & HELLO_INET) || (peer_dns && peer_udp);
		unlink(INET_FLAG);
		if (peer_inet && (fd = open(INET_FLAG, O_CREAT | O_WRONLY | O_TRUNC, 0644)) >= 0) close(fd);
		resolv_mark(peer_dns);
		unlink(LAN_FILE);
		if (len >= 20 && rd32(pay + 12) && rd32(pay + 16) >= 16 && rd32(pay + 16) <= 30) {
			char a[32], line[48];
			uint32_t ip = rd32(pay + 12);
			if (inet_ntop(AF_INET, &ip, a, sizeof(a)) &&
			    (fd = open(LAN_FILE, O_CREAT | O_WRONLY | O_TRUNC, 0644)) >= 0) {
				int n = snprintf(line, sizeof(line), "%s/%u\n", a, rd32(pay + 16));
				if (write(fd, line, (size_t)n) < 0) {}
				close(fd);
			}
		}
		logm("app session up, peer window %u KB%s%s", peer_window / 1024, peer_dns ? ", DNS via the phone" : "",
		     peer_udp ? ", UDP via the phone" : "");
		return;
	}
	if (!linked) return;
	struct stream *s = st_find(sid);
	switch (type) {
	case T_OPEN:
		frame_open(sid, len >= 2 ? rd16(pay) : 0);
		break;
	case T_DATA:
		t_out_bytes += len;
		if (s) frame_data(s, pay, len);
		else tx_frame(T_RESET, sid, NULL, 0);
		break;
	case T_DNSA: {
		int k = sid % DNS_PEND;
		if (dpend[k].used && dpend[k].tag == sid) {
			dpend[k].used = 0;
			if (len && sendto(dfd, pay, len, MSG_DONTWAIT, (struct sockaddr *)&dpend[k].from, dpend[k].fromlen) < 0) {}
		}
		break;
	}
	case T_OPENED: {
		struct uflow *uu = ufind(sid);
		if (uu && uu->assoc >= 0 && uu->wait) {     /* UDP flow of a SOCKS5 association */
			int32_t err = len >= 4 ? (int32_t)rd32(pay) : 111;
			if (err) { ufree(uu, 0); break; }
			uu->wait = 0;
			uu->last = now_ms();
			if (uu->pend) {
				tx_frame(T_UDP, uu->sid, uu->pend, (uint32_t)uu->pendlen);
				free(uu->pend);
				uu->pend = NULL;
				uu->pendlen = 0;
			}
			break;
		}
		if (s && s->wait_open && s->is_udp) {
			int32_t err = len >= 4 ? (int32_t)rd32(pay) : 111;
			struct uflow *u = ufind(sid);
			uint16_t port = u ? uflow_port(u) : 0;
			unsigned char ans[3] = { (unsigned char)(err == 0 && port ? 0 : (err > 0 && err < 255 ? err : 111)),
						 (unsigned char)(port >> 8), (unsigned char)port };
			if (write(s->fd, ans, 3) != 3 || ans[0]) { if (u) ufree(u, ans[0] == 0 || err == 0); }
			else u->wait = 0;
			st_free(s);   /* the request socket; the flow keeps the sid */
		} else if (s && s->wait_open && s->async) {
			int32_t err = len >= 4 ? (int32_t)rd32(pay) : 111;
			if (err != 0) {
				struct linger lg = { 1, 0 };   /* RST: the app sees ECONNRESET */
				setsockopt(s->fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
				st_free(s);
				break;
			}
			s->wait_open = 0;
			st_update(s);
		} else if (s && s->wait_open && s->socks) {
			int32_t err = len >= 4 ? (int32_t)rd32(pay) : 111;
			unsigned char ans[10] = { 5, (unsigned char)(err == 0 ? 0 : err == ECONNREFUSED ? 5 :
						 err == ENETUNREACH ? 3 : err == ETIMEDOUT ? 4 : err == EHOSTUNREACH ? 4 : 1), 0, 1 };
			if (write(s->fd, ans, 10) != 10 || err != 0) {
				if (err == 0) st_reset(s, 1);
				else st_free(s);
				break;
			}
			s->wait_open = 0;
			s->socks = 0;
			st_update(s);
		} else if (s && s->wait_open) {
			int32_t err = len >= 4 ? (int32_t)rd32(pay) : 111;
			unsigned char st = err == 0 ? 0 : (unsigned char)(err > 0 && err < 255 ? err : 111);
			if (write(s->fd, &st, 1) != 1 || err != 0) {
				if (err == 0) st_reset(s, 1);
				else st_free(s);       /* the phone has nothing for this sid */
				break;
			}
			s->wait_open = 0;
			st_update(s);
		}
		break;
	}
	case T_CLOSE:
		if (s) { s->peer_closed = 1; st_maybe_done(s); if (s->used) st_update(s); }
		break;
	case T_CREDIT:
		if (s && len >= 4) { s->credit += rd32(pay); st_update(s); }
		break;
	case T_RESET:
		if (s) st_reset(s, 0);
		else { struct uflow *u = ufind(sid); if (u) ufree(u, 0); }
		break;
	case T_UDP: {
		struct uflow *u = ufind(sid);
		if (!u) { tx_frame(T_RESET, sid, NULL, 0); break; }
		u->last = now_ms();
		if (u->assoc >= 0) socks_udp_send(u, pay, len);
		else if (u->applen && sendto(u->fd, pay, len, MSG_DONTWAIT, (struct sockaddr *)&u->app, u->applen) < 0) {}
		break;
	}
	default:  /* PAD, PING, unknown */
		break;
	}
}

static int rx_error;

static void rx_bytes(const char *p, size_t n)
{
	while (n && !rx_error) {
		if (carry_len) {
			size_t take;
			if (carry_len < HDR) {
				take = HDR - carry_len < n ? HDR - carry_len : n;
				memcpy(carry + carry_len, p, take);
				carry_len += take; p += take; n -= take;
				if (carry_len < HDR) return;
			}
			uint32_t len = rd32(carry + 4);
			if (len > MAXPAY) { rx_error = 1; return; }
			size_t total = HDR + len;
			take = total - carry_len < n ? total - carry_len : n;
			memcpy(carry + carry_len, p, take);
			carry_len += take; p += take; n -= take;
			if (carry_len == total) { carry_len = 0; handle_frame(carry); }
			continue;
		}
		if (n < HDR) { memcpy(carry, p, n); carry_len = n; return; }
		uint32_t len = rd32(p + 4);
		if (len > MAXPAY) { rx_error = 1; return; }
		if (n < HDR + len) { memcpy(carry, p, n); carry_len = n; return; }
		handle_frame(p);
		p += HDR + len;
		n -= HDR + len;
	}
}

/* ---- OUT (host -> glasses) ---- */
static void rx_submit(int i)
{
	struct iocb *p = &icb_out[i];
	memset(p, 0, sizeof(*p));
	p->aio_fildes = (uint32_t)t_out;
	p->aio_lio_opcode = IOCB_CMD_PREAD;
	p->aio_buf = (uint64_t)(uintptr_t)outb[i];
	p->aio_nbytes = BUFSZ;
	p->aio_data = (unsigned)i;
	p->aio_flags = IOCB_FLAG_RESFD;
	p->aio_resfd = (uint32_t)evfd;
	if (io_submit_(actx, 1, &p) == 1) outbusy[i] = 1;
	else logm("out submit: %s", strerror(errno));
}

static void aio_events(void)
{
	uint64_t cnt;
	if (read(evfd, &cnt, sizeof(cnt)) < 0) return;
	struct io_event evs[2 * MAXREQ];
	struct timespec zero = { 0, 0 };
	long n;
	while ((n = io_getevents_(actx, 0, 2 * MAXREQ, evs, &zero)) > 0) {
		for (long k = 0; k < n; k++) {
			unsigned d = (unsigned)evs[k].data;
			long res = (long)evs[k].res;
			int i = (int)(d & 0xff);
			if (d & 0x100) {             /* IN done */
				inbusy[i] = 0;
				inlen[i] = 0;
				if (tx_full || ctrlq_len) {
					tx_full = 0;
					ctrl_drain();
					update_all();
				}
				continue;
			}
			outbusy[i] = 0;             /* OUT done */
			if (res > 0) {
				rx_bytes(outb[i], (size_t)res);
				if (rx_error) {
					rx_error = 0;
					session_end("bad frame");
				}
			}
			if (usb_on && res >= 0) rx_submit(i);
		}
	}
}

/* ---- ep0 ---- */
static void ep0_events(void)
{
	struct usb_functionfs_event ev[4];
	ssize_t n = read(t_ep0, ev, sizeof(ev));
	for (int i = 0; n > 0 && i < n / (ssize_t)sizeof(ev[0]); i++) {
		switch (ev[i].type) {
		case FUNCTIONFS_ENABLE:
			logm("usb enabled");
			usb_on = 1;
			for (int j = 0; j < NREQ; j++) if (!outbusy[j]) rx_submit(j);
			break;
		case FUNCTIONFS_DISABLE:
		case FUNCTIONFS_UNBIND:
			logm(ev[i].type == FUNCTIONFS_DISABLE ? "usb disabled" : "usb unbind");
			usb_on = 0;
			session_end("usb link down");
			break;
		case FUNCTIONFS_SETUP:
			if (ev[i].u.setup.bRequestType & USB_DIR_IN) { if (write(t_ep0, NULL, 0) < 0) {} }
			else { if (read(t_ep0, NULL, 0) < 0) {} }
			break;
		default:
			break;
		}
	}
}

static void do_accept(void)
{
	int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (fd < 0) return;
	if (!linked) { close(fd); return; }
	uint16_t sid = 0;
	for (int k = 0; k < 0x7fff && !sid; k++) {
		uint16_t c = next_sid;
		next_sid = next_sid >= 0x7fff ? 1 : next_sid + 1;
		if (sid_free(c)) sid = c;
	}
	struct stream *s = sid ? st_new(fd, sid) : NULL;
	if (!s) { close(fd); return; }
	uint16_t port = (uint16_t)remote_port;
	tx_frame(T_OPEN, sid, &port, 2);
	if (verbose) logm("stream %04x: local client -> host :%d", sid, remote_port);
	st_update(s);
}

/* libxtun (LD_PRELOAD in apps) hands over internet connections here; the first byte we
 * write back is the result: 0 connected, errno from the phone, 255 = no tunnel (go direct). */
static void do_accept_redir(int socks)
{
	int fd = accept4(socks ? sfd : rfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (fd < 0) return;
	if (!linked && socks) { close(fd); return; }
	if (!linked) {
		unsigned char no = 255;
		if (write(fd, &no, 1) < 0) {}
		close(fd);
		return;
	}
	uint16_t sid = 0;
	for (int k = 0; k < 0x7fff && !sid; k++) {
		uint16_t c = next_sid;
		next_sid = next_sid >= 0x7fff ? 1 : next_sid + 1;
		if (sid_free(c)) sid = c;
	}
	struct stream *s = sid ? st_new(fd, sid) : NULL;
	if (!s) {
		unsigned char no = 255;
		if (write(fd, &no, 1) < 0) {}
		close(fd);
		return;
	}
	s->wait_hdr = 1;
	s->socks = socks;
	st_update(s);
}

/* our line first in /etc/resolv.conf (on) or gone (off); the network's own lines stay.
 * glibc calls connect() inside the resolver, out of libxtun's reach, so DNS needs this. */
static void resolv_mark(int on)
{
	/* With a DNS-capable session our line goes first. Without one, the USB network's own
	 * nameservers stay, but the resolver is told to give up after a second: a dead DHCP
	 * server (the phone's tether DNS with tethering off) otherwise stalls every lookup
	 * for its full timeout - 30 s with busybox's resolver. */
	char old[8192], neu[8192 + 128];
	int fd = open(RESOLV, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? read(fd, old, sizeof(old) - 1) : 0;
	if (fd >= 0) close(fd);
	if (n < 0) n = 0;
	old[n] = 0;
	size_t len = 0;
	if (on) { memcpy(neu, RESOLV_LINE, sizeof(RESOLV_LINE) - 1); len = sizeof(RESOLV_LINE) - 1; }
	for (char *line = old; *line;) {
		char *end = strchr(line, '\n');
		size_t l = end ? (size_t)(end - line + 1) : strlen(line);
		if (!memmem(line, l, "# xbulk", 7)) { memcpy(neu + len, line, l); len += l; }
		line += l;
	}
	if (!on) { memcpy(neu + len, RESOLV_FAST, sizeof(RESOLV_FAST) - 1); len += sizeof(RESOLV_FAST) - 1; }
	if (len == (size_t)n && !memcmp(neu, old, len)) return;
	fd = open(RESOLV ".xbulk", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	int ok = write(fd, neu, len) == (ssize_t)len;
	close(fd);
	if (!ok || rename(RESOLV ".xbulk", RESOLV) != 0) unlink(RESOLV ".xbulk");
}

/* a resolver on the glasses asked: pass it to the phone; without a phone that can answer,
 * REFUSED at once so the resolver moves on to the network's nameserver without waiting */
static void do_dns(void)
{
	unsigned char q[4096];
	for (;;) {
		struct sockaddr_storage from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(dfd, q, sizeof(q), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
		if (n < 0) return;
		if (n < 12) continue;
		if (!linked || !peer_dns) {
			q[2] |= 0x80;                          /* QR: a response */
			q[3] = (unsigned char)((q[3] & 0xf0) | 5);   /* RCODE 5: REFUSED */
			if (sendto(dfd, q, (size_t)n, MSG_DONTWAIT, (struct sockaddr *)&from, fl) < 0) {}
			continue;
		}
		dns_tag = dns_tag == 0xffff ? 1 : dns_tag + 1;
		int k = dns_tag % DNS_PEND;
		dpend[k].tag = dns_tag;
		dpend[k].used = 1;
		dpend[k].from = from;
		dpend[k].fromlen = fl;
		tx_frame(T_DNSQ, dns_tag, q, (uint32_t)n);
		update_all();
	}
}

static void on_term(int sig) { (void)sig; unlink(APP_FLAG); unlink(DNS_FLAG); unlink(UDP_FLAG); unlink(LAN_FILE); resolv_mark(0); _exit(0); }

static int tunnel_run(int ep0, int ep1, int ep2)
{
	t_ep0 = ep0; t_out = ep1; t_in = ep2;
	for (int i = 0; i < MAXS; i++) st[i].fd = -1;
	for (int i = 0; i < NREQ; i++)
		if (posix_memalign((void **)&inb[i], 4096, BUFSZ) || posix_memalign((void **)&outb[i], 4096, BUFSZ)) return 1;
	carry = malloc(HDR + MAXPAY);
	if (!carry || io_setup_(2 * (unsigned)NREQ, &actx) < 0) { logm("io_setup: %s", strerror(errno)); return 1; }
	unlink(APP_FLAG);
	unlink(DNS_FLAG);
	unlink(UDP_FLAG);
	for (int i = 0; i < MAXU; i++) uf[i].fd = -1;
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	fcntl(ep0, F_SETFL, fcntl(ep0, F_GETFL) | O_NONBLOCK);

	epfd = epoll_create1(EPOLL_CLOEXEC);
	evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	int one = 1;
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)listen_port),
				 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (bind(lfd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(lfd, 16) < 0) {
		logm("listen 127.0.0.1:%d: %s", listen_port, strerror(errno));
		return 1;
	}
	if (socks_port) {
		sfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		struct sockaddr_in r = { .sin_family = AF_INET, .sin_port = htons((uint16_t)socks_port),
					 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		if (bind(sfd, (struct sockaddr *)&r, sizeof(r)) < 0 || listen(sfd, 64) < 0) {
			logm("listen 127.0.0.1:%d: %s (SOCKS5 off)", socks_port, strerror(errno));
			close(sfd);
			sfd = -1;
		}
	}
	if (redir_port) {
		rfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		setsockopt(rfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		struct sockaddr_in r = { .sin_family = AF_INET, .sin_port = htons((uint16_t)redir_port),
					 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		if (bind(rfd, (struct sockaddr *)&r, sizeof(r)) < 0 || listen(rfd, 64) < 0) {
			logm("listen 127.0.0.1:%d: %s (internet redirect off)", redir_port, strerror(errno));
			close(rfd);
			rfd = -1;
		}
	}
	if (redir_port) {
		dfd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		struct sockaddr_in d = { .sin_family = AF_INET, .sin_port = htons(DNS_PORT),
					 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		if (dfd >= 0 && bind(dfd, (struct sockaddr *)&d, sizeof(d)) < 0) {
			logm("bind udp 127.0.0.1:%d: %s (DNS via the phone off)", DNS_PORT, strerror(errno));
			close(dfd);
			dfd = -1;
		}
		resolv_mark(0);
	}
	struct epoll_event e = { .events = EPOLLIN };
	e.data.u32 = TAG_EVFD;   epoll_ctl(epfd, EPOLL_CTL_ADD, evfd, &e);
	e.data.u32 = TAG_EP0;    epoll_ctl(epfd, EPOLL_CTL_ADD, ep0, &e);
	e.data.u32 = TAG_LISTEN; epoll_ctl(epfd, EPOLL_CTL_ADD, lfd, &e);
	if (rfd >= 0) { e.data.u32 = TAG_REDIR; epoll_ctl(epfd, EPOLL_CTL_ADD, rfd, &e); }
	if (dfd >= 0) { e.data.u32 = TAG_DNS; epoll_ctl(epfd, EPOLL_CTL_ADD, dfd, &e); }
	if (sfd >= 0) { e.data.u32 = TAG_SOCKS; epoll_ctl(epfd, EPOLL_CTL_ADD, sfd, &e); }
	logm("tunnel: 127.0.0.1:%d -> host :%d, host may open :%d%s", listen_port, remote_port, allow[0],
	     nallow > 1 ? " (+more)" : "");

	int64_t stat_at = now_ms() + 1000;
	uint64_t po = 0, pi = 0;
	for (;;) {
		struct epoll_event evs[32];
		int n = epoll_wait(epfd, evs, 32, 250);
		for (int k = 0; k < n; k++) {
			uint32_t tag = evs[k].data.u32;
			if (tag == TAG_EVFD) aio_events();
			else if (tag == TAG_EP0) ep0_events();
			else if (tag == TAG_LISTEN) do_accept();
			else if (tag == TAG_REDIR) do_accept_redir(0);
			else if (tag == TAG_SOCKS) do_accept_redir(1);
			else if (tag == TAG_DNS) do_dns();
			else if (tag >= TAG_SUDP && tag < TAG_SUDP + MAXA && su[tag - TAG_SUDP].used)
				socks_udp_event((int)(tag - TAG_SUDP));
			else if (tag >= TAG_UDP && tag < TAG_UDP + MAXU && uf[tag - TAG_UDP].used)
				udp_event(&uf[tag - TAG_UDP]);
			else if (tag >= TAG_STREAM && tag < TAG_STREAM + MAXS && st[tag - TAG_STREAM].used)
				st_event(&st[tag - TAG_STREAM], evs[k].events);
		}
		int64_t t = now_ms();
		if (linked) {
			if (t - last_rx > 3000) session_end("no frames for 3 s");
			else if (t - last_tx >= 1000 && fill < 0 && !ctrlq_len) tx_frame(T_PING, 0, NULL, 0);
		}
		tx_submit();
		if (t >= stat_at) {
			stat_at = t + 1000;
			for (int i = 0; i < MAXU; i++)
				if (uf[i].used && t - uf[i].last > UDP_IDLE_MS) ufree(&uf[i], 1);
			/* DHCP of the phone's tethering, iptv.sh etc. rewrite resolv.conf: put our
			 * line back in front within a second (a read; writes only on a change) */
			resolv_mark(linked && peer_dns);
			if (verbose && (t_out_bytes != po || t_in_bytes != pi))
				logm("data: to glasses %.1f MB/s, to host %.1f MB/s",
				     (t_out_bytes - po) / 1048576.0, (t_in_bytes - pi) / 1048576.0);
			po = t_out_bytes; pi = t_in_bytes;
		}
	}
}
