#!/bin/sh
# postinst пакета xbulk (xreal-pkg). Окружение: XPKG_ROOT U OPT ID VERSION OLD_VERSION WORK.
# Ранний хук загрузки: туннель встаёт до того, как прошивка поднимет USB (без второго
# переподключения). Сам хук ничего не делает, пока в настройках очков выключен «USB Tunnel».
R=${XPKG_ROOT:-}
say() { echo "xbulk-postinst: $*"; }
W=$R/etc/init.d/swapfile.sh
LINE='[ -x /usrdata/opt/xbulk/xbulk-boot.sh ] && /usrdata/opt/xbulk/xbulk-boot.sh'
if [ -f "$W" ] && grep -q 'swapfile.sh' "$R/etc/inittab" 2>/dev/null; then
    if ! grep -qF "$LINE" "$W"; then
        [ -f "$OPT/var/swapfile.sh.orig" ] || { mkdir -p "$OPT/var"; cp "$W" "$OPT/var/swapfile.sh.orig"; }
        printf '\n# USB Tunnel (xreal-xbulk): add the tunnel before the vendor binds USB; off unless enabled in Settings\n%s\n' "$LINE" >> "$W"
        say "early boot hook added to /etc/init.d/swapfile.sh"
    fi
else
    say "no /etc/init.d/swapfile.sh in sysinit: the tunnel starts from the launcher (one extra USB reconnect)"
fi
sync
exit 0
