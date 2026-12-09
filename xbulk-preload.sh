#!/bin/sh
# "Internet via Tunnel" for the whole glasses: libxtun.so in every process started from
# now on, through /etc/ld.so.preload. The file there stays empty; the list is a bind mount
# from /tmp, so a reboot (or "off") removes it. Processes already running keep their state.
#   xbulk-preload.sh on | off
L=/usrdata/opt/xbulk/libxtun.so
E=/etc/ld.so.preload
T=/tmp/xbulk.ld.so.preload
LOG=/tmp/xbulk.log
mounted() { grep -q " $E " /proc/mounts; }
case "$1" in
on)
    [ -r "$L" ] || exit 1
    # the kernel and static programs: a watcher, so a peer without internet leaves the
    # USB network alone instead of routing everything into a tunnel that cannot answer
    W=/tmp/xbulk-tun.watch.pid
    if [ -x "${0%/*}/xbulk-tun.sh" ] && ! { [ -f $W ] && kill -0 "$(cat $W)" 2>/dev/null; }; then
        setsid "${0%/*}/xbulk-tun.sh" watch </dev/null >/dev/null 2>&1 &
    fi
    mounted && exit 0
    # the library must load and leave a program working, or nothing changes
    LD_PRELOAD=$L /bin/busybox true || { echo "preload: $L does not load, left off" >> $LOG; exit 1; }
    [ -e "$E" ] || : > "$E" || exit 1
    [ -s "$E" ] && { echo "preload: $E is not ours (not empty), left off" >> $LOG; exit 1; }
    echo "$L" > "$T" && mount --bind "$T" "$E" && echo "preload: on" >> $LOG
    ;;
off)
    W=/tmp/xbulk-tun.watch.pid
    [ -f $W ] && { kill "$(cat $W)" 2>/dev/null; rm -f $W; }
    [ -x "${0%/*}/xbulk-tun.sh" ] && "${0%/*}/xbulk-tun.sh" off
    mounted && umount "$E" && echo "preload: off" >> $LOG
    rm -f "$T"
    ;;
*) echo "usage: $0 on|off" >&2; exit 2 ;;
esac
exit 0
