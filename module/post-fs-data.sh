#!/system/bin/sh

MODDIR=${0%/*}
DATA=/data/adb/anetd
BIN="$MODDIR/system/bin/anetd"
[ -x "$BIN" ] || BIN="/system/bin/anetd"

mkdir -p "$DATA/log"
if [ ! -d "$DATA/rules" ] && [ -d "$MODDIR/rules" ]; then
	cp -a "$MODDIR/rules" "$DATA/rules"
fi

"$BIN" -r "$DATA/rules" -s
