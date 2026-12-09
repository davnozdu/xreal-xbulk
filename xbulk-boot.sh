#!/bin/sh
# xbulk-boot.sh - early boot hook (called from /etc/init.d/swapfile.sh, before the vendor
# configures USB). If "USB Tunnel" is on in the launcher settings, the vendor gadget script
# is replaced, in RAM only, by a copy that runs xbulk-pre.sh just before it binds the
# controller: USB comes up once, already with the tunnel, instead of a second reconnect.
C=/usrdata/xreal_launcher.conf
B=/usrdata/opt/xbulk
S=/etc/usb_gadget_configfs.sh
T=/tmp/xbulk-gadget.sh
grep -q '^usb_tunnel=1' $C 2>/dev/null || exit 0
# Internet via Tunnel: every process started after this point gets libxtun.so
grep -q '^internet_tunnel=1' $C 2>/dev/null && [ -x $B/xbulk-preload.sh ] && $B/xbulk-preload.sh on
[ -e $B/disable ] && exit 0
[ -x $B/xbulk-pre.sh ] || exit 0
grep -q 'xbulk-pre.sh' $S && exit 0
awk '/echo "8080000.usb" > .*\/UDC/ && !done { print "\t[ -x /usrdata/opt/xbulk/xbulk-pre.sh ] && /usrdata/opt/xbulk/xbulk-pre.sh"; done = 1 } { print }' $S > $T 2>/dev/null
grep -q 'xbulk-pre.sh' $T 2>/dev/null || { rm -f $T; exit 0; }
chmod 755 $T
mount --bind $T $S
exit 0
