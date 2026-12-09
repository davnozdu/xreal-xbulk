/*
 * libxtun.so - LD_PRELOAD for apps on the glasses: their TCP connections to the
 * internet go through the USB tunnel (xbulkd -> phone) instead of the USB network.
 *
 * Only connect() on TCP sockets to non-local addresses is touched. The library asks
 * xbulkd (127.0.0.1:1081) to open the connection on the phone and waits for the
 * answer; on success the app's descriptor is replaced (dup3) by the local stream
 * socket, so the app reads and writes as usual. When the tunnel is not there (no
 * xbulkd, no phone session) the original connect() runs unchanged: the old path.
 * DNS: a UDP socket connected to port 53 (how glibc's resolver sends its queries) is
 * connected to xbulkd's 127.0.0.1:53 instead (glibc's own resolver is reached through /etc/resolv.conf, see tunnel.c), and the phone answers with its own
 * resolver; only while /tmp/xbulk.dns exists (linked, the phone side can resolve).
 * Other UDP (sockets that connect() or sendto() an internet address) goes as a flow:
 * xbulkd gives a relay port 127.0.0.1:<p>, the datagrams go there instead, and the
 * phone sends them from its own socket; recvfrom/recvmsg show the real address again.
 * Only while /tmp/xbulk.udp exists (linked, the phone side relays UDP).
 *
 * Loaded into every process through /etc/ld.so.preload while "Internet via Tunnel" is
 * on (a bind mount from /tmp: a reboot drops it), so nothing here may be slow or
 * fragile when there is no tunnel: one access() and the original connect().
 *
 * Build: gcc -O2 -shared -fPIC -nostartfiles -o libxtun.so libxtun.c
 * Uses raw syscalls for connect/fcntl so it links against the oldest glibc symbols.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#define REDIR_PORT 1081
#define DNS_PORT 53
#define APP_FLAG "/tmp/xbulk.app"
#define DNS_FLAG "/tmp/xbulk.dns"
#define UDP_FLAG "/tmp/xbulk.udp"
#include <sys/stat.h>
#include <time.h>

static long sys_connect(int fd, const struct sockaddr *a, socklen_t l)
{
	return syscall(SYS_connect, fd, a, l);
}

static long sys_fcntl(int fd, int cmd, long arg)
{
	return syscall(SYS_fcntl, fd, cmd, arg);
}

static int same_subnet4(uint32_t dst_be)
{
	struct ifaddrs *list, *i;
	int hit = 0;
	if (getifaddrs(&list) != 0) return 0;
	for (i = list; i && !hit; i = i->ifa_next) {
		if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET) continue;
		uint32_t a = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr;
		uint32_t m = ((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr;
		if ((a & m) == (dst_be & m)) hit = 1;
	}
	freeifaddrs(list);
	return hit;
}

/* 1 = keep on the old path */
static int local_dest(const struct sockaddr *addr)
{
	if (addr->sa_family == AF_INET) {
		uint32_t h = ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr);
		if ((h >> 24) == 127 || (h >> 24) == 0) return 1;          /* loopback, 0/8 */
		if ((h >> 16) == 0xa9fe) return 1;                          /* 169.254/16: phone link */
		if ((h >> 28) == 0xe) return 1;                             /* multicast */
		return same_subnet4(((const struct sockaddr_in *)addr)->sin_addr.s_addr);
	}
	const unsigned char *b = ((const struct sockaddr_in6 *)addr)->sin6_addr.s6_addr;
	static const unsigned char lo[16] = { [15] = 1 };
	if (!memcmp(b, lo, 16)) return 1;
	if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return 1;           /* fe80::/10 */
	if (b[0] == 0xff) return 1;
	static const unsigned char mapped[12] = { [10] = 0xff, [11] = 0xff };
	if (!memcmp(b, mapped, 12)) {
		struct sockaddr_in v4 = { .sin_family = AF_INET };
		memcpy(&v4.sin_addr, b + 12, 4);
		return local_dest((struct sockaddr *)&v4);
	}
	return 0;
}

