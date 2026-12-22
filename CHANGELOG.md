# Changelog

All notable changes are listed here. The project follows [Semantic Versioning](https://semver.org); versions
before 1.0 may change the API and ABI between minor releases.

## [Unreleased]

### Added
- The web UI can change the system prompt during a session: `llamacpp_voice_bot`, `ovms_voice_bot` and
  `vision_voice_bot` accept the RTVI client message `set-system-prompt`.
- `FrameProcessorOptions::keep_latest` makes a slow stage skip to the newest frame instead of building an ever-growing
  backlog; `droppable_video()` selects camera frames, never one that answers an image request. `vision_voice_bot` uses it.
- `example_vision_bench` times the per-frame steps of a vision bot (copy, clone, JPEG encode, resize) at 640x480 and 1080p.
- `vision_voice_bot` streams its camera frames, with an optional object detector's boxes drawn on them, as MJPEG on port 7861,
  and the web UI shows them in a camera panel. `CAMERA=clip.mp4` (a looping file) makes a repeatable demo.
- `vision_voice_bot` speaks up on its own: say "tell me when someone walks in", "let me know when the laptop is gone" or "warn me
  if there are more than 3 chairs" and it announces it when the detector sees it (appear, disappear, count rules).
- `VideoCaptureOptions::loop` restarts a file or image sequence when it ends, for a demo that should not stop.
- Raspberry Pi setup in `scripts/pi/`: `docker/Dockerfile.llamacpp-bot` (CPU bot image for a Pi 4/5), Piper text to speech behind an
  OpenAI-style server, systemd user services for it and the web UI, and a run script. See `scripts/pi/README.md`.
- `logger::set_sink`: send log messages to a host's logger instead of stderr (for example to redact or route
  them). Once it returns, the previous sink is not running, so a host can clear it before tearing down.

### Changed
- `OpenAILLMOptions`, `OpenAITTSOptions`, `AnthropicLLMOptions` and `GeminiLLMOptions` have `stream_idle_timeout_secs` (120 by
  default): how long a streamed reply may go silent before the call fails.
- `vision_voice_bot` encodes each camera frame as JPEG once and shares it between the stream, the detector and the model
  (it was three encodes), and no longer draws the boxes itself: the web UI draws them from the new `/detections.json`
  on the stream port. Resizing an output image no longer makes two extra copies of its pixels.
- `ovms_voice_bot` is used with the web UI in `web/`, including its system-prompt panel; its `client.html` page is removed.

### Fixed
- `HttpClient::request`, `stream` and `post_multipart` retry twice (0.25 s, then 0.5 s) after a failed connection or a 429,
  500, 502, 503 or 504 answer. A timeout is never retried, nor a stream that has already delivered data. Pass `retries = 0`
  to turn it off. A `Retry-After` of up to 5 s sets the wait; a longer one gives up at once, and `HttpError::retry_after_secs()`
  reports it.
- `HttpClient` and `WebsocketClient` refuse to send an API key (an `Authorization` or `*-key` header) over `http://` or `ws://`
  to a public host, and throw `InsecureUrlError`. `localhost`, loopback, private addresses and single-label names such as a
  compose service still work.
- HTTP calls no longer hang on a server that stops answering: the timeout used to cover only connecting. It now
  bounds the whole exchange for `HttpClient::request`, and each wait (120 s) for `HttpClient::stream`.
- `LLMUpdateSettingsFrame` applies `system_instruction`; it was silently ignored.
- `logger::set_level` is safe to call while other threads log (the level is now atomic).

## [0.1.0]

First public release: a C++20 port of [Pipecat](https://github.com/pipecat-ai/pipecat) (core parity target:
Python 1.17.0). The API and ABI may change between minor versions until 1.0.

### Core
- Frames, `FrameProcessor`, `Pipeline`, `ParallelPipeline`, bus, `PipelineWorker` and `WorkerRunner`, on Boost.Asio coroutines.
- LLM context and aggregators, user turn strategies, interruptions, VAD, and function calling (parallel and
  async calls, cancellation, timeouts). `ServiceSwitcher` with failover; WebSocket reconnect and keepalive.
- RTVI processor and observer; metrics and observers; audio buffer recording.

### Services
- LLM: OpenAI, Anthropic, Google Gemini, and llama.cpp in-process (opt-in).
- STT: Deepgram, ElevenLabs, OpenAI, and whisper.cpp in-process (opt-in).
- TTS: Cartesia, ElevenLabs, OpenAI. Haru speech service (via a websocket sidecar).
- Silero VAD, Smart Turn v3.2 and backchannel detection through ONNX Runtime; models are downloaded
  from Hugging Face at configure time and verified by SHA256.

### Transports
- WebSocket server (protobuf and Twilio serializers), local audio (miniaudio), loopback, and SmallWebRTC (opt-in).
- Optional OpenCV image processing and `VideoCaptureProcessor` (opt-in).

### Examples and clients
- WebSocket, local, SmallWebRTC, vision, OVMS, llama.cpp and Haru voice bots, plus a Pipecat web client under `web/`.

### Build and release
- CMake package (`find_package(pipecat)`), static by default, shared optional. CI on Linux (g++-14), macOS and Windows.
- Release archives for Linux x86_64, macOS arm64 and Windows x64, with SHA256 sums.
- `docker/Dockerfile` for the WebSocket voice bot on amd64 and arm64 (Raspberry Pi 4/5, Jetson).
