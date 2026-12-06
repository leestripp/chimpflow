# ChimpFlow

![ChimpFlow banner — a chimp with a megaphone on a cliff over a vast jungle](resources/chimpflow-banner.png)

**Fully local voice service for Linux — no cloud**
TTS and STT behind your own API-key auth, with a web admin UI. Built on
**OmniNet** (C++23 HTTP/sqlite) with **audio.cpp** + **PocketTTS** (Vulkan) for
speech and **whisper.cpp** + **ggml-tiny.en** for transcription. Every model
runs on your machine; the only network use is the one-time download of model
files.

```
                ┌─▶ audio.cpp server ──▶ PocketTTS (Vulkan)   /v1/audio/speech
client ──HTTP──▶│  ChimpFlow (OmniNet) ──HTTP──▶ whisper.cpp ──▶ ggml-tiny.en   /v1/audio/transcriptions
                └─▶ API keys, scopes, WebUI, sqlite           /v1/models

## Features

- **OpenAI-compatible TTS**: `POST /v1/audio/speech` (model, input, voice), with real **MP3 (recommended)** or WAV output and automatic whole-chapter splitting/joining
- **Fair, reliable speech jobs** — all speech uses one bounded round-robin scheduler; `POST /v1/audio/speech/jobs` adds owner-bound status, cancellation, and disconnect-safe audio retrieval
- **OpenAI-compatible STT**: `POST /v1/audio/transcriptions` (multipart `file` → `{"text":"..."}`, powered by local whisper.cpp)
- **Fully local**: all inference on your hardware — no external API calls, works offline
- **Scoped API keys**: standard agent keys have `tts` and/or `stt`; the protected
  bootstrap master also has `admin`. Keys are hashed at rest in sqlite, with per-key
  use counts, revoke/restore/permanent-delete lifecycle, and expiration support
- **WebUI** at `/` — master-key-protected key management, copyable agent instructions,
  model-aware MP3/WAV TTS test bench, Status tab with
  **one card per engine**: an `audio.cpp` card (TTS) and a `whisper.cpp` card (STT),
  each showing endpoint, reachability, and loaded model; the header carries a build
  badge read from the Git-tag-derived `/skill/manifest.json` version so a stale cached page is self-evident
- **One-time secret copying** — the generate-key area has **Copy new secret
  key** for the newly created `rawKey`; existing rows have no Copy ID action
- **Bootstrap master key** printed once on first run and protected from revoke/delete

## Tests

```bash
ctest --test-dir build --output-on-failure          # unit + integration
ctest --test-dir build -L unit                      # unit only (always runs)
ctest --test-dir build -L integration               # needs the live service (SKIPs if down)
```

Unit tests cover the demo's WAV/multipart helpers, long-form text chunking,
WAV joining, real WAV→MP3 encoding, and scheduler lifecycle/fairness
(`tests/test_wav.cpp`, `tests/test_text_chunk.cpp`, `tests/test_audio_format.cpp`,
`tests/test_speech_queue.cpp`, zero-dependency harness). The hermetic
`tests/speech_api_integration.py` suite uses a fake engine and temporary database
to verify sync compatibility, async delivery, ownership, cancellation,
backpressure, retention, stress, and maximum backend concurrency of one.
Integration (`tests/integration.sh`) smoke-tests a running service: auth gates
(401/403), WAV and decoded MP3 TTS, STT round trip, /v1/models, /skill, and the
complete key revoke/restore/permanent-delete lifecycle.

## Demo

`demo/` holds **ChimpEcho**, a hold-to-talk parrot app (gtkmm-4 + PipeWire)
that round-trips your voice through the service — STT then TTS. See
[demo/README.md](demo/README.md).

## Build

Requires: GCC 13+ (C++23), CMake 3.20+, OpenSSL, SQLite3, and ffmpeg with
`libmp3lame`. CMake FetchContent obtains OmniNet from `leestripp/omninet.git`
at `main`; never patch the fetched checkout locally.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ln -sfn ../web build/web    # serve the WebUI from next to the binary
./build/chimpflow           # run from anywhere; db lands in the CWD
```

## Install (user-level service, no root)

```bash
bash install.sh
```

Builds and installs as a **systemd user service** running as you: binary +
WebUI to `~/.local/lib/chimpflow/`, data (sqlite + `ADMIN_KEY`) to
`~/.local/share/chimpflow/`. Enabled at boot via `loginctl enable-linger`
— starts without login, restarts on failure, logs to the user journal.
On a fresh database the binary generates a bootstrap admin key
(`chimpflow-bootstrap-admin`, scopes `admin`+`tts`+`stt`) and prints it
**once**; `install.sh` scrapes the journal and saves it to
`~/.local/share/chimpflow/ADMIN_KEY` (mode 600). Lose every admin key and the
only reset is deleting `data/chimpflow.db` (destructive) — full flow in
[docs/deploy.md](docs/deploy.md). Manage with
`systemctl --user {status,restart,stop} chimpflow` and
`journalctl --user -u chimpflow -f`.

