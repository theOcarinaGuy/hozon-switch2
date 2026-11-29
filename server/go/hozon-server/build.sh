#!/usr/bin/env bash
# Build the standalone Hozon server for every platform we ship.
#
#   ./build.sh            -> ./dist/hozon-server-<os>-<arch>[/.exe]
#   ./build.sh --local    -> ./dist/hozon-server (this machine only)
#
# Needs only a Go toolchain (>= 1.22). No Docker, no Python on the target.
set -euo pipefail
cd "$(dirname "$0")"

OUT=${OUT:-../../../dist/server}
mkdir -p "$OUT"

if [ "${1:-}" = "--local" ]; then
  CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o "$OUT/hozon-server" .
  echo "built $OUT/hozon-server"
  exit 0
fi

for target in linux/amd64 linux/arm64 windows/amd64 darwin/arm64 darwin/amd64; do
  os=${target%/*}
  arch=${target#*/}
  bin=hozon-server
  [ "$os" = windows ] && bin=hozon-server.exe
  out="$OUT/${os}-${arch}-${bin}"
  CGO_ENABLED=0 GOOS=$os GOARCH=$arch go build -trimpath -ldflags='-s -w' -o "$out" .
  printf '%-18s %s\n' "$os/$arch" "$(du -h "$out" | cut -f1)"
done
