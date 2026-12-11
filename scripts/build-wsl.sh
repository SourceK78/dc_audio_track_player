#!/bin/sh
# WSL の Ubuntu (root) で実行する。Docker デーモンが止まっていれば起動してから build.sh を呼ぶ。
set -e
cd "$(dirname "$0")/.."

if ! command -v docker >/dev/null 2>&1; then
    echo "docker がありません。WSL の Ubuntu で: apt-get install -y docker.io" >&2
    exit 1
fi

if ! docker info >/dev/null 2>&1; then
    service docker start >/dev/null 2>&1 || systemctl start docker
    i=0
    until docker info >/dev/null 2>&1; do
        i=$((i + 1))
        [ "$i" -gt 30 ] && { echo "Docker デーモンが起動しません" >&2; exit 1; }
        sleep 1
    done
fi

exec sh scripts/build.sh "$@"
