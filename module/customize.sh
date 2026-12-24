#!/system/bin/sh

ui_print "*******************************"
ui_print " ANetD (C++) DNS ad-block"
ui_print "*******************************"

arch="$(uname -m 2>/dev/null)"
case "$arch" in
	aarch64|arm64) ;;
	*) abort "! ANetD module supports only ARM64 (found ${arch:-unknown})" ;;
esac

if [ -x "$MODPATH/anetd" ]; then
	set_perm "$MODPATH/anetd" 0 0 0755 u:object_r:system_file:s0
fi
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755

ui_print "- Binary: $MODPATH/anetd"
ui_print "- Rules:  /data/adb/anetd/rules"
ui_print "- Logs:   /data/adb/anetd/log/anetd.log"
ui_print "- Reboot to activate"