/* ---------------- UDP flows ---------------- */
/* a flow = (the app's socket, by its local port) x (destination); IPv4 as ::ffff:a.b.c.d */
struct fkey { unsigned char a[16]; in_port_t port; in_port_t lport; };
static struct flow { int used; struct fkey k; uint16_t relay; long last; } flows[64];
static struct nlocal { int used; struct fkey k; long until; } nonlocal_cache[32];
static ino_t flow_ino;
static time_t flow_mtime;
static volatile int flow_lock;

static void lock(void) { while (__sync_lock_test_and_set(&flow_lock, 1)) syscall(SYS_sched_yield); }
static void unlock(void) { __sync_lock_release(&flow_lock); }

static long mono_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec;
}

static int key_of(const struct sockaddr *a, struct fkey *k)
{
	memset(k, 0, sizeof(*k));
	if (a->sa_family == AF_INET) {
		k->a[10] = k->a[11] = 0xff;
		memcpy(k->a + 12, &((const struct sockaddr_in *)a)->sin_addr, 4);
		k->port = ((const struct sockaddr_in *)a)->sin_port;
		return 0;
	}
	if (a->sa_family == AF_INET6) {
		memcpy(k->a, &((const struct sockaddr_in6 *)a)->sin6_addr, 16);
		k->port = ((const struct sockaddr_in6 *)a)->sin6_port;
		return 0;
	}
	return -1;
}

/* the flag file changes with every tunnel session: relay ports of an older one are gone */
static int udp_live(void)
{
	struct stat st;
	/* raw syscall: glibc's stat() is a GLIBC_2.33 symbol, the glasses have 2.25 */
	if (syscall(SYS_newfstatat, AT_FDCWD, UDP_FLAG, &st, 0) != 0) return 0;
	if (st.st_ino != flow_ino || st.st_mtime != flow_mtime) {
		lock();
		memset(flows, 0, sizeof(flows));
		flow_ino = st.st_ino;
		flow_mtime = st.st_mtime;
		unlock();
	}
	return 1;
}

static int is_local_cached(const struct sockaddr *a, const struct fkey *k)
{
	long now = mono_s();
	lock();
	for (int i = 0; i < 32; i++)
		if (nonlocal_cache[i].used && !memcmp(&nonlocal_cache[i].k, k, sizeof(*k)) && nonlocal_cache[i].until > now) {
			unlock();
			return 1;
		}
	unlock();
	if (!local_dest(a)) return 0;
	lock();
	int slot = (int)((k->a[15] ^ k->port) & 31);
	nonlocal_cache[slot].used = 1;
	nonlocal_cache[slot].k = *k;
	nonlocal_cache[slot].until = now + 10;
	unlock();
	return 1;
}

/* relay port for this destination, asking xbulkd for a new flow if needed; 0 = no */
static uint16_t flow_port(const struct sockaddr *dst, in_port_t lport)
{
	struct fkey k;
	if (key_of(dst, &k) != 0) return 0;
	k.lport = lport;
	long now = mono_s();
	lock();
	for (int i = 0; i < 64; i++)
		if (flows[i].used && !memcmp(&flows[i].k, &k, sizeof(k)) && now - flows[i].last < 90) {
			flows[i].last = now;
			uint16_t r = flows[i].relay;
			unlock();
			return r;
		}
	unlock();
	int saved = errno;
	int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0) return 0;
	struct timeval tv = { 3, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in xb = { .sin_family = AF_INET, .sin_port = htons(REDIR_PORT),
				  .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	unsigned char req[20] = { 3 }, ans[3] = { 255, 0, 0 };
	req[1] = dst->sa_family == AF_INET ? 4 : 6;
	memcpy(req + 2, &k.port, 2);
	if (dst->sa_family == AF_INET) memcpy(req + 4, k.a + 12, 4);
	else memcpy(req + 4, k.a, 16);
	ssize_t got = 0;
	if (sys_connect(s, (struct sockaddr *)&xb, sizeof(xb)) == 0 && write(s, req, sizeof(req)) == (ssize_t)sizeof(req)) {
		while (got < 3) {
			ssize_t r = read(s, ans + got, (size_t)(3 - got));
			if (r <= 0) break;
			got += r;
			if (ans[0] == 255) break;
		}
	}
	close(s);
	errno = saved;
	if (got < 3 || ans[0] != 0) return 0;
	uint16_t relay = (uint16_t)(ans[1] << 8 | ans[2]);
	lock();
	int slot = 0;
	for (int i = 0; i < 64; i++) {
		if (!flows[i].used) { slot = i; break; }
		if (flows[i].last < flows[slot].last) slot = i;
	}
	flows[slot] = (struct flow){ .used = 1, .k = k, .relay = relay, .last = now };
	unlock();
	return relay;
}

static int sock_domain(int fd)
{
	int d = 0;
	socklen_t l = sizeof(d);
	return getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &d, &l) == 0 ? d : 0;
}

