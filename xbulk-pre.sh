#!/bin/sh
# xbulk-pre.sh - runs inside the vendor gadget script right before it binds the USB
# controller (see xbulk-boot.sh). Adds the tunnel function; anything that fails leaves the
# stock gadget. A check 4 s later restores the stock gadget and turns the boot hook off
# (B/disable) if the controller did not come up with the tunnel.
G=/sys/kernel/config/usb_gadget/g0
B=/usrdata/opt/xbulk
F=$G/functions/ffs.xbulk
L=$G/configs/b.1/f_xbulk
M=/dev/usb-ffs/xbulk
exec >> /tmp/xbulk.log 2>&1
echo "== $(cut -d' ' -f1 /proc/uptime) pre-bind (boot)"
/sbin/ifconfig lo 127.0.0.1 up 2>/dev/null
cleanup() {
	rm -f $L
	kill $(pidof xbulkd) 2>/dev/null
	sleep 0.1
	umount $M 2>/dev/null
	rmdir $F 2>/dev/null
}
mkdir -p $F $M || exit 0
mount -t functionfs -o no_disconnect=1 xbulk $M || { rmdir $F; exit 0; }
$B/xbulkd -m $M >> /tmp/xbulk.log 2>&1 &
n=0; while [ ! -e $M/ep1 ] && [ $n -lt 40 ]; do sleep 0.05; n=$((n + 1)); done
if [ ! -e $M/ep1 ] || ! pidof xbulkd >/dev/null; then
	echo "pre-bind: xbulkd not ready, stock gadget"
	cleanup
	exit 0
fi
ln -s $F $L || { cleanup; exit 0; }
: > /tmp/xbulk.args
echo "pre-bind: linked after $((n * 50)) ms"
(
	sleep 4
	if [ -z "$(cat $G/UDC 2>/dev/null)" ]; then
		echo "pre-bind check: controller not bound with the tunnel -> stock gadget, boot hook off"
		touch $B/disable
		cleanup
		echo 8080000.usb > $G/UDC
	else
		setsid $B/xbulk-watch.sh </dev/null >/dev/null 2>&1 &
	fi
) </dev/null >/dev/null 2>&1 &
exit 0
