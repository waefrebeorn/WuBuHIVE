#!/bin/sh
# check_vendored.sh -- fail when a consumer's vendored copy of this module drifts.
#
# Why this exists: the hive is vendored into the WWW repo (src/core/wb_hive.[ch]) and
# that copy had silently fallen 194 lines behind, missing clear_with, block growth and
# validated handles. Nothing failed; it just rotted. This gate makes the canonical repo
# the one that complains, because that is where the edit happens.
#
# Consumers: space-separated directories that should hold byte-identical copies.
#   WUBU_HIVE_CONSUMERS="/path/to/www/src/core /path/to/other/src"
# Default is this machine's WWW checkout. A missing consumer is a SKIP (exit 77), never
# a pass: a gate that reports success because it found nothing to check is a lie.
#
# Exit: 0 = every found consumer matches, 1 = drift, 77 = nothing to check.

set -u
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

if [ $# -gt 0 ]; then
    CONSUMERS=$*
else
    CONSUMERS=${WUBU_HIVE_CONSUMERS:-"$HOME/wubuos/src/lua/www/~WuBu~/src/core"}
fi

files="src/wb_hive.c:wb_hive.c include/wb_hive.h:wb_hive.h"

found=0
drift=0
for dir in $CONSUMERS; do
    [ -d "$dir" ] || continue
    found=1
    for pair in $files; do
        src="$ROOT/${pair%%:*}"
        name="${pair##*:}"
        dst="$dir/$name"
        if [ ! -f "$dst" ]; then
            echo "DRIFT  $dir/$name is missing (canonical has it)"
            drift=1
            continue
        fi
        a=$(sha256sum "$src" | cut -d' ' -f1)
        b=$(sha256sum "$dst" | cut -d' ' -f1)
        if [ "$a" != "$b" ]; then
            echo "DRIFT  $dst"
            echo "       canonical $a"
            echo "       vendored  $b"
            echo "       fix: cp $src $dst   (then run the consumer's own tests)"
            drift=1
        else
            echo "ok     $dst"
        fi
    done
done

if [ "$found" -eq 0 ]; then
    echo "SKIP: no consumers found (set WUBU_HIVE_CONSUMERS to the directories that vendor this module)"
    exit 77
fi
[ "$drift" -eq 0 ] && echo "vendored copies match canonical"
exit "$drift"
