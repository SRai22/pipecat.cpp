# pipecat.cpp

[![CI](https://github.com/SRai22/pipecat.cpp/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/SRai22/pipecat.cpp/actions/workflows/ci.yml)

A C++20 port of [Pipecat](https://github.com/pipecat-ai/pipecat), the framework
for real-time voice and multimodal conversational agents. Same architecture and
names as the Python library: frames flow through a pipeline of frame
processors, run by workers on a runner.

This is an unofficial port. It is not affiliated with or endorsed by Daily or the Pipecat project.

## Build

Requires CMake 3.24+ and a C++20 compiler (MSVC 2022, GCC 13+/14, Clang 18).

Windows (dependencies from [vcpkg](https://vcpkg.io), declared in `vcpkg.json`; needs `VCPKG_ROOT` set):

```bash
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build --config Release
```

The `x64-windows-static-md` triplet matters: the default `x64-windows` builds Boost as DLLs, and its JSON headers
then `dllimport` symbols this header-only build does not have.

To use a prebuilt tree instead (`Boost/`, `OpenSSL/` and `zlib/` folders, VC17 x64), pass
`-DPIPECAT_THIRDPARTY_DIR=<root>`.

Linux:

```bash
sudo apt-get install libboost-all-dev libssl-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

ONNX Runtime (Silero VAD, Smart Turn; from Microsoft's NuGet package) and miniaudio (the local audio
transport) are fetched at configure time; turn them off with `-DPIPECAT_WITH_ONNXRUNTIME=OFF` and `-DPIPECAT_WITH_MINIAUDIO=OFF`.

Image processing is opt-in with `-DPIPECAT_WITH_OPENCV=ON` (system OpenCV 4, or `<PIPECAT_THIRDPARTY_DIR>/OpenCV`
on Windows). It encodes raw user images as JPEG for the LLM context, resizes output video to
`video_out_width` x `video_out_height`, and `pipecat/utils/image_cv.hpp` gives `cv::Mat` views of frames.
Without it, only already-encoded images (`format` `image/jpeg`, ...) reach the context. An installed
package does not link OpenCV for you: link it in the consuming project.
`VideoCaptureProcessor` reads a webcam, file or image sequence and feeds the pipeline as `UserImageRawFrame`s,
answering `UserImageRequestFrame`s, so a vision function call works without a video transport.

The WebRTC transport (SmallWebRTC) is opt-in with `-DPIPECAT_WITH_WEBRTC=ON`. It fetches and builds
[libdatachannel](https://github.com/paullouisageneau/libdatachannel) (ICE, DTLS, SRTP, data channels) and
[libopus](https://github.com/xiph/opus), both static, so the first build takes a few minutes longer. As with OpenCV,
an installed package does not carry them: link them in the consuming project. See "WebRTC" below.

Models can also run inside the process, opt-in and off by default: `-DPIPECAT_WITH_LLAMA=ON` adds
`LlamaCppLLMService` ([llama.cpp](https://github.com/ggml-org/llama.cpp), GGUF chat models, tool calls) and
`-DPIPECAT_WITH_WHISPER=ON` adds `WhisperCppSTTService` ([whisper.cpp](https://github.com/ggml-org/whisper.cpp)).
Both are fetched (MIT), built static and share one copy of ggml. Build them as `Release`: in a Debug build models run
many times slower. They are CPU builds tuned to the building machine (ggml's `GGML_NATIVE`); turn that off for a binary
meant for other machines. ggml's GPU and OpenVINO backends have not been tried (the OpenVINO Model Server example is a separate route). Their tests need model files and are skipped
without them (see `tests/test_llamacpp_llm.cpp` and `tests/test_whispercpp_stt.cpp`). An installed package does not
carry them.

Run the tests:

```bash
ctest --test-dir build -C Release --output-on-failure   # one ctest entry per test case
ctest --test-dir build -R service_switcher -j4          # a subset, in parallel
```

Test helpers (mock HTTP/WebSocket servers, loopback transport, `run_test`) live in `tests/support` and are
not part of the installed library. In tests, wait for expected events with `wait_until` /
`wait_until_frame` instead of a fixed sleep.

## Using the library

```bash
cmake --install build --config Release --prefix <prefix>
```

```cmake
find_package(pipecat CONFIG REQUIRED)   # needs the exact Boost version pipecat was built with, and OpenSSL
target_link_libraries(app PRIVATE pipecat::pipecat)
```

The library is static by default. `-DPIPECAT_BUILD_SHARED=ON` builds a shared one, but there is **no ABI
promise before 1.0**: build the consumer with the same compiler, standard library and Boost version.
Mismatches fail at build time rather than at runtime:

- `pipecat/version.hpp` (generated) asserts that the consumer compiles with the Boost version pipecat was
  built with, and `pipecatConfig.cmake` asks for that version exactly.
- Every symbol lives in the inline namespace `pipecat::v<major>_<minor>_boost<BOOST_VERSION>`, so objects
  compiled against another pipecat minor version or Boost version fail to link.
- Debug libraries carry a `d` postfix; install Debug and Release into the same prefix to get both.
- A package built with `PIPECAT_THIRDPARTY_DIR` ships that tree's OpenSSL and zlib libraries; set
  `PIPECAT_BOOST_INCLUDE_DIR` in the consumer if its Boost headers are not at the build machine's path.

`tests/package_consumer` builds `hello_pipeline` against an installed package (CI runs it).

### Prebuilt release archives

Each [GitHub Release](https://github.com/SRai22/pipecat.cpp/releases) has static-library archives for Linux x86_64,
macOS arm64 and Windows x64, each with a `.sha256` file. Unpack one and point `CMAKE_PREFIX_PATH` at it.

An archive only works with the **exact Boost version it was built with**, because pipecat's headers expose Boost
types (`boost::json`, Asio, Beast) and the compiled library has them built in. The version is in
`lib/cmake/pipecat/pipecatConfig.cmake` (`_pipecat_boost_version`); `find_package` fails with a clear message
on any other. Linux and macOS archives also need OpenSSL 3 or newer from the system. If your Boost differs, build
pipecat from source against it (the Build section above), then install that.

Linux archives are built on Ubuntu 24.04 (Boost 1.83, OpenSSL 3.0, g++-14); macOS and Windows archives use the
Boost that Homebrew and vcpkg ship at build time, so their versions move between releases.

In a shared build, frames and bus messages can cross module boundaries. Each class has an out-of-line
first virtual function (the key function), so its vtable and `type_info` live in the pipecat library, and
`frame_cast` agrees in every module. A static pipecat linked into several modules still gives each module
its own copy. CI checks that `libpipecat.a` defines each frame's `type_info` once, and a Linux shared build
checks that a hidden-visibility module sees the same `type_info` (`tests/test_cross_module.cpp`).

A frame type of your own declared with `PIPECAT_FRAME(MyFrame)` needs `PIPECAT_FRAME_DEFINE(MyFrame)` in one
`.cpp` (likewise `PIPECAT_BUS_MESSAGE` / `PIPECAT_BUS_MESSAGE_DEFINE`). For a frame that never leaves one
module, use `PIPECAT_FRAME_INLINE(MyFrame)` instead.

The model files (see [data/README.md](data/README.md)) are downloaded from Hugging Face when CMake configures
the build, into `<build dir>/models`; for an offline build, fill a directory beforehand and pass
`-DPIPECAT_MODELS_DIR=<dir>`. They are found at run time, in order, in `$PIPECAT_DATA_DIR`,
`<exe dir>/../share/pipecat`, `<exe dir>/data`, then the build's `models/`. Pass
`-DPIPECAT_EMBED_SOURCE_DATA_DIR=OFF` when packaging so no source path is compiled in.

### Backchannels

So that "mm-hmm" does not cut the bot off, give the user aggregator this start strategy alone:

```cpp
params.user_turn_strategies.start = {std::make_shared<BackchannelUserTurnStartStrategy>()};
```

It runs [pipecat-ai/backchannel-detector](https://huggingface.co/pipecat-ai/backchannel-detector) (English only;
needs `PIPECAT_WITH_ONNXRUNTIME`) on echo-cancelled input audio, with VAD (an analyzer on the aggregator, or a `VADProcessor` ahead of it).
`on_user_backchannel` reports what it held back.

## Tool calling

Describe a function with a `FunctionSchema`, register a handler on the LLM service, and put the schema in the
context's `ToolsSchema`. When the model calls it, the handler runs and reports its result through
`result_callback`; the model then continues with that result. This works with the OpenAI, Anthropic, Google and
llama.cpp services. The full program is `examples/websocket_voice_bot/main.cpp`.

```cpp
llm->register_function("get_current_time", [](FunctionCallParams& p) -> Awaitable<void> {
  co_await p.result_callback(json::object{{"time", time_now_iso8601()}}, std::nullopt);
});
FunctionSchema time_fn{.name = "get_current_time", .description = "Get the current UTC time."};
auto context = std::make_shared<LLMContext>(json::array{}, std::make_shared<ToolsSchema>(std::vector{time_fn}));
```

Arguments arrive in `p.arguments` (a `boost::json::object`); declare them in the schema's `properties` and
`required`. A `handler` set on the schema is registered automatically. Calls from one response run in parallel by
default (`LLMServiceOptions`). `cancel_on_interruption`, `timeout_secs` and `cancellable_by_llm` control long-running calls.

## Dependencies

| Need | Library |
|---|---|
| Event loop, coroutines, networking | Boost.Asio, Boost.Beast (header-only) |
| JSON | Boost.JSON (compiled into the library) |
| TLS | OpenSSL |
| Silero VAD, Smart Turn | ONNX Runtime (fetched) |
| Local audio | miniaudio (fetched, single header) |
| WebRTC (optional) | libdatachannel, libopus (fetched, static) |
| Tests | Boost.Test (header-only) |

## Layout

The source tree mirrors the Python package (`src/pipecat/...`):

| Directory | Contents |
|---|---|
| `include/pipecat/frames` | All frame types |
| `include/pipecat/processors` | `FrameProcessor`, aggregators, RTVI, metrics |
| `include/pipecat/pipeline` | `Pipeline`, `ParallelPipeline`, `PipelineWorker` |
| `include/pipecat/workers` | `BaseWorker`, `WorkerRunner` |
| `include/pipecat/bus`, `registry` | Inter-worker bus (local), messages, registry, jobs |
| `include/pipecat/turns` | User turn strategies (VAD, transcription, speech timeout, Smart Turn, external, eager end of turn), mute strategies, speculation gate, controller |
| `include/pipecat/expressive`, `adapters/tts` | Expressive conversation: expression tags, policy, LLM instructions, formatter, TTS expression adapters |
| `include/pipecat/utils/context` | Context summarization config and helpers |
| `include/pipecat/audio` | VAD (Silero, energy), turn analyzers (Smart Turn v3), resampler, loudness, G.711 |
| `include/pipecat/services` | `LLMService`, `STTService`, `TTSService`, OpenAI (including OpenAI-compatible speech-to-text), Anthropic, Gemini, Deepgram, Cartesia, ElevenLabs; llama.cpp and whisper.cpp in-process (opt-in) |
| `include/pipecat/transports` | Base input/output transports, WebSocket server / client / session, local audio, SmallWebRTC (connection, request handler, HTTP signalling, transport) |
| `include/pipecat/serializers` | Protobuf (pipecat clients), Twilio |
| `include/pipecat/utils` | asyncio-style runtime, logging, HTTP/WebSocket clients |

## Writing a processor

```cpp
class ShoutProcessor : public FrameProcessor {
 public:
  ShoutProcessor() : FrameProcessor({}, "ShoutProcessor") {}

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    if (auto* text = frame_cast<TextFrame>(frame)) {
      // ...
    }
    co_await push_frame(frame, direction);
  }
};
```

`Awaitable<T>` is `boost::asio::awaitable<T>`; everything runs on one
io_context thread, as Python Pipecat runs on one asyncio loop. Cancelling a task
throws `operation_aborted` at its current `co_await`.

Differences from Python worth knowing:

- Event handlers take the event's arguments only (capture the object if you
  need it): `worker->add_event_handler("on_pipeline_started", [](FramePtr f) { ... })`.
- `co_await` is not allowed inside `catch`; the code captures an
  `std::exception_ptr` and acts after the block. Cancellation is always rethrown.
- Settings are JSON objects (`{"model": ..., "voice": ...}`) updated with the
  service's `*UpdateSettingsFrame`.

## WebRTC

`SmallWebRTCTransport` talks to a browser (or any WebRTC client) the way Python's `SmallWebRTCTransport` does, and
the Pipecat web clients connect to it unchanged: `POST /api/offer` with the SDP offer, `PATCH /api/offer` for ICE
candidates. `SmallWebRTCHttpServer` serves those two endpoints (plus `/status` and `/start`), and
`SmallWebRTCRequestHandler` creates a `SmallWebRTCConnection` per offer and hands it to your callback:

```cpp
auto handler = std::make_shared<SmallWebRTCRequestHandler>(std::vector<IceServer>{{.url = "stun:stun.l.google.com:19302"}});
SmallWebRTCHttpServer server(handler, [ex](std::shared_ptr<SmallWebRTCConnection> connection) -> Awaitable<void> {
  asio::co_spawn(ex, run_bot(connection), asio::detached);  // a SmallWebRTCTransport(connection, params) inside
  co_return;
}, "0.0.0.0", 7860);
co_await server.run();
```

What works: mono Opus audio both ways (resampled to the pipeline's rates), data-channel messages (RTVI and your
own) with the same queueing and keep-alive rules as upstream, `trackStatus` / `renegotiate` / `peerLeft`
signalling, ICE restarts (`restart_pc`), single or multiple connections. What does not yet: **video** (the
offer's video m-lines are refused, so cameras and screen share have no effect), ESP32 SDP munging, hosting the
prebuilt UI, and stereo output. `tests/interop/aiortc_client.py` checks the bot against aiortc, the stack
Python Pipecat uses.

## Examples

- `examples/hello_pipeline`: a processor in a pipeline, no network.
- `examples/websocket_voice_bot`: Deepgram -> OpenAI -> Cartesia over a
  WebSocket with Silero VAD and RTVI. Needs `DEEPGRAM_API_KEY`,
  `OPENAI_API_KEY`, `CARTESIA_API_KEY`.

- `examples/local_voice_bot`: ElevenLabs STT -> Gemini -> ElevenLabs TTS on the local microphone
  and speakers. Needs `ELEVENLABS_API_KEY`, `GEMINI_API_KEY`. Use headphones.

- `examples/ovms_voice_bot` (needs `-DPIPECAT_WITH_WEBRTC=ON`): a browser over WebRTC, with Whisper, the LLM and Kokoro on OpenVINO Model Server
  (Docker Compose, CPU or Intel GPU); no API keys. See [its README](examples/ovms_voice_bot/README.md).

- `examples/llamacpp_voice_bot` (needs the WebRTC, llama.cpp and whisper.cpp flags): a browser over WebRTC, with
  whisper.cpp and llama.cpp inside the bot and Kokoro from a server. See [its README](examples/llamacpp_voice_bot/README.md).
- `examples/vision_voice_bot` (needs the WebRTC, OpenCV and whisper.cpp flags): ask aloud what the camera sees;
  SmolVLM2 on `llama-server` answers and Kokoro speaks. See [its README](examples/vision_voice_bot/README.md).
- `examples/haru_voice_bot` (needs `-DPIPECAT_WITH_WEBRTC=ON`): talk to Haru-4B, a speech-to-speech model that
  listens and speaks at once, from a browser. The model runs in a small Python server on Apple silicon. See
  [its README](examples/haru_voice_bot/README.md).
- `examples/smallwebrtc_voice_bot` (needs `-DPIPECAT_WITH_WEBRTC=ON`): the same bot as `websocket_voice_bot` served to a
  browser over WebRTC on port 7860; `--echo` needs no API keys. `test.html` next to it is a browser check for
  `--echo`: serve the folder (`python3 -m http.server 8000`), open `/test.html` and click Start test.

- `examples/video_capture` (needs `-DPIPECAT_WITH_OPENCV=ON`): lists the cameras OpenCV can open, lets you pick one
  (or pass an index or a video file), and shows it at 15 fps in a window. q or Esc quits. No API keys.

## Docker

Each release publishes the WebSocket voice bot (`examples/websocket_voice_bot`: Deepgram, OpenAI, Cartesia) as
`ghcr.io/srai22/pipecat.cpp`, for `linux/amd64` and `linux/arm64`:

```bash
docker run --rm -p 8765:8765 -e DEEPGRAM_API_KEY -e OPENAI_API_KEY -e CARTESIA_API_KEY ghcr.io/srai22/pipecat.cpp:latest
```

The `-e` flags pass the keys through from your shell. Connect a Pipecat client with the protobuf serializer to
`ws://localhost:8765`. To build the image yourself, see `docker/Dockerfile`. For a fully local bot on a Raspberry Pi,
see [scripts/pi/README.md](scripts/pi/README.md).

## Models used by the examples

Check each model's own page before you redistribute it.

| Model | Examples | License |
|---|---|---|
| Silero VAD | all voice bots | MIT |
| Smart Turn v3.2 | voice bots using the default turn strategies | BSD 2-Clause |
| backchannel-detector | `llamacpp_voice_bot` | BSD 2-Clause |
| Whisper base.en / base | `llamacpp_voice_bot`, `vision_voice_bot`, `ovms_voice_bot` | MIT |
| Qwen2.5-1.5B-Instruct | `llamacpp_voice_bot`, `ovms_voice_bot` | Apache-2.0 |
| SmolVLM2-500M-Video-Instruct | `vision_voice_bot` | Apache-2.0 |
| Kokoro-82M | `llamacpp_voice_bot`, `vision_voice_bot`, `ovms_voice_bot` | Apache-2.0 |
| Haru-4B | `haru_voice_bot` | Apache-2.0 |

## License

BSD 2-Clause, see `LICENSE`. This is a port of [Pipecat](https://github.com/pipecat-ai/pipecat)
(Copyright (c) Daily); the upstream copyright notice is retained as the license requires.
The C++ port is Copyright (c) 2026 Shravan Somashekara Rai.
Licenses of the libraries the build uses are in `THIRD_PARTY_NOTICES.md`.
