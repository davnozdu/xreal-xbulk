#!/bin/sh
# xbulk-down.sh - remove the raw bulk channel, back to the stock gadget.
G=/sys/kernel/config/usb_gadget/g0
F=$G/functions/ffs.xbulk
L=$G/configs/b.1/f_xbulk
M=/dev/usb-ffs/xbulk
exec >> /tmp/xbulk.log 2>&1
echo "== $(cut -d' ' -f1 /proc/uptime) down"
U=$(cat $G/UDC)
if [ -e $L ]; then
	echo "" > $G/UDC; sleep 0.3
	rm -f $L
	[ -n "$U" ] && echo "$U" > $G/UDC
fi
kill $(pidof xbulkd) 2>/dev/null
sleep 0.3
umount $M 2>/dev/null
rmdir $F 2>/dev/null
echo "down: $(cat /sys/class/udc/*/state)"
