# ChimpFlow — Design

Design document for the ChimpFlow voice service and the ChimpEcho demo.
Audience: future maintainers and coding agents. For the living API guide
served to AI agents at runtime, see `/skill/`; for build/deploy commands and
the hard-won-facts list, see [AGENTS.md](../AGENTS.md).

## Goals

- **Fully local voice for Linux** — TTS and STT with zero cloud dependency;
  the only network use is the one-time download of model files.
- **OpenAI-compatible surface** so existing clients (and AI agents) "just work".
- **One auth gate** — scoped API keys in front of engines that have none.
- **Boring operations** — user-level systemd or rootless Podman, sqlite, no root host install.

Non-goals: general model serving, multi-user tenancy, non-localhost exposure
by default, GPU/engine orchestration (engines are companions we expect to be
already running).

## System architecture

```
 clients (curl, demo apps, agents)
        │  HTTP + Bearer key
        ▼
 ┌─────────────────────────────┐        ┌─▶ audio.cpp server :8080 ─▶ PocketTTS (Vulkan)   TTS
 │  ChimpFlow :8090 (OmniNet)  │─proxy──┤
 │  auth · scopes · keys       │        └─▶ whisper.cpp :8081 ──────▶ ggml-tiny.en        STT
 │  fair TTS queue · jobs      │
 │  sqlite · WebUI · /skill    │
 └─────────────────────────────┘
```

ChimpFlow is deliberately **a gateway with small format adapters**. STT bodies
pass through untouched. audio.cpp ignores `response_format: "mp3"` and always
emits WAV, so `src/audio_format.cpp` converts successful WAV responses to real
MP3 with local ffmpeg. `src/text_chunk.cpp` splits long-form input at paragraph,
sentence, word, and UTF-8-safe boundaries. `SpeechQueue` permits one engine
chunk in flight, yields between chunks for round-robin fairness, and bounds
active/retained work. `WavJoiner` combines the PCM into one response. Engine
error status/body are preserved; no inference runs in ChimpFlow.

Companions (expected to be running, started independently):

| Companion | Address | Role | Run by |
|---|---|---|---|
| audio.cpp server | `127.0.0.1:8080` | TTS (PocketTTS, Vulkan) | see `/projects/AI/ChimpFlow/engine` |
| whisper.cpp server | `127.0.0.1:8081` | STT (`ggml-tiny.en`) | systemd user unit `chimpflow-whisper.service` |

The whisper model has a single source: `CHIMPFLOW_STT_MODEL` in
`chimpflow.env` (compiled default `kSttModel`) feeds both the whisper unit's
`--model` and the status route — whisper-server exposes no model-listing
endpoint.

## Components

### ChimpFlow service (`src/main.cpp` + `src/speech_queue.cpp` + format/chunk helpers)

Routes, authentication, key administration, and engine proxying live in
`main.cpp`; the bounded ffmpeg process/temp-file adapter lives in
`audio_format.cpp`:

- **Routes** — OmniNet `Server` with per-route lambdas; two helper closures
  (`bearerToken`, `requireAdmin`) keep auth checks uniform.
- **Key store** — OmniNet `Token::ApiKeyStore` over sqlite: keys are
  `omn_sk_<hex>_<secret>`, stored sha-hashed, raw value returned exactly once
  at creation. Scopes: `admin`, `tts`, `stt`. Per-key use counts, revocation,
  expiry support.
- **Speech scheduler** — synchronous and asynchronous routes both submit to
  `SpeechQueue`. Its single worker prevents ChimpFlow-induced model contention
  and round-robin yields after each chunk. Active jobs default to 32; excess
  requests receive 429. Async jobs have unguessable ids and owner-key binding,
  condition-variable wakeup, cancellation, and bounded in-memory retention
  (one hour, 32 terminal jobs, 256 MiB audio by default). Terminal jobs release
  source chunks and synthesis callbacks. Shutdown wakes waiters and joins the
  worker; no detached threads.
