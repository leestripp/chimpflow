#!/usr/bin/env bash
# ChimpFlow all-in-one container entrypoint: engine first, then gateway.
set -euo pipefail

ENGINE_DIR="${CHIMPFLOW_ENGINE_DIR:-/opt/chimpflow/engine}"
CONFIG="${CHIMPFLOW_ENGINE_CONFIG:-$ENGINE_DIR/server.container.json}"
DATA_DIR="${CHIMPFLOW_DATA_DIR:-/var/lib/chimpflow}"

cd "$DATA_DIR"   # data/chimpflow.db is created in the CWD (project convention)

echo "[entrypoint] starting audiocpp_server (config: $CONFIG)"
"$ENGINE_DIR/audiocpp_server" --config "$CONFIG" &
engine_pid=$!

# Wait for the engine port (model load is lazy, so this is normally fast).
for _ in $(seq 1 240); do
  if ! kill -0 "$engine_pid" 2>/dev/null; then
    echo "[entrypoint] FATAL: audiocpp_server died during startup" >&2
    exit 1
  fi
  if (exec 3<>/dev/tcp/127.0.0.1/8080) 2>/dev/null; then
    echo "[entrypoint] engine up on 127.0.0.1:8080"
    break
  fi
  sleep 0.5
done

echo "[entrypoint] starting chimpflow gateway"
exec /usr/local/lib/chimpflow/chimpflow
