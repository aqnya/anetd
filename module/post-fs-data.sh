#!/system/bin/sh

MODDIR=${0%/*}
DATA=/data/adb/anetd
BIN="$MODDIR/anetd"

mkdir -p "$DATA/log"
if [ ! -d "$DATA/rules" ] && [ -d "$MODDIR/rules" ]; then
	cp -a "$MODDIR/rules" "$DATA/rules"
elif [ -d "$MODDIR/rules" ] && grep -qE '^(\|\||@@|\[Adblock)' "$DATA/rules"/* 2>/dev/null; then
	# Migrate deprecated Adblock-format rule files to the custom format.
	rm -rf "$DATA/rules"
	cp -a "$MODDIR/rules" "$DATA/rules"
fi

chmod +x "$BIN" 2>/dev/null
"$BIN" -r "$DATA/rules" -s >>"$DATA/log/boot.log" 2>&1