- **Engine proxy** — each `/v1/*` route validates the key + scope, then
  forwards to the engine. TTS accepts `mp3` (recommended) or `wav`; valid text
  is split into at most 512 chunks of about 1200 bytes, with a 131072-byte input
  cap. Each engine response must be PCM16 WAV with a consistent format; joined
  WAV is capped at 256 MiB and MP3 at 64 MiB. MP3 requests encode the joined WAV
  locally. Errors: 400 for invalid input/format, 413 for excessive input, and
  502 when an engine, WAV assembly, or encoder fails.
- **`/skill/`** — markdown guide + `manifest.json` twin generated from the
  same constants (`kSkillMd`/`kSkillManifest`). **Invariant:** whenever a
  route changes, update these too — the runtime guide must never drift.
- **WebUI** — `web/index.html`, a self-contained vanilla-JS SPA (no build
  step), served from the directory next to the binary (resolved via
  `/proc/self/exe`).

### WebUI

Three tabs: **Keys**, **TTS**, and **Status**. The Keys tab requires the
bootstrap master (`admin` scope), creates standard `tts`+`stt` agent keys,
shows each secret once, and generates copyable agent instructions that prefer
MP3. Agent rows expose **Revoke** when active and **Restore** plus confirmed
**Delete** when revoked. The bootstrap master is marked and protected from
revoke/delete; `admin` cannot be granted to generated agent keys.

The TTS tab loads speech models from `/v1/models`, then loads the selected
model's voices from `/v1/voices?model=<id>`. Changing models reloads the voice
list, and synthesis uses both selected ids. Kokoro is the preferred model when
available; API requests without a model also default to `kokoro-82m`. Unknown
voice ids fall back to the selected model's engine-configured default, with the
effective model and fallback exposed through response headers. The page defaults
to **MP3 (recommended)**, also offers WAV, and provides playback and download. A 360px chapter editor and
long-form notice explain automatic splitting/joining; autoplay remains enabled
and starts only after the complete file is ready. Status has one full card per
engine (`audio.cpp` and `whisper.cpp`) with endpoint, reachability, and model.
The header badge reads the release version from `/skill/manifest.json`;
CMake derives that version from the latest semantic Git tag, so the tag is the
single version source. `index.html` is served with `Cache-Control: no-cache`. The master key lives in `localStorage`
(localhost-only trade-off). Clipboard actions cover the one-time secret and
agent instructions; existing secrets are never reconstructed and there is no
Copy ID.

### ChimpEcho demo (`demo/`)

Hold-to-talk parrot: PipeWire mic → WAV → STT → TTS → PipeWire speaker.
Separate from the service on purpose — it is a *client*, proving the API from
the outside. Thread model:

- **GTK main thread** owns all widgets; never blocks on the network.
- **PipeWire thread loops** (one per stream) run the audio callbacks.
- **One `std::jthread` worker** per echo cycle runs STT→TTS HTTP with hard
  timeouts (3 s connect / 45 s request); the result marshals back through a
  `Glib::Dispatcher` (gives happens-before visibility).
- **Logging** to stderr, flushed per line (`CHIMPECHO_LOG` mirrors to a file);
  the log is the first diagnostic stop.

Audio helpers (`demo/src/wav.h`, header-only, shared with the unit tests):
canonical RIFF/WAVE writer (`makeWav16`), a strict PCM parser (16/24/32-bit,
sign extension, odd-chunk padding), and multipart body framing.

## API design

