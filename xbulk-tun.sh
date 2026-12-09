#!/bin/sh
# xbulk-tun.sh on|off|watch - IP route through the USB tunnel for what libxtun cannot reach:
# the kernel (NFS and SMB mounts), static programs (busybox wget, xcurl, xtorr).
# tun0 (tun.ko from /usrdata/kmods) + hev-socks5-tunnel -> SOCKS5 of xbulkd (127.0.0.1:1080)
# -> phone. Its /1 routes take precedence over any default route (tethering included).
# Part of "Internet via Tunnel"; everything is undone by "off" or a reboot.
#
# "watch" is what xbulk-preload.sh starts: the routes follow /tmp/xbulk.inet, which xbulkd
# creates only when the peer advertised that it carries internet (CONNECT + DNS + UDP).
# A host without that (an old app, a test host) therefore keeps the USB network instead
# of losing it to a tunnel that cannot answer.
B=/usrdata/opt/xbulk
K=/usrdata/kmods
H=$B/hev-socks5-tunnel
Y=/tmp/xbulk-hev.yml
P=/tmp/xbulk-hev.pid
W=/tmp/xbulk-tun.watch.pid
F=/tmp/xbulk.inet
LOG=/tmp/xbulk.log
GUARD=$B/.tun-loading            # left behind if the glasses died while loading tun.ko
exec >> $LOG 2>&1
ip() { busybox ip "$@"; }
running() { [ -f $P ] && kill -0 "$(cat $P)" 2>/dev/null; }

tun_dev() {
    [ -c /dev/net/tun ] && return 0
    if ! grep -q '^tun ' /proc/modules; then
        [ -e $K/disable ] && { echo "tun: kernel modules disabled ($K/disable)"; return 1; }
        [ -e $GUARD ] && { echo "tun: the last tun.ko load did not finish - not trying again (rm $GUARD)"; return 1; }
        [ -f $K/tun.ko ] && [ -x $K/kmod.sh ] || { echo "tun: no $K/tun.ko"; return 1; }
        touch $GUARD; sync
        KM=$K $K/kmod.sh check >/dev/null 2>&1 && KM=$K $K/kmod.sh load tun
        rm -f $GUARD; sync
        grep -q '^tun ' /proc/modules || { echo "tun: tun.ko did not load"; return 1; }
    fi
    mkdir -p /dev/net
    [ -c /dev/net/tun ] || mknod /dev/net/tun c 10 200
    [ -c /dev/net/tun ]
}

start_tun() {
    [ -x $H ] || return 0
    running && return 0
    # not in the first seconds of a boot (the same rule as the module loader)
    [ "$(cut -d. -f1 /proc/uptime)" -lt 40 ] && return 0
    tun_dev || return 1
    cat > $Y <<CONF
tunnel:
  name: xtun0
  mtu: 8500
  ipv4: 198.18.0.1
socks5:
  port: 1080
  address: 127.0.0.1
  udp: 'udp'
misc:
  log-file: null
  log-level: error
  connect-timeout: 15000
  pid-file: $P
CONF
    # static glibc probes rseq (syscall 293), which kernel 4.9 lacks: harmless ENOSYS, but the
    # vendor kernel dumps the registers to dmesg for it - switch the probe off
    GLIBC_TUNABLES=glibc.pthread.rseq=0 $H $Y || { echo "tun: hev-socks5-tunnel did not start"; return 1; }
    for i in 1 2 3 4 5 6 7 8 9 10; do ip link show xtun0 >/dev/null 2>&1 && break; sleep 0.3; done
    ip link set xtun0 up
    # "Internet via Tunnel" means all of it: two /1 routes win over any default route
    # (the phone's USB network keeps a dead default when tethering is off); the USB
    # link networks (169.254.x) stay direct
    ip route add 0.0.0.0/1 dev xtun0 2>/dev/null
    ip route add 128.0.0.0/1 dev xtun0 2>/dev/null
    echo "tun: xtun0 up (kernel and static programs via the tunnel)"
    return 0
}

stop_tun() {
    running && kill "$(cat $P)"
    rm -f $P
    # the routes go with the device, but a half-dead hev must not leave a black hole
    ip route del 0.0.0.0/1 dev xtun0 2>/dev/null
    ip route del 128.0.0.0/1 dev xtun0 2>/dev/null
}

case "$1" in
on)
    start_tun
    ;;
off)
    stop_tun
    rm -f $Y
    echo "tun: off"
    ;;
watch)
    [ -f $W ] && kill -0 "$(cat $W)" 2>/dev/null && exit 0
    echo $$ > $W
    trap 'rm -f $W' EXIT
    while :; do
        if [ -e $F ]; then start_tun || true
        else stop_tun
        fi
        sleep 1
    done
    ;;
*) echo "usage: $0 on|off|watch" >&2; exit 2 ;;
esac
exit 0