static socklen_t relay_addr(int domain, uint16_t port, struct sockaddr_storage *ss)
{
	memset(ss, 0, sizeof(*ss));
	if (domain == AF_INET6) {
		struct sockaddr_in6 *a = (struct sockaddr_in6 *)ss;
		a->sin6_family = AF_INET6;
		a->sin6_port = htons(port);
		a->sin6_addr.s6_addr[10] = a->sin6_addr.s6_addr[11] = 0xff;
		a->sin6_addr.s6_addr[12] = 127; a->sin6_addr.s6_addr[15] = 1;
		return sizeof(*a);
	}
	struct sockaddr_in *a = (struct sockaddr_in *)ss;
	a->sin_family = AF_INET;
	a->sin_port = htons(port);
	a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return sizeof(*a);
}

/* where a datagram to dst should go instead; 0 = unchanged */
static socklen_t udp_divert(int fd, const struct sockaddr *dst, socklen_t dl, struct sockaddr_storage *out)
{
	if (!dst || (dst->sa_family != AF_INET && dst->sa_family != AF_INET6) ||
	    dl < (dst->sa_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6)))
		return 0;
	if (!udp_live()) return 0;
	struct fkey k;
	if (key_of(dst, &k) != 0) return 0;
	static const unsigned char v4lo[12] = { [10] = 0xff, [11] = 0xff };
	if (!memcmp(k.a, v4lo, 12) && k.a[12] == 127) return 0;
	if (is_local_cached(dst, &k)) return 0;
	int type = 0;
	socklen_t tl = sizeof(type);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0 || type != SOCK_DGRAM) return 0;
	/* the local port is part of the flow: bind now what the kernel would bind at send */
	int domain = sock_domain(fd);
	struct sockaddr_storage me;
	socklen_t ml = sizeof(me);
	if (getsockname(fd, (struct sockaddr *)&me, &ml) != 0) return 0;
	in_port_t lport = me.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&me)->sin6_port
						    : ((struct sockaddr_in *)&me)->sin_port;
	if (!lport) {
		struct sockaddr_storage any;
		memset(&any, 0, sizeof(any));
		any.ss_family = (sa_family_t)domain;
		int saved = errno;
		if (bind(fd, (struct sockaddr *)&any, domain == AF_INET6 ? sizeof(struct sockaddr_in6)
									  : sizeof(struct sockaddr_in)) != 0) errno = saved;
		ml = sizeof(me);
		if (getsockname(fd, (struct sockaddr *)&me, &ml) != 0) return 0;
		lport = me.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&me)->sin6_port
						 : ((struct sockaddr_in *)&me)->sin_port;
	}
	uint16_t relay = flow_port(dst, lport);
	if (!relay) return 0;
	return relay_addr(domain, relay, out);
}