| Route | Auth | Behaviour |
|---|---|---|
| `GET /healthz` | none | liveness |
| `GET /` | none | WebUI |
| `GET /skill/`, `/skill/manifest.json` | none | agent guide (markdown + JSON twin) |
| `GET /v1/models` | any valid key | audio.cpp model/voice list, proxied |
| `POST /v1/audio/speech` | `tts` scope | Synchronous `mp3` (recommended) or `wav` through the shared scheduler |
| `POST /v1/audio/speech/jobs` | `tts` scope | Same JSON, 202 owner-bound async job; recommended for chapters |
| `GET /v1/audio/speech/jobs/<id>` | `tts` scope | Owner-only status/progress/timings/error/audio URL |
| `GET /v1/audio/speech/jobs/<id>/audio` | `tts` scope | Owner-only completed audio; 409 until success |
| `DELETE /v1/audio/speech/jobs/<id>` | `tts` scope | Owner-only cooperative cancellation |
| `POST /v1/audio/transcriptions` | `stt` scope | multipart proxied to whisper.cpp `/inference` |
| `GET /admin/keys` | `admin` | list keys (id, name, scopes, useCount, status) |
| `POST /admin/keys` | `admin` | create agent key (`tts`/`stt` only, default both); returns `rawKey` once |
| `DELETE /admin/keys/<id>` | `admin` | revoke; master protected |
| `POST /admin/keys/<id>/restore` | `admin` | restore a revoked key |
| `DELETE /admin/keys/<id>/permanent` | `admin` | permanently delete a revoked row (409 active/master, 404 missing) |
| `GET /admin/engine/models` | `admin` | audio.cpp models, proxied |
| `GET /admin/engine/stt` | `admin` | whisper.cpp health probe + served model (env `CHIMPFLOW_STT_MODEL`); reports `{"reachable":false}` instead of 502 so the UI can render it |

Design choices:

- **Scope checks live in the gateway**, not the engines — engines stay
  unmodified and unauthenticated on localhost.
- **`/v1/models` is deliberately not admin-gated** — clients need model/voice
  names to form valid requests; it lists nothing sensitive.
- **`/admin/engine/stt` never 502s**: an admin status probe that errors when
  the subject is down is useless for showing status.
- Multipart STT bodies pass through untouched (the gateway's 24 MB body limit
  applies), so any format whisper.cpp accepts (wav/mp3/ogg…) works.

## Request flows

**TTS** — client → synchronous speech or async job route → key+`tts` scope →
validate/prepare chunks → shared fair `SpeechQueue` → one audio.cpp chunk at a
time → joined WAV or local ffmpeg MP3. Synchronous requests wait and return the
same audio shapes as before. Async responses return 202 immediately; the owner
reads status and later downloads the retained result. Engine/encoder error
categories are preserved instead of flattening every failure into “unreachable”.

**STT** — client → `POST /v1/audio/transcriptions` (multipart `file`) →
key+`stt` scope → forward to whisper.cpp `/inference` → JSON `{"text"}` back.
502 if whisper is down.

**Key lifecycle** — bootstrap admin key is printed once on a fresh db and
saved to `ADMIN_KEY` (mode 600); there is no recovery — losing every admin
key means deleting the db (destructive). Created keys return their raw value
exactly once; only the sha hash is stored. Revoke is reversible through
Restore; permanent deletion requires revoked state. The bootstrap master
cannot be revoked or deleted.

## Data & configuration

- sqlite db in the service CWD (`data/chimpflow.db` dev,
  `~/.local/share/chimpflow/` installed) — hashed keys only.
- Engine addresses, STT model, and scheduler limits are env-driven in
  `chimpflow.env`; compile-time constants are defaults. See `docs/deploy.md`
  for `CHIMPFLOW_ENGINE_TIMEOUT_SECONDS`, active/retained job limits, audio
  retention bytes, and retention seconds. localhost is the deployment target.
- Demo configuration is env-based: `CHIMPFLOW_URL`, `CHIMPFLOW_KEY`
  (default: read `~/.local/share/chimpflow/ADMIN_KEY`), `CHIMPFLOW_VOICE`.
- The demo key needs **both** `stt` and `tts` scopes.

## Deployment

