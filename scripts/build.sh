#!/bin/sh
# Docker (kazade/dreamcast-sdk) で gdplayer.elf をビルドする。
# KallistiOS を手元に入れてある場合は: . /opt/toolchains/dc/kos/environ.sh && make
# 引数: debug = デバッグビルド (make DEBUG=1)、cdi = CD-R 用の gdplayer.cdi も作る (make cdi)
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${KOS_IMAGE:-kazade/dreamcast-sdk:latest}"
DEBUG=0
TARGETS=bin
for a in "$@"; do
    case "$a" in
        debug) DEBUG=1 ;;
        cdi)   TARGETS=cdi ;;
    esac
done

docker run --rm --platform linux/amd64 -v "$ROOT:/src" -w /src -e DEBUG="$DEBUG" -e TARGETS="$TARGETS" "$IMAGE" \
    bash -c '. /opt/toolchains/dc/kos/environ.sh >/dev/null && make clean >/dev/null && make DEBUG=$DEBUG && make $TARGETS DEBUG=$DEBUG'

ls -l "$ROOT/gdplayer.elf" "$ROOT/gdplayer.bin" "$ROOT/gdplayer-debug.elf"
[ "$TARGETS" = "cdi" ] && ls -l "$ROOT/gdplayer.cdi"
exit 0
