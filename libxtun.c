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
 * connected to xbulkd's 127.0.0.1:1053 instead, and the phone answers with its own
 * resolver; only while /tmp/xbulk.dns exists (linked, the phone side can resolve).
 * Other UDP is never touched.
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
#define DNS_PORT 1053
#define APP_FLAG "/tmp/xbulk.app"
#define DNS_FLAG "/tmp/xbulk.dns"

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
			return (int)sys_connect(fd, addr, len);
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
	if (sys_connect(s, (struct sockaddr *)&xb, sizeof(xb)) != 0 ||
	    write(s, req, sizeof(req)) != (ssize_t)sizeof(req) || read(s, &st, 1) != 1)
		st = 255;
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