## Run (dev, from the repo)

```bash
./build/chimpflow
```

On first start it creates `data/chimpflow.db` (created automatically) and prints
a bootstrap admin key
(**shown once** — save it). Then open http://127.0.0.1:8090/ and sign in.

The audio.cpp engine must be running on `127.0.0.1:8080` (see
`/projects/AI/ChimpFlow/engine` or your engine install).

## API

**Integrating an application?** Start with
[`docs/app-integration.md`](docs/app-integration.md) for the language-neutral
HTTP endpoint reference, JSON structures, audio responses, headers, and errors.

| Endpoint | Auth | Purpose |
|---|---|---|
| `GET /healthz` | none | liveness |
| `GET /v1/models` | any valid key | engine model list (proxied) |
| `GET /v1/voices?model=<id>` | any valid key | voices for the selected engine model; legacy unscoped URL lists `CHIMPFLOW_VOICES_DIR` WAV basenames |
| `POST /v1/audio/transcriptions` | `stt` scope | STT, multipart `file` forwarded to whisper.cpp (`{"text":"..."}`) |
| `GET /skill/` + `/skill/manifest.json` | none | agent guide: how an AI agent should use this API (markdown + JSON twin) |
| `POST /v1/audio/speech` | `tts` scope | Synchronous TTS with `response_format: "mp3"` (recommended) or `"wav"`; MP3 encoded locally by ffmpeg |
| `POST /v1/audio/speech/jobs` | `tts` scope | Accept the same JSON asynchronously → 202 + owner-bound job id/status URL; recommended for chapters |
| `GET /v1/audio/speech/jobs/<id>` | `tts` scope | Owner-bound status, chunk progress, timings, errors, and completed audio URL |
| `GET /v1/audio/speech/jobs/<id>/audio` | `tts` scope | Download the completed WAV/MP3 (409 until successful) |
| `DELETE /v1/audio/speech/jobs/<id>` | `tts` scope | Request cancellation; current engine chunk may finish |
| `GET /admin/keys` | `admin` | list keys (id, name, scopes, useCount, status) |
| `POST /admin/keys` | `admin` | create an agent key with `tts`/`stt` scopes only (default both) → returns `rawKey` once |
| `DELETE /admin/keys/<id>` | `admin` | revoke an agent key; bootstrap master returns 409 |
| `POST /admin/keys/<id>/restore` | `admin` | restore a revoked key |
| `DELETE /admin/keys/<id>/permanent` | `admin` | permanently delete a revoked key (409 if active/master, 404 if missing) |
| `GET /admin/engine/models` | `admin` | engine's model list (proxied) |
| `GET /admin/engine/stt` | `admin` | whisper.cpp reachability + served model (`{"reachable":false}`, never 502) |
| `GET /` | none | WebUI |

### Example

```bash
curl -X POST http://127.0.0.1:8090/v1/audio/speech \
  -H "Authorization: Bearer omn_sk_..." \
  -H "Content-Type: application/json" \
  -d '{"model":"kokoro-82m","input":"Hello world","voice":"af_heart","response_format":"mp3"}' \
  -o out.mp3
```

### Default model and voice compatibility

Model guide (query `/v1/models` for what each host actually has):

- **`kokoro-82m`** — default for everyday agents and small/phone-oriented deployments; approximately 212 MB in BF16.
- **`chatterbox`** — specialist choice for high-end narration, video voiceovers, and quality-critical work. Q8 is approximately 2.09 GB and needs substantially more runtime RAM/VRAM and compute. It uses reference-WAV voice presets.
- **`pocket-tts`** — legacy compatibility only; not recommended for new work because of intermittent garbled output.

Model file size is not total runtime memory usage.

Requests that omit `model` (or send an empty model) use **`kokoro-82m`**.
Explicit model ids are honored. Before synthesis, ChimpFlow checks the requested
voice against that model's catalog; an unknown voice is omitted so the engine
uses the model's configured default rather than failing an older application.
`X-ChimpFlow-Model` identifies the effective model, and
`X-ChimpFlow-Voice-Fallback` records the URL-encoded replaced voice id when fallback occurs.

### Long-form chapters and fair scheduling

Both speech endpoints split long text into paragraph/sentence chunks (about
1200 bytes), join all synthesized PCM, and produce one complete WAV or MP3.
`X-ChimpFlow-Text-Chunks` reports the chunk count. Input is limited to 131072
bytes and 512 chunks; joined WAV is capped at 256 MiB and MP3 at 64 MiB.

All requests share a bounded scheduler with one audio.cpp chunk in flight.
Jobs yield after each chunk, so a chapter cannot monopolize the engine ahead of
other agents' short requests. If all 32 default active slots are occupied, the
service returns **429 + `Retry-After: 1`** instead of silently dropping work.