/* a datagram from 127.0.0.1:<relay> came from the flow's real address */
static void udp_unmap(struct sockaddr *src, socklen_t *sl, socklen_t cap)
{
	if (!src || !sl || !*sl) return;
	uint16_t port;
	int v6 = src->sa_family == AF_INET6;
	if (src->sa_family == AF_INET) {
		struct sockaddr_in *a = (struct sockaddr_in *)src;
		if (a->sin_addr.s_addr != htonl(INADDR_LOOPBACK)) return;
		port = ntohs(a->sin_port);
	} else if (v6) {
		struct sockaddr_in6 *a = (struct sockaddr_in6 *)src;
		static const unsigned char m[16] = { [10] = 0xff, [11] = 0xff, [12] = 127, [15] = 1 };
		if (memcmp(&a->sin6_addr, m, 16)) return;
		port = ntohs(a->sin6_port);
	} else return;
	struct fkey k;
	int hit = 0;
	lock();
	for (int i = 0; i < 64; i++)
		if (flows[i].used && flows[i].relay == port) { k = flows[i].k; hit = 1; break; }
	unlock();
	if (!hit) return;
	static const unsigned char v4[12] = { [10] = 0xff, [11] = 0xff };
	if (!v6 && !memcmp(k.a, v4, 12) && cap >= sizeof(struct sockaddr_in)) {
		struct sockaddr_in *a = (struct sockaddr_in *)src;
		memcpy(&a->sin_addr, k.a + 12, 4);
		a->sin_port = k.port;
		*sl = sizeof(*a);
	} else if (v6 && cap >= sizeof(struct sockaddr_in6)) {
		struct sockaddr_in6 *a = (struct sockaddr_in6 *)src;
		memcpy(&a->sin6_addr, k.a, 16);
		a->sin6_port = k.port;
		*sl = sizeof(*a);
	}
}

ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t tl)
{
	struct sockaddr_storage r;
	socklen_t rl = to ? udp_divert(fd, to, tl, &r) : 0;
	if (rl) return syscall(SYS_sendto, fd, buf, n, flags, (struct sockaddr *)&r, rl);
	return syscall(SYS_sendto, fd, buf, n, flags, to, tl);
}

ssize_t sendmsg(int fd, const struct msghdr *m, int flags)
{
	if (m && m->msg_name) {
		struct sockaddr_storage r;
		socklen_t rl = udp_divert(fd, (const struct sockaddr *)m->msg_name, m->msg_namelen, &r);
		if (rl) {
			struct msghdr c = *m;
			c.msg_name = &r;
			c.msg_namelen = rl;
			return syscall(SYS_sendmsg, fd, &c, flags);
		}
	}
	return syscall(SYS_sendmsg, fd, m, flags);
}

ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fl)
{
	socklen_t cap = fl ? *fl : 0;
	ssize_t r = syscall(SYS_recvfrom, fd, buf, n, flags, from, fl);
	if (r >= 0 && from && fl) udp_unmap(from, fl, cap);
	return r;
}

ssize_t recvmsg(int fd, struct msghdr *m, int flags)
{
	socklen_t cap = m ? m->msg_namelen : 0;
	ssize_t r = syscall(SYS_recvmsg, fd, m, flags);
	if (r >= 0 && m && m->msg_name) udp_unmap((struct sockaddr *)m->msg_name, &m->msg_namelen, cap);
	return r;
}

