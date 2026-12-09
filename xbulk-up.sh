#!/bin/sh
# xbulk-up.sh - add the raw bulk channel (xbulkd) to the running USB gadget.
# RAM only: nothing on flash changes, a reboot returns the stock gadget.
# The USB link drops for 1-2 s while the gadget is re-bound (the host
# re-enumerates; phone tethering comes back by itself).
# If the host does not configure the gadget within WAIT s, everything is
# rolled back to the stock layout. Run detached:  setsid xbulk-up.sh [-b] &
# xbulk-watch.sh restarts the channel if xbulkd dies (at most 3 times / 10 min).
# Log: /tmp/xbulk.log
B=$(dirname "$0")
G=/sys/kernel/config/usb_gadget/g0
F=$G/functions/ffs.xbulk
L=$G/configs/b.1/f_xbulk
M=/dev/usb-ffs/xbulk
LOG=/tmp/xbulk.log
WAIT=${WAIT:-20}
exec >> $LOG 2>&1
echo "== $(cut -d' ' -f1 /proc/uptime) up $*"

udc_state() { cat /sys/class/udc/*/state 2>/dev/null | head -1; }
rebind() {   # rebind <udc>
	echo "" > $G/UDC 2>/dev/null
	sleep 0.3
	echo "$1" > $G/UDC
}
rollback() {
	echo "rollback: $1"
	U=$(cat $G/UDC); [ -n "$U" ] || U=$UDC
	rm -f $L
	rebind "$U"
	pkill -f "xbulkd -m $M" 2>/dev/null || kill $(pidof xbulkd) 2>/dev/null
	sleep 0.3; umount $M 2>/dev/null; rmdir $F 2>/dev/null
	echo "rolled back, state=$(udc_state)"
	exit 1
}

# at boot the launcher may get here before the vendor binds the gadget: wait for it
n=0; while [ -z "$(cat $G/UDC 2>/dev/null)" ] && [ $n -lt 30 ]; do sleep 1; n=$((n+1)); done
UDC=$(cat $G/UDC)
[ -n "$UDC" ] || { echo "gadget not bound, abort"; exit 1; }
[ -e $L ] && { echo "already up"; exit 0; }

# the tunnel uses 127.0.0.1; the stock firmware leaves lo down (only debug scripts raise it)
/sbin/ifconfig lo 127.0.0.1 up 2>/dev/null

mkdir -p $F || { echo "mkdir function failed"; exit 1; }
mkdir -p $M
# no_disconnect: if xbulkd dies, only this function goes quiet. Without it the
# kernel unregisters the whole gadget (network included) when ep0 is closed.
grep -q " $M " /proc/mounts || mount -t functionfs -o no_disconnect=1 xbulk $M || rollback "mount functionfs"
"$B/xbulkd" -m $M "$@" >> $LOG 2>&1 &
n=0; while [ ! -e $M/ep1 ] && [ $n -lt 30 ]; do sleep 0.1; n=$((n+1)); done
[ -e $M/ep1 ] || rollback "xbulkd did not write descriptors"
sleep 0.3
pidof xbulkd >/dev/null || rollback "xbulkd exited"

ln -s $F $L || rollback "link"
rebind "$UDC" || rollback "bind failed (endpoints?)"
n=0; while [ "$(udc_state)" != configured ] && [ $n -lt $WAIT ]; do sleep 1; n=$((n+1)); done
[ "$(udc_state)" = configured ] || rollback "host did not configure in ${WAIT}s"
echo "up: $(udc_state) $(cat /sys/class/udc/*/current_speed)"
echo "$*" > /tmp/xbulk.args
rm -f "$B/disable"   # the runtime path works: let the boot hook try again next boot
[ -n "$XBULK_NOWATCH" ] || { setsid "$B/xbulk-watch.sh" </dev/null >/dev/null 2>&1 & }
