#!/usr/bin/env python3
"""Hermetic HTTP integration test for ChimpFlow's speech scheduler/job API."""

import argparse
import concurrent.futures
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import urllib.error
import urllib.request
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def call(port, method, path, key=None, payload=None, timeout=30):
    headers = {}
    data = None
    if key:
        headers["Authorization"] = f"Bearer {key}"
    if payload is not None:
        data = json.dumps(payload).encode()
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(
        f"http://127.0.0.1:{port}{path}", data=data, headers=headers, method=method
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status, dict(response.headers), response.read()
    except urllib.error.HTTPError as error:
        return error.code, dict(error.headers), error.read()


def json_call(*args, **kwargs):
    status, headers, body = call(*args, **kwargs)
    try:
        parsed = json.loads(body)
    except (ValueError, UnicodeDecodeError) as error:
        raise AssertionError(
            f"{args[0]} {args[1]} returned HTTP {status}, non-JSON body {body[:200]!r}"
        ) from error
    return status, headers, parsed


def make_wav(text):
    # Valid deterministic PCM16/24 kHz mono, long enough for ffmpeg to encode.
    digest = hashlib.sha256(text.encode()).digest()
    samples = bytearray()
    for index in range(480):
        value = ((digest[index % len(digest)] * 31 + index * 17) % 16000) - 8000
        samples.extend(struct.pack("<h", value))
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(24000)
        wav.writeframes(samples)
    return output.getvalue()


class EngineState:
    def __init__(self):
        self.lock = threading.Lock()
        self.active = 0
        self.max_active = 0
        self.inputs = []


class EngineHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def reply(self, status, body, content_type="application/json"):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/__stats":
            with self.server.state.lock:
                body = json.dumps({
                    "active": self.server.state.active,
                    "max_active": self.server.state.max_active,
                    "inputs": self.server.state.inputs,
                })
            self.reply(200, body)
            return
        if self.path.startswith("/v1/audio/voices?"):
            self.reply(200, json.dumps({"voices": ["af_heart"]}))
            return
        self.reply(404, '{"error":"not found"}')

    def do_POST(self):
        if self.path != "/v1/audio/speech":
            self.reply(404, '{"error":"not found"}')
            return
        length = int(self.headers.get("Content-Length", "0"))
        try:
            request = json.loads(self.rfile.read(length))
            text = request.get("input", "")
            delay = float(request.get("test_delay_ms", 0)) / 1000.0
        except (ValueError, TypeError) as error:
            self.reply(400, json.dumps({"error": str(error)}))
            return
        with self.server.state.lock:
            self.server.state.active += 1
            self.server.state.max_active = max(
                self.server.state.max_active, self.server.state.active
            )
            self.server.state.inputs.append(text)
        try:
            if delay:
                time.sleep(delay)
            if "FAIL_ENGINE" in text:
                self.reply(500, '{"error":"synthetic engine failure"}')
            elif "BAD_WAV" in text:
                self.reply(200, b"not a wave file", "audio/wav")
            else:
                self.reply(200, make_wav(text), "audio/wav")
        finally:
            with self.server.state.lock:
                self.server.state.active -= 1


def engine_stats(port):
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/__stats", timeout=2) as response:
        return json.load(response)


def wait_job(port, key, job_id, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        status, _, job = json_call(port, "GET", f"/v1/audio/speech/jobs/{job_id}", key)
        assert status == 200, (status, job)
        if job["status"] in {"succeeded", "failed", "cancelled"}:
            return job
        time.sleep(0.02)
    raise AssertionError(f"job {job_id} did not finish: {job}; engine={engine_stats(ENGINE_PORT)}")


def check_audio(body, extension, tempdir):
    path = Path(tempdir) / f"check-{time.time_ns()}.{extension}"
    path.write_bytes(body)
    try:
        result = subprocess.run(
            ["ffprobe", "-v", "error", "-show_entries", "format=format_name,duration",
             "-of", "json", str(path)],
            check=True, capture_output=True, text=True, timeout=10,
        )
        parsed = json.loads(result.stdout)
        expected = "mp3" if extension == "mp3" else "wav"
        assert expected in parsed["format"]["format_name"], parsed
        assert float(parsed["format"]["duration"]) > 0, parsed
        if extension == "wav":
            with wave.open(str(path), "rb") as wav:
                assert wav.getnchannels() == 1
                assert wav.getframerate() == 24000
                assert wav.getnframes() > 0
    finally:
        path.unlink(missing_ok=True)


def create_key(port, master, name, scopes):
    status, _, body = json_call(
        port, "POST", "/admin/keys", master, {"name": name, "scopes": scopes}
    )
    assert status == 201, (status, body)
    return body["rawKey"]


def submit_job(port, key, text, response_format="wav", delay=0):
    status, headers, body = json_call(
        port, "POST", "/v1/audio/speech/jobs", key,
        {"model": "fake", "input": text, "voice": "af_heart",
         "response_format": response_format, "test_delay_ms": delay},
    )
    assert status == 202, (status, body)
    assert body["id"].startswith("cf_")
    assert headers.get("X-ChimpFlow-Request-Id") == body["id"]
    assert headers.get("Location") == f"/v1/audio/speech/jobs/{body['id']}"
    return body


def run(binary, ffmpeg):
    global ENGINE_PORT
    assert shutil.which("ffprobe"), "ffprobe is required for audio verification"
    ENGINE_PORT = free_port()
    gateway_port = free_port()
    engine = ThreadingHTTPServer(("127.0.0.1", ENGINE_PORT), EngineHandler)
    engine.daemon_threads = True
    engine.state = EngineState()
    engine_thread = threading.Thread(target=engine.serve_forever, daemon=True)
    engine_thread.start()

    with tempfile.TemporaryDirectory(prefix="chimpflow-api-test-") as tempdir:
        log_path = Path(tempdir) / "gateway.log"
        env = os.environ.copy()
        env.update({
            "CHIMPFLOW_LISTEN_HOST": "127.0.0.1",
            "CHIMPFLOW_LISTEN_PORT": str(gateway_port),
            "CHIMPFLOW_ENGINE_URL": f"http://127.0.0.1:{ENGINE_PORT}",
            "CHIMPFLOW_FFMPEG": ffmpeg,
            "CHIMPFLOW_ENGINE_TIMEOUT_SECONDS": "30",
            "CHIMPFLOW_MAX_ACTIVE_SPEECH": "2",
            "CHIMPFLOW_MAX_RETAINED_SPEECH_JOBS": "16",
            "CHIMPFLOW_MAX_RETAINED_AUDIO_BYTES": "8388608",
            "CHIMPFLOW_SPEECH_JOB_RETENTION_SECONDS": "1",
        })
        with log_path.open("w+") as log:
            process = subprocess.Popen(
                [binary], cwd=tempdir, env=env, stdout=log, stderr=subprocess.STDOUT,
            )
            try:
                deadline = time.monotonic() + 10
                master = None
                while time.monotonic() < deadline:
                    if process.poll() is not None:
                        log.flush()
                        raise AssertionError(
                            f"gateway exited {process.returncode}:\n{log_path.read_text()}"
                        )
                    try:
                        status, _, _ = call(gateway_port, "GET", "/healthz", timeout=0.2)
                        if status == 200:
                            log.flush()
                            match = re.search(r"omn_sk_[A-Za-z0-9_-]+", log_path.read_text())
                            if match:
                                master = match.group(0)
                                break
                    except (OSError, urllib.error.URLError):
                        pass
                    time.sleep(0.05)
                assert master, f"gateway did not become ready:\n{log_path.read_text()}"

                key_a = create_key(gateway_port, master, "owner-a", ["tts"])
                key_b = create_key(gateway_port, master, "owner-b", ["tts"])
                stt_only = create_key(gateway_port, master, "stt-only", ["stt"])

                status, _, _ = call(gateway_port, "POST", "/v1/audio/speech", payload={})
                assert status == 401
                status, _, _ = call(gateway_port, "POST", "/v1/audio/speech", stt_only, {})
                assert status == 403

                status, headers, wav = call(
                    gateway_port, "POST", "/v1/audio/speech", key_a,
                    {"model": "fake", "input": "SYNC-PRIVATE compatibility request",
                     "voice": "af_heart", "response_format": "wav"},
                )
                assert status == 200 and wav.startswith(b"RIFF"), (status, wav[:100])
                assert headers["Content-Type"] == "audio/wav"
                assert headers["X-ChimpFlow-Text-Chunks"] == "1"
                assert headers["X-ChimpFlow-Request-Id"].startswith("cf_")
                check_audio(wav, "wav", tempdir)

                status, headers, mp3 = call(
                    gateway_port, "POST", "/v1/audio/speech", key_a,
                    {"model": "fake", "input": "synchronous MP3 compatibility",
                     "voice": "af_heart", "response_format": "mp3"},
                )
                assert status == 200 and headers["Content-Type"] == "audio/mpeg"
                check_audio(mp3, "mp3", tempdir)

                private_long = "OWNER-PRIVATE must not appear in gateway logs. " * 85
                submitted = submit_job(gateway_port, key_a, private_long, "mp3", 120)
                job_id = submitted["id"]
                for method, suffix in (("GET", ""), ("GET", "/audio"), ("DELETE", "")):
                    status, _, _ = call(
                        gateway_port, method, f"/v1/audio/speech/jobs/{job_id}{suffix}", key_b
                    )
                    assert status == 404, (method, suffix, status)
                status, _, _ = call(gateway_port, "GET", f"/v1/audio/speech/jobs/{job_id}/audio", key_a)
                assert status in (200, 409)  # Depends on whether the fast test job has finished.
                completed = wait_job(gateway_port, key_a, job_id)
                assert completed["status"] == "succeeded", completed
                assert completed["chunks_total"] > 1, completed
                assert completed["chunks_completed"] == completed["chunks_total"]
                assert completed["audio_bytes"] > 0
                status, headers, mp3 = call(
                    gateway_port, "GET", f"/v1/audio/speech/jobs/{job_id}/audio", key_a
                )
                assert status == 200 and headers["Content-Type"] == "audio/mpeg"
                assert len(mp3) == completed["audio_bytes"]
                check_audio(mp3, "mp3", tempdir)

                status, headers, error = json_call(
                    gateway_port, "POST", "/v1/audio/speech", key_a,
                    {"input": "FAIL_ENGINE", "response_format": "wav"},
                )
                assert status == 500 and error["error"] == "synthetic engine failure", (status, error)
                assert headers["X-ChimpFlow-Request-Id"].startswith("cf_")
                failed = submit_job(gateway_port, key_a, "FAIL_ENGINE")
                failed = wait_job(gateway_port, key_a, failed["id"])
                assert failed["status"] == "failed" and failed["error_http_status"] == 500, failed
                malformed = submit_job(gateway_port, key_a, "BAD_WAV")
                malformed = wait_job(gateway_port, key_a, malformed["id"])
                assert malformed["status"] == "failed" and malformed["error_http_status"] == 502

                before = len(engine_stats(ENGINE_PORT)["inputs"])
                fairness_long = "FAIRNESS-PRIVATE long chunk. " * 180
                long_job = submit_job(gateway_port, key_a, fairness_long, delay=150)
                time.sleep(0.02)
                short_job = submit_job(gateway_port, key_a, "short interactive request", delay=150)
                short_done = wait_job(gateway_port, key_a, short_job["id"])
                long_done = wait_job(gateway_port, key_a, long_job["id"])
                assert short_done["status"] == long_done["status"] == "succeeded"
                inputs = engine_stats(ENGINE_PORT)["inputs"][before:]
                assert inputs[1] == "short interactive request", inputs[:4]
                assert inputs[0].startswith("FAIRNESS-PRIVATE"), inputs[:3]
                assert inputs[2].startswith("FAIRNESS-PRIVATE"), inputs[:3]
                status, _, long_wav = call(
                    gateway_port, "GET", f"/v1/audio/speech/jobs/{long_job['id']}/audio", key_a
                )
                assert status == 200
                check_audio(long_wav, "wav", tempdir)

                before_cancel = len(engine_stats(ENGINE_PORT)["inputs"])
                cancel_text = "CANCEL-PRIVATE chunk. " * 180
                cancelling = submit_job(gateway_port, key_a, cancel_text, delay=350)
                deadline = time.monotonic() + 3
                while engine_stats(ENGINE_PORT)["active"] == 0 and time.monotonic() < deadline:
                    time.sleep(0.01)
                assert engine_stats(ENGINE_PORT)["active"] == 1
                status, _, cancelling_status = json_call(
                    gateway_port, "DELETE", f"/v1/audio/speech/jobs/{cancelling['id']}", key_a
                )
                assert status == 202 and cancelling_status["cancel_requested"] is True
                cancelled = wait_job(gateway_port, key_a, cancelling["id"])
                assert cancelled["status"] == "cancelled", cancelled
                calls = len(engine_stats(ENGINE_PORT)["inputs"]) - before_cancel
                assert calls < cancelled["chunks_total"], (calls, cancelled)

                # Many independent callers retry explicit 429 backpressure while
                # two multi-chunk summaries occupy the two active slots.
                summaries = [
                    submit_job(gateway_port, key_a, (f"STRESS-SUMMARY-{n} unique sentence. " * 90), delay=25)
                    for n in range(2)
                ]
                def stress_caller(index):
                    request_id = None
                    deadline = time.monotonic() + 20
                    while time.monotonic() < deadline:
                        status, headers, body = call(
                            gateway_port, "POST", "/v1/audio/speech", key_a,
                            {"input": f"STRESS-UNIQUE-{index}", "response_format": "wav",
                             "test_delay_ms": 25}, timeout=25,
                        )
                        if status == 429:
                            time.sleep(0.02)
                            continue
                        assert status == 200 and body.startswith(b"RIFF"), (index, status, body[:100])
                        request_id = headers.get("X-ChimpFlow-Request-Id")
                        assert request_id and request_id.startswith("cf_")
                        check_audio(body, "wav", tempdir)
                        return request_id, len(body)
                    raise AssertionError(f"stress caller {index} remained backpressured")

                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                    stress_results = list(pool.map(stress_caller, range(8)))
                assert len({result[0] for result in stress_results}) == 8
                assert all(result[1] > 44 for result in stress_results)
                for summary in summaries:
                    assert wait_job(gateway_port, key_a, summary["id"])["status"] == "succeeded"

                # Both slots stay occupied long enough to prove explicit backpressure.
                first = submit_job(gateway_port, key_a, "saturation one", delay=700)
                second = submit_job(gateway_port, key_a, "saturation two", delay=700)
                status, headers, saturated = json_call(
                    gateway_port, "POST", "/v1/audio/speech/jobs", key_a,
                    {"input": "must be rejected", "response_format": "wav"},
                )
                assert status == 429 and headers["Retry-After"] == "1", (status, saturated)
                for job in (first, second):
                    call(gateway_port, "DELETE", f"/v1/audio/speech/jobs/{job['id']}", key_a)
                    assert wait_job(gateway_port, key_a, job["id"])["status"] == "cancelled"

                expiring = submit_job(gateway_port, key_a, "short retention check")
                expiring_id = expiring["id"]
                assert wait_job(gateway_port, key_a, expiring_id)["status"] == "succeeded"
                time.sleep(1.1)
                status, _, _ = call(gateway_port, "GET", f"/v1/audio/speech/jobs/{expiring_id}", key_a)
                assert status == 404, status
                status, _, _ = call(gateway_port, "DELETE", f"/v1/audio/speech/jobs/{expiring_id}", key_a)
                assert status == 404, status

                status, _, manifest = json_call(gateway_port, "GET", "/skill/manifest.json")
                assert status == 200
                paths = {endpoint["path"] for endpoint in manifest["endpoints"]}
                assert "/v1/audio/speech/jobs" in paths
                assert "/v1/audio/speech/jobs/{id}/audio" in paths
                assert manifest["long_form_tts"]["recommended_endpoint"] == "/v1/audio/speech/jobs"
                assert "@" not in manifest["version"]
                status, _, health = json_call(gateway_port, "GET", "/healthz")
                assert status == 200 and health["version"] == manifest["version"]

                stats = engine_stats(ENGINE_PORT)
                assert stats["max_active"] == 1, stats["max_active"]
                log.flush()
                log_text = log_path.read_text()
                assert "OWNER-PRIVATE" not in log_text
                assert "FAIRNESS-PRIVATE" not in log_text
                assert "CANCEL-PRIVATE" not in log_text
                assert f"event=accepted id={job_id}" in log_text
                assert f"event=succeeded id={job_id}" in log_text
                print("PASS speech HTTP API: auth, sync WAV/MP3, async jobs, fairness, cancellation, saturation, retention")
                print(f"PASS fake engine max concurrent synthesis calls: {stats['max_active']}")
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
                if process.returncode not in (0, -15):
                    print(log_path.read_text())
    engine.shutdown()
    engine.server_close()
    engine_thread.join(timeout=5)
    assert not engine_thread.is_alive()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "/usr/bin/ffmpeg")
    args = parser.parse_args()
    run(str(Path(args.binary).resolve()), args.ffmpeg)