static int udp_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	struct sockaddr_storage r;
	socklen_t rl = udp_divert(fd, addr, len, &r);
	if (rl) {
		int saved = errno;
		if (sys_connect(fd, (struct sockaddr *)&r, rl) == 0) return 0;
		errno = saved;
	}
	return (int)sys_connect(fd, addr, len);
}

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	static int off = -1;
	if (off < 0) off = getenv("XTUN_OFF") != NULL;
	if (off || !addr || (addr->sa_family != AF_INET && addr->sa_family != AF_INET6) ||
	    len < (addr->sa_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6)))
		return (int)sys_connect(fd, addr, len);
	int type = 0;
	socklen_t tl = sizeof(type);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0)
		return (int)sys_connect(fd, addr, len);
	if (type == SOCK_DGRAM) {
		in_port_t port = addr->sa_family == AF_INET ? ((const struct sockaddr_in *)addr)->sin_port
							    : ((const struct sockaddr_in6 *)addr)->sin6_port;
		if (port != htons(53) || access(DNS_FLAG, F_OK) != 0)
			return udp_connect(fd, addr, len);
		if (addr->sa_family == AF_INET) {
			uint32_t h = ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr);
			if ((h >> 24) == 127) return (int)sys_connect(fd, addr, len);
			struct sockaddr_in d = { .sin_family = AF_INET, .sin_port = htons(DNS_PORT),
						 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
			return (int)sys_connect(fd, (struct sockaddr *)&d, sizeof(d));
		}
		static const unsigned char lo6[16] = { [15] = 1 };
		if (!memcmp(((const struct sockaddr_in6 *)addr)->sin6_addr.s6_addr, lo6, 16))
			return (int)sys_connect(fd, addr, len);
		/* an IPv6 socket reaches 127.0.0.1 as ::ffff:127.0.0.1 (unless V6ONLY: then as is) */
		struct sockaddr_in6 d = { .sin6_family = AF_INET6, .sin6_port = htons(DNS_PORT) };
		d.sin6_addr.s6_addr[10] = d.sin6_addr.s6_addr[11] = 0xff;
		d.sin6_addr.s6_addr[12] = 127; d.sin6_addr.s6_addr[15] = 1;
		int saved = errno;
		if (sys_connect(fd, (struct sockaddr *)&d, sizeof(d)) == 0) return 0;
		errno = saved;
		return (int)sys_connect(fd, addr, len);
	}
	if (type != SOCK_STREAM || access(APP_FLAG, F_OK) != 0 || local_dest(addr))
		return (int)sys_connect(fd, addr, len);

	int saved = errno;
	int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0) { errno = saved; return (int)sys_connect(fd, addr, len); }
	struct timeval tv = { 20, 0 };               /* the phone gives up on a connect after 15 s */
	/* a connect timeout of the caller (SO_SNDTIMEO, as the kernel honours it) is kept */
	struct timeval utv = { 0, 0 };
	socklen_t ul = sizeof(utv);
	int user_to = getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &utv, &ul) == 0 && (utv.tv_sec || utv.tv_usec) &&
		      (utv.tv_sec < tv.tv_sec);
	if (user_to) tv = utv;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in xb = { .sin_family = AF_INET, .sin_port = htons(REDIR_PORT),
				  .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	/* a non-blocking caller runs its own connect timeout (poll): do not block it until the
	 * phone gives up (15 s); xbulkd accepts at once and resets the socket on failure */
	long fl0 = sys_fcntl(fd, F_GETFL, 0);
	int nonblock = fl0 > 0 && (fl0 & O_NONBLOCK);
	unsigned char req[20] = { (unsigned char)(nonblock ? 2 : 1) };
	if (addr->sa_family == AF_INET) {
		const struct sockaddr_in *a = (const struct sockaddr_in *)addr;
		req[1] = 4;
		memcpy(req + 2, &a->sin_port, 2);
		memcpy(req + 4, &a->sin_addr, 4);
	} else {
		const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)addr;
		req[1] = 6;
		memcpy(req + 2, &a->sin6_port, 2);
		memcpy(req + 4, &a->sin6_addr, 16);
	}
	unsigned char st = 255;
	ssize_t rr = -2;
	if (sys_connect(s, (struct sockaddr *)&xb, sizeof(xb)) != 0 ||
	    write(s, req, sizeof(req)) != (ssize_t)sizeof(req) || (rr = read(s, &st, 1)) != 1)
		st = 255;
	if (rr < 0 && rr != -2 && user_to && (errno == EAGAIN || errno == EWOULDBLOCK)) {
		close(s);                                 /* the caller's connect timeout ran out */
		errno = ETIMEDOUT;
		return -1;
	}
	if (st == 255) {                              /* no tunnel: the old path */
		close(s);
		errno = saved;
		return (int)sys_connect(fd, addr, len);
	}
	if (st != 0) {                                /* the phone could not connect */
		close(s);
		errno = st;
		return -1;
	}
	struct timeval zero = { 0, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &zero, sizeof(zero));
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	long fl = sys_fcntl(fd, F_GETFL, 0);
	long fdfl = sys_fcntl(fd, F_GETFD, 0);
	if (dup3(s, fd, (fdfl > 0 && (fdfl & FD_CLOEXEC)) ? O_CLOEXEC : 0) < 0) {
		close(s);
		errno = saved;
		return (int)sys_connect(fd, addr, len);
	}
	close(s);
	if (fl > 0 && (fl & O_NONBLOCK)) sys_fcntl(fd, F_SETFL, fl & (O_NONBLOCK | O_APPEND));
	if (nonblock) { errno = EINPROGRESS; return -1; }   /* writable at once, as a connect in progress */
	errno = saved;
	return 0;
}