`install.sh` — user-level, no root: binary + WebUI to `~/.local/lib/chimpflow/`,
data + `ADMIN_KEY` to `~/.local/share/chimpflow/`, systemd user unit with
restart-on-failure, `loginctl enable-linger` for boot-time start. Dev runs
straight from `build/` with a `build/web → ../web` symlink. The WebUI is
served from next to the binary, so the installed copy must be refreshed by
re-running `install.sh` after web changes.

## Testing

- **Unit** (`ctest -L unit`, always runs): the zero-dependency harness in
  `tests/test_util.h` covers `demo/src/wav.h` — WAV round-trip, 16/24/32-bit
  parsing, sign extension, odd-chunk padding, rejection cases, multipart
  framing. `tests/test_audio_format.cpp` runs real ffmpeg MP3 encoding and
  checks empty/invalid input and missing-encoder errors.
- **Integration** (`ctest -L integration`, skips cleanly if the service is
  down): `tests/integration.sh` — auth gates (401/403), WAV and ffprobe-validated
  MP3, **STT round trip**, model lists, `/skill` docs, engine status, agent-scope
  restrictions, master protection, and revoke/restore/permanent-delete.
- **Concurrency repros**: audio teardown/drain bugs were proven with tiny
  extracted-struct harnesses run under `timeout` (`/tmp/pw_repro*.cpp`
  pattern) — no GUI clicking required. See invariants below.

## Security model

- Binds `127.0.0.1`; change `serverConfig.address` deliberately to expose.
- Keys hashed at rest; raw shown once; per-key use counting; revocation.
- WebUI admin key in `localStorage` — acceptable only because the origin is
  localhost.
- Engines are unauthenticated localhost services — anything on the machine
  can talk to them directly; ChimpFlow adds the gate for remote clients
  should you ever bind a LAN address.

## Invariants & known pitfalls

- `/skill` guide + manifest must be updated with any route change.
- `CHIMPFLOW_STT_MODEL` in `chimpflow.env` must stay the model the whisper unit
  actually serves — it drives both the unit's `--model` and the status page
  (compiled default `kSttModel`).
- WebUI changes require re-running `install.sh` to reach the served copy.
- **The Git tag is the only release version.** CMake reads the latest semantic
  tag and compiles it into health/skill metadata; the WebUI badge reads that
  manifest. Never restore independent hardcoded CMake, skill, or UI versions.
  Archive/container builds pass the tag through `CHIMPFLOW_VERSION` because
  they have no `.git` metadata. The badge + `no-cache` exist because heuristic
  browser caching showed a user a pre-fix page for hours while `curl` proved
  the server was correct. Verify UI complaints at three layers: served bytes
  (`curl`), a
  fresh-browser render, and the request log
  (`journalctl --user -u chimpflow | grep "succeeded - path"`) showing whether
  the browser even re-fetched.
- **Status tab = one card per engine, named for the binary** (`audio.cpp` /
  `whisper.cpp`) with role, endpoint, and model. Vague headings ("Engine
  models") read as ambiguous — name things so a first-time user knows exactly
  what is running on the machine.
- **PipeWire:** never call `pw_thread_loop_stop()` while holding
  `pw_thread_loop_lock()` — join-vs-lock deadlock (froze the demo UI).
  Order: lock → `pw_stream_destroy` → unlock → stop. Full list in
  [AGENTS.md](../AGENTS.md) "Hard-won facts".
- **State latches on reused objects must be re-armed** (`Playback::notified`
  was a one-shot that broke the second echo cycle) — reset per-cycle state in
  `start()`, not just in the constructor.
- One-shot HTTP diagnostics: log to stderr with per-line flush; a wedged UI's
  last log line should name the phase.

## Roadmap

- Model management in the WebUI (download/enable via audio.cpp GGUF registry)
- Rate limiting per key
- See [Plan.md](../Plan.md) for the engine-selection research history
  (audio.cpp chosen; all alternatives rejected with reasons).
