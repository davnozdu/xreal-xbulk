#!/bin/sh
# make.sh VERSION DIST OUT.tar.gz - пакет xbulk для xreal-pkg (раскладка от /usrdata).
set -eu
VER=$1; D=$(cd "$2" && pwd); OUT=$3
HERE=$(cd "$(dirname "$0")/.." && pwd)
S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/opt/xbulk"
echo xbulk > "$P/pkg/ID"; echo "$VER" > "$P/pkg/VERSION"
cp "$HERE/xpkg/postinst.sh" "$P/pkg/postinst.sh"; : > "$P/pkg/conffiles"
install -m 755 "$D/xbulkd" "$P/opt/xbulk/xbulkd"
install -m 644 "$D/libxtun.so" "$P/opt/xbulk/libxtun.so"
install -m 755 "$D/hev-socks5-tunnel" "$P/opt/xbulk/hev-socks5-tunnel"
install -m 644 "$D/hev-socks5-tunnel.LICENSE" "$P/opt/xbulk/hev-socks5-tunnel.LICENSE"
for f in xbulk-up.sh xbulk-down.sh xbulk-watch.sh xbulk-boot.sh xbulk-pre.sh xbulk-preload.sh xbulk-tun.sh; do
    install -m 755 "$HERE/$f" "$P/opt/xbulk/$f"
done
chmod 755 "$P/pkg/postinst.sh"
( cd "$P" && tar czf "$OUT" --owner=0 --group=0 pkg opt )
rm -rf "$S"
tar tzf "$OUT"
