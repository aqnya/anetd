#!/system/bin/sh

DATA=/data/adb/anetd
if [ -f "$DATA/anetd.pid" ]; then
	kill -TERM "$(cat "$DATA/anetd.pid")" 2>/dev/null
	sleep 0.3
fi
rm -rf "$DATA"
