#!/usr/bin/env bash
# Refresh the OmniNet staging checkout and build the chimpflow image.
# Run from the repo root:  bash container/build.sh
set -euo pipefail
cd "$(dirname "$0")/.."

echo "==> refreshing OmniNet (latest upstream main)"
rm -rf container/omninet
git clone --depth 1 git@gitlab.com:leestripp/omninet.git container/omninet

VERSION="${CHIMPFLOW_VERSION:-}"
if [[ -z "$VERSION" ]]; then
  VERSION=$(git describe --tags --abbrev=0 2>/dev/null || true)
fi
if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "ERROR: set CHIMPFLOW_VERSION=x.y.z when building without Git tag metadata." >&2
  exit 2
fi

echo "==> building image localhost/chimpflow:latest (version $VERSION)"
podman build --build-arg CHIMPFLOW_VERSION="$VERSION" \
  -f container/Containerfile -t localhost/chimpflow:latest .
echo "==> done"
