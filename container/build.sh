#!/usr/bin/env bash
# Refresh the OmniNet staging checkout and build the chimpflow image.
# Run from the repo root:  bash container/build.sh
set -euo pipefail
cd "$(dirname "$0")/.."

echo "==> refreshing OmniNet (latest upstream main)"
rm -rf container/omninet
git clone --depth 1 git@gitlab.com:leestripp/omninet.git container/omninet

echo "==> building image localhost/chimpflow:latest"
podman build -f container/Containerfile -t localhost/chimpflow:latest .
echo "==> done"
