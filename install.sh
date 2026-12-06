#!/usr/bin/env bash
# ChimpFlow installer — user-level, no root. Run as: bash install.sh
set -euo pipefail

APP=chimpflow
LIB="$HOME/.local/lib/$APP"            # binary + web/
DATA="$HOME/.local/share/$APP"         # WorkingDirectory; holds data/ + ADMIN_KEY
UNIT_DIR="$HOME/.config/systemd/user"
ENV_FILE="$DATA/chimpflow.env"          # systemd EnvironmentFile for both services
# Respect an existing env file when installing (it overrides the defaults below)
if [[ -f "$ENV_FILE" ]]; then
  source "$ENV_FILE"
fi
PORT="${CHIMPFLOW_LISTEN_PORT:-8090}"
ENGINE_URL="${CHIMPFLOW_ENGINE_URL:-http://127.0.0.1:8080}"
FFMPEG="${CHIMPFLOW_FFMPEG:-/usr/bin/ffmpeg}"
ENGINE_HOME="${CHIMPFLOW_ENGINE_HOME:-/projects/AI/ChimpFlow/engine}"
WHISPER_HOME="${CHIMPFLOW_WHISPER_HOME:-$HOME/Apps/whisper.cpp}"

if ! command -v "$FFMPEG" >/dev/null 2>&1; then
  echo "ERROR: ffmpeg not found at $FFMPEG (needed for MP3 responses)." >&2
  echo "Install ffmpeg or set CHIMPFLOW_FFMPEG in $ENV_FILE." >&2
  exit 1
fi
if ! "$FFMPEG" -hide_banner -encoders 2>/dev/null | grep 'libmp3lame' >/dev/null; then
  echo "ERROR: $FFMPEG does not provide the libmp3lame encoder." >&2
  exit 1
fi

echo "==> Building ($APP)"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

echo "==> Installing to ~/.local (cmake --install)"
mkdir -p "$DATA/data" "$UNIT_DIR"
cmake --install build --prefix "$HOME/.local"

if [[ ! -f "$ENV_FILE" ]]; then
cat > "$ENV_FILE" << ENV
# ChimpFlow configuration — systemd EnvironmentFile, read by chimpflow.service
# and chimpflow-whisper.service. Edit, then restart both:
#   systemctl --user restart chimpflow chimpflow-whisper
CHIMPFLOW_LISTEN_HOST=127.0.0.1
CHIMPFLOW_LISTEN_PORT=8090
CHIMPFLOW_ENGINE_URL=http://127.0.0.1:8080
CHIMPFLOW_STT_URL=http://127.0.0.1:8081
# Voice catalog for GET /v1/voices: dir of engine voice samples (*.wav).
# Ids served = file basenames, matching what the engine resolves `voice` to.
# Leave unset to disable voice listing (the endpoint then answers 503).
CHIMPFLOW_ENGINE_HOME=$ENGINE_HOME
CHIMPFLOW_WHISPER_HOME=$WHISPER_HOME
CHIMPFLOW_VOICES_DIR=$ENGINE_HOME/voice_samples
# Whisper model basename (the whisper unit appends .bin). Single source for
# both the status page and the whisper service's --model.
CHIMPFLOW_STT_MODEL=ggml-tiny.en
# Local WAV-to-MP3 encoder (libmp3lame is required).
CHIMPFLOW_FFMPEG=/usr/bin/ffmpeg
# Fair speech scheduler and in-memory async result retention.
CHIMPFLOW_ENGINE_TIMEOUT_SECONDS=900
CHIMPFLOW_MAX_ACTIVE_SPEECH=32
CHIMPFLOW_MAX_RETAINED_SPEECH_JOBS=32
CHIMPFLOW_MAX_RETAINED_AUDIO_BYTES=268435456
CHIMPFLOW_SPEECH_JOB_RETENTION_SECONDS=3600
ENV
  echo "==> Created $ENV_FILE (defaults)"
elif ! grep -q '^CHIMPFLOW_FFMPEG=' "$ENV_FILE"; then
  printf '\n# Local WAV-to-MP3 encoder (libmp3lame is required).\nCHIMPFLOW_FFMPEG=/usr/bin/ffmpeg\n' >> "$ENV_FILE"
  echo "==> Added CHIMPFLOW_FFMPEG to $ENV_FILE"