Use the synchronous endpoint for short foreground speech. For chapters or any
work that might exceed a client timeout, use `POST /v1/audio/speech/jobs`, save
the returned id/status URL, poll with the same API key until terminal, then
download `audio_url`. The creating key alone can inspect, cancel, or download
the job; other keys receive 404. See [the client guide](docs/app-integration.md)
for exact JSON and examples.

Retained results default to one hour, 32 terminal jobs, and 256 MiB of audio.
They are **in memory**, not durable across restart. Download important audio
promptly; expired/evicted jobs return 404. Source text and synthesis callbacks
are released at the terminal transition, and neither text nor API keys are
written to lifecycle logs. Existing short synchronous clients need no changes.

## Security notes

- Binds **127.0.0.1** by default — change `serverConfig.address` to expose on LAN.
- Keys are stored as hashes; the raw key is returned exactly once at creation.
  Row IDs are only identifiers and cannot authenticate. Existing raw secrets
  cannot be recovered; create a replacement key if the original was lost.
  **Revoke** disables a key but keeps its record; **Restore** re-enables it;
  **Delete** permanently removes a revoked record after confirmation. Active keys
  cannot be permanently deleted. The bootstrap master cannot be revoked or deleted.
- The WebUI keeps the admin key in `localStorage` (localhost-only trade-off).

## Layout

```
src/main.cpp       service: auth, routes, engine proxy, bootstrap
src/speech_queue.* bounded fair scheduler and owner-bound job lifecycle
src/audio_format.* local WAV joining and WAV→MP3 conversion via ffmpeg
src/text_chunk.*   bounded paragraph/sentence/UTF-8 long-form splitting
web/index.html  self-contained admin SPA (no build step)
demo/           ChimpEcho hold-to-talk demo client (standalone CMake)
tests/          unit harness + live-service integration suite
docs/design.md  architecture, API design, invariants
docs/deploy.md  installation, units, updating, troubleshooting
resources/      static assets (banner, etc.)
data/           runtime state (sqlite db) — created on first run, gitignored
CMakeLists.txt     C++23 build; OmniNet via FetchContent
```

Design details live in [docs/design.md](docs/design.md); deployment (what runs where, first install, units, updating, troubleshooting) in [docs/deploy.md](docs/deploy.md).

## Roadmap

- ~~whisper.cpp STT route~~ done: `/v1/audio/transcriptions` via local whisper.cpp on :8081 (`ggml-tiny.en`)
- Model management in the WebUI (download/enable via audio.cpp GGUF registry)
- Rate limiting per key

## License

MIT — see [LICENSE](LICENSE). Copyright (c) 2026 Lee Stripp and daedalus.

## Podman container deployment (atomic/immutable hosts)

For atomic distros (AerynOS, Fedora Atomic, …) where host installs are
impractical, `container/` packages the gateway, the audio.cpp TTS engine,
**and** the whisper.cpp STT server into one rootless Podman image. Only the gateway port is published, loopback
only (`127.0.0.1:8090`).

```bash
bash container/build.sh          # refresh OmniNet + build localhost/chimpflow:latest

# one-time runtime data layout
mkdir -p ~/.local/share/chimpflow/{data,engine}
cp -a engine/. ~/.local/share/chimpflow/engine/        # binary, ggml libs, models, voices
# create ~/.local/share/chimpflow/engine/server.container.json from engine/server.json:
#   backend "cpu", and rewrite every /projects/AI/ChimpFlow/engine prefix to /opt/chimpflow/engine

cp container/chimpflow.container ~/.config/containers/systemd/
loginctl enable-linger "$USER"   # start at boot without login
systemctl --user daemon-reload
systemctl --user start chimpflow
journalctl --user -u chimpflow | grep omn_sk_   # bootstrap master key (shown once)
```

Save the bootstrap key as `~/.local/share/chimpflow/ADMIN_KEY` (mode 600) — it
cannot be recovered otherwise. The db lives in the mounted
`~/.local/share/chimpflow/data` volume; models/voices stay on the host and are
mounted read-only from `~/.local/share/chimpflow/engine`, so image rebuilds
never re-download gigabytes.

Notes:
- The runtime image needs `espeak-ng` (Kokoro phonemization) — without it the
  engine answers HTTP 500 "Could not load eSpeak-ng" on every TTS request.
- STT (whisper.cpp) is containerized since 2026-11-18 (§STT): the image builds
  `whisper-server` v1.9.5 and bakes `ggml-tiny.en.bin` at
  `/opt/chimpflow/whisper/`; the entrypoint starts it on 127.0.0.1:8081 before
  the gateway. Override the model with `CHIMPFLOW_STT_MODEL` (gateway and
  entrypoint read the same var — bake the matching `.bin` into the image).
- Resource limits live in the quadlet (`PodmanArgs=--cpus=6 --memory=6g`).
