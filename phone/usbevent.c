/*
 * usbevent - tells the cast-cancel module when something is plugged into USB or a
 * display sink appears, straight from the kernel's uevent channel
 * (NETLINK_KOBJECT_UEVENT, group 1). No polling, no timers, no sysfs scans: the
 * process sleeps in recv() and wakes only on an event. The same uevents go to
 * ueventd, so this listener adds no wakeups of its own - it only filters what the
 * kernel already broadcast.
 *
 * One line per interesting event on stdout, unbuffered (the shell reads it at once):
 *   usb add      a USB device was enumerated (a plug of anything: glasses, hub, stick)
 *   usb remove   a USB device is gone
 *   usb ifadd    a USB interface appeared (the glasses add the tunnel one while
 *                "USB Tunnel" is on, which re-enumerates them; harmless duplicate)
 *   drm change   a display hotplug (DP alt-mode sink; uevent carries HOTPLUG=1)
 *
 * The process stays in the socket instead of exiting after one event, so an event
 * that arrives while the shell is busy (the 10 s dialog hunt) is queued in the
 * socket/pipe and not lost.
 *
 * --check: open and bind the socket, report success with the exit code, exit.
 * -v: print every received uevent (action/subsystem/devtype) to stderr, for
 *     debugging "why did the module not react" without adding any polling.
 *
 * Build (NDK): aarch64-linux-android29-clang -O2 -Wall -Wextra -Werror -o usbevent usbevent.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int open_nl(void)
{
	struct sockaddr_nl sa;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = 1;                 /* kernel uevents */
	int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static void emit(const char *s)
{
	size_t left = strlen(s);
	const char *p = s;
	while (left) {
		ssize_t w = write(STDOUT_FILENO, p, left);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return;           /* reader is gone: the caller's pipe is closed */
		}
		p += w;
		left -= (size_t)w;
	}
}

int main(int argc, char **argv)
{
	int check = 0, verbose = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) {
			check = 1;
		} else if (!strcmp(argv[i], "-v")) {
			verbose = 1;
		} else {
			fprintf(stderr, "usage: usbevent [--check] [-v]\n");
			return 2;
		}
	}

	int fd = open_nl();
	if (fd < 0) {
		fprintf(stderr, "usbevent: netlink: %s\n", strerror(errno));
		return 3;
	}
	if (check) {
		close(fd);
		return 0;
	}

	char b[4096];
	for (;;) {
		ssize_t n = recv(fd, b, sizeof(b) - 1, 0);
		if (n < 0) {
			if (errno == EINTR || errno == ENOBUFS) /* overrun: the next event still comes */
				continue;
			fprintf(stderr, "usbevent: recv: %s\n", strerror(errno));
			return 3;
		}
		if (n == 0)
			continue;
		b[n] = 0;

		char action[24] = "", subsystem[32] = "", devtype[32] = "", hotplug[8] = "";
		for (char *p = b; p < b + n; p += strlen(p) + 1) {
			if (!strncmp(p, "ACTION=", 7))
				snprintf(action, sizeof(action), "%s", p + 7);
			else if (!strncmp(p, "SUBSYSTEM=", 10))
				snprintf(subsystem, sizeof(subsystem), "%s", p + 10);
			else if (!strncmp(p, "DEVTYPE=", 8))
				snprintf(devtype, sizeof(devtype), "%s", p + 8);
			else if (!strncmp(p, "HOTPLUG=", 8))
				snprintf(hotplug, sizeof(hotplug), "%s", p + 8);
		}
		if (!action[0]) {         /* old kernels: the first NUL-terminated line is "add@/devices/..." */
			if (!strncmp(b, "add@", 4))
				strcpy(action, "add");
			else if (!strncmp(b, "remove@", 7))
				strcpy(action, "remove");
			else if (!strncmp(b, "change@", 7))
				strcpy(action, "change");
		}

		if (!strcmp(subsystem, "usb")) {
			if (!strcmp(devtype, "usb_device")) {
				if (!strcmp(action, "add"))
					emit("usb add\n");
				else if (!strcmp(action, "remove"))
					emit("usb remove\n");
			} else if (!strcmp(devtype, "usb_interface") && !strcmp(action, "add")) {
				emit("usb ifadd\n");
			}
		} else if (!strcmp(subsystem, "drm") && !strcmp(action, "change") &&
			   (!hotplug[0] || !strcmp(hotplug, "1"))) {
			emit("drm change\n");
		} else if (verbose) {
			fprintf(stderr, "usbevent: skip %s %s %s\n", subsystem, action, devtype);
		}
	}
}