fi

echo "==> Stopping any dev instance on :$PORT"
pkill -x "$APP" 2>/dev/null && sleep 1 || true

echo "==> Installing systemd user unit"
cat > "$UNIT_DIR/$APP.service" << 'UNIT'
[Unit]
Description=ChimpFlow local TTS/STT gateway (OmniNet)
Wants=chimpflow-tts.service chimpflow-whisper.service
After=chimpflow-tts.service chimpflow-whisper.service

[Service]
Type=simple
WorkingDirectory=%h/.local/share/chimpflow
EnvironmentFile=-%h/.local/share/chimpflow/chimpflow.env
ExecStart=%h/.local/lib/chimpflow/chimpflow
Restart=on-failure
RestartSec=3
NoNewPrivileges=true
PrivateTmp=true

[Install]
WantedBy=default.target
UNIT
echo "==> Installing engine systemd user units (TTS + STT)"
cat > "$UNIT_DIR/$APP-tts.service" << UNIT
[Unit]
Description=audio.cpp server for ChimpFlow TTS (local model, localhost only)

[Service]
Type=simple
WorkingDirectory=$ENGINE_HOME
ExecStart=$ENGINE_HOME/audiocpp_server --config $ENGINE_HOME/server.json
Restart=on-failure
RestartSec=3
NoNewPrivileges=true
PrivateTmp=true

[Install]
WantedBy=default.target
UNIT
cat > "$UNIT_DIR/$APP-whisper.service" << UNIT
[Unit]
Description=whisper.cpp server for ChimpFlow STT (local model, localhost only)

[Service]
Type=simple
EnvironmentFile=-%h/.local/share/chimpflow/chimpflow.env
ExecStart=$WHISPER_HOME/build/bin/whisper-server --host 127.0.0.1 --port 8081 --model $WHISPER_HOME/models/\${CHIMPFLOW_STT_MODEL}.bin
Restart=on-failure
RestartSec=3
NoNewPrivileges=true
PrivateTmp=true

[Install]
WantedBy=default.target
UNIT

systemctl --user daemon-reload
systemctl --user enable --now "$APP-tts" "$APP-whisper" "$APP"

echo "==> Enabling boot-time start without login (linger)"
loginctl enable-linger "$USER" 2>/dev/null \
  || echo "    WARN: could not enable linger — service starts on login only"

sleep 2
echo "==> Status"
systemctl --user --no-pager --full status "$APP" | head -n 6 || true

# --- bootstrap admin key (only exists on a FRESH db) ---
KEY=$(journalctl --user -u "$APP" --since "-2min" -o cat 2>/dev/null \
        | grep -A1 "BOOTSTRAP ADMIN KEY" | tail -n 1 | tr -d ' ' || true)
if [[ -n "$KEY" ]]; then
  printf '%s\n' "$KEY" > "$DATA/ADMIN_KEY"
  chmod 600 "$DATA/ADMIN_KEY"
  echo
  echo "==> FRESH DATABASE — bootstrap admin key (saved to $DATA/ADMIN_KEY, mode 600):"
  echo "    $KEY"
else
  echo "    Existing database kept — keys preserved (see WebUI to manage them)."
fi

echo
STT_URL="${CHIMPFLOW_STT_URL:-http://127.0.0.1:8081}"
if curl -sf -m 2 "$ENGINE_URL/v1/models" > /dev/null; then
  echo "==> TTS engine reachable at $ENGINE_URL"
else
  echo "==> WARN: audio.cpp TTS engine not reachable at $ENGINE_URL."
  echo "    TTS requests will fail until chimpflow-tts.service is running."
fi
if curl -sf -m 2 "$STT_URL" > /dev/null 2>&1 || systemctl --user is-active --quiet "$APP-whisper"; then
  echo "==> STT engine up (chimpflow-whisper)"
else
  echo "==> WARN: whisper STT engine not reachable at $STT_URL."
  echo "    STT requests will fail until chimpflow-whisper.service is running."
fi

echo
echo "==> Done. WebUI: http://127.0.0.1:$PORT"
echo "    logs: journalctl --user -u $APP -u $APP-tts -u $APP-whisper -f"
