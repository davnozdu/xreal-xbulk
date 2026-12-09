#!/bin/sh
# xbulk-watch.sh - started by xbulk-up.sh. If xbulkd dies while the channel is
# linked into the gadget, restart the channel (down + up, a 1-2 s USB
# reconnect). At most 3 restarts in 10 minutes, then stay on the stock gadget.
B=$(dirname "$0")
L=/sys/kernel/config/usb_gadget/g0/configs/b.1/f_xbulk
echo $$ > /tmp/xbulk.watch.pid
exec >> /tmp/xbulk.log 2>&1
C=/tmp/xbulk.restarts   # "<first uptime> <count>", survives the watcher restart
while sleep 2; do
	[ -e $L ] || exit 0
	pidof xbulkd >/dev/null && continue
	now=$(cut -d. -f1 /proc/uptime)
	{ read first n < $C; } 2>/dev/null || { first=$now; n=0; }
	[ $((now - first)) -gt 600 ] && { first=$now; n=0; }
	n=$((n + 1))
	echo "$first $n" > $C
	if [ $n -gt 3 ]; then
		echo "watch: xbulkd keeps dying, back to the stock gadget"
		"$B/xbulk-down.sh"
		exit 1
	fi
	echo "watch: xbulkd is gone, restart $n"
	ARGS=$(cat /tmp/xbulk.args 2>/dev/null)
	rm -f /tmp/xbulk.watch.pid
	"$B/xbulk-down.sh"
	XBULK_NOWATCH= setsid "$B/xbulk-up.sh" $ARGS </dev/null >/dev/null 2>&1 &
	exit 0
done
