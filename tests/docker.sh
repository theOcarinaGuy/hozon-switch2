#!/usr/bin/env bash
# Run tests/run.sh in a throwaway Debian container (so the host needs no libcurl-dev).
set -euo pipefail
cd "$(dirname "$0")/.."
docker run --rm -v "$PWD:/src" -w /src debian:trixie-slim bash -c '
  apt-get update -qq >/dev/null && apt-get install -y -qq gcc make libcurl4-openssl-dev python3 curl >/dev/null 2>&1
  make -s -C linux clean && bash tests/run.sh && bash tests/ftp.sh'
