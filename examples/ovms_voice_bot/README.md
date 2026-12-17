# ovms_voice_bot

A voice bot you talk to from your browser over WebRTC, with speech-to-text, the LLM and text-to-speech all running
locally on
[OpenVINO Model Server](https://docs.openvino.ai/2026/model-server/ovms_docs_clients_genai.html) (OVMS):

```
browser -> Silero VAD -> Whisper (OVMS) -> LLM (OVMS) -> Kokoro (OVMS) -> browser
```

No API keys. Once the image and models are downloaded, no audio or text is sent to a cloud service.

## You need

- Linux with Docker and Docker Compose v2
- About 1.1 GB of disk for the server image and 1.2 GB for the models (Apache-2.0)
- A browser, and Node.js with npm for the [web UI](../../web/README.md). The browser cancels echo, so speakers work
- The pipecat.cpp build dependencies (see the top-level README)

## 1. Start the model server

Run these in this folder.

```bash
mkdir -p ~/.cache/ovms/models
```

```bash
export OVMS_UID=$(id -u) OVMS_GID=$(id -g)
```

```bash
docker compose up
```

The first start downloads the models. The server is ready when `curl localhost:8000/v3/models` lists all three.
It listens on localhost only and has no authentication. Stop it with `Ctrl+C`, then `docker compose down`.

### Intel GPU

The LLM runs on the GPU; Whisper and Kokoro stay on the CPU.

```bash
export RENDER_GID=$(stat -c %g /dev/dri/renderD128)
```

```bash
docker compose -f docker-compose.yml -f docker-compose.gpu.yml up
```

### Older Intel GPUs (Gen8 to Gen11, e.g. UHD 620)

The driver inside the image does not support them: the log says `Available devices for Open VINO: CPU` and the
LLM fails to load. On an Ubuntu 24.04 host you can use the host's driver instead (`sudo apt-get install intel-opencl-icd`),
after setting `RENDER_GID` as above:

```bash
./host-gpu-driver.sh
```

```bash
docker compose -f docker-compose.yml -f docker-compose.gpu.yml -f docker-compose.host-driver.yml up
```

This pairs a newer OpenVINO with an older driver, which Intel does not document or support. Run
`./host-gpu-driver.sh` again after a driver update.

## 2. Build and run the bot

From the repository root. `PIPECAT_WITH_WEBRTC` fetches and builds libdatachannel and libopus, so the first build
takes a few minutes longer.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPIPECAT_WITH_WEBRTC=ON
```

```bash
cmake --build build -j --target example_ovms_voice_bot
```

```bash
./build/examples/example_ovms_voice_bot
```

## 3. Open the web UI

In another terminal, from the repository root:

```bash
npm --prefix web install
```

```bash
npm --prefix web run dev
```

Open <http://localhost:3700>, connect and allow the microphone. The bot greets you; then talk. The **prompt** panel
sets the system prompt. During a session, edit the prompt and press **Apply**: it takes effect from the next reply. Anyone who can connect can
rewrite the bot's instructions this way, so a public deployment should not call `accept_system_prompt_changes()`.
The bot listens on localhost port 7860 only. It has no authentication and
accepts any web origin, so stop it when you are done.

## Use llama.cpp for the LLM

The bot can take its replies from llama.cpp's `llama-server` instead, which runs as its own process. Whisper and
Kokoro stay on OVMS. Build the server (CPU, without its web page) and get a model; this was run with llama.cpp v1.1.0
and takes about 300 MB of disk plus 1.1 GB for the model (Apache-2.0):

```bash
git clone --depth 1 --branch v1.1.0 https://github.com/ggml-org/llama.cpp ~/llama.cpp
```

```bash
cmake -S ~/llama.cpp -B ~/llama.cpp/build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DLLAMA_BUILD_UI=OFF -DLLAMA_USE_PREBUILT_UI=OFF
```

```bash
cmake --build ~/llama.cpp/build -j --target llama-server
```

```bash
curl -L -o ~/llama.cpp/qwen2.5-1.5b-instruct-q4_k_m.gguf https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf
```

```bash
~/llama.cpp/build/bin/llama-server -m ~/llama.cpp/qwen2.5-1.5b-instruct-q4_k_m.gguf --host 127.0.0.1 --port 8001 -c 4096 --jinja
```

Stop OVMS (`Ctrl+C`) and start it again without its LLM. Whisper and Kokoro run on the CPU, so the plain compose
file is enough, whatever your GPU:

```bash
OVMS_LLM_MODEL=none docker compose up
```

Then start the bot with:

```bash
LLM_BASE_URL=http://localhost:8001/v1 ./build/examples/example_ovms_voice_bot
```

`llama-server` serves the one model it was started with, whatever name the bot sends. Streaming replies, a tool call, interruption and one-shot requests worked through
`OpenAILLMService`; on the machine above the first token came after 0.4 to 0.8 s on the CPU, and the server used
1.8 GiB. A spoken conversation in a browser worked with this setup.

## Run Whisper and the LLM inside the bot

That is a separate example: [llamacpp_voice_bot](../llamacpp_voice_bot/README.md).

## Settings

| Variable | Default | Used by |
|---|---|---|
| `OVMS_BASE_URL` | `http://localhost:8000/v3` | bot |
| `LLM_BASE_URL` | `OVMS_BASE_URL` | bot (LLM only) |
| `OVMS_LLM_MODEL` | `OpenVINO/Qwen2.5-1.5B-Instruct-int4-ov` | bot and compose (`none`: compose serves no LLM) |
| `OVMS_STT_MODEL` | `OpenVINO/whisper-base-int8-ov` | bot and compose (`none`: compose serves no speech-to-text) |
| `OVMS_TTS_MODEL` | `OpenVINO/Kokoro-82M-int8-ov` | bot and compose (a Kokoro model) |
| `OVMS_TTS_VOICE` | `af_heart` | bot (any file name in the model's `voices/`) |
| `LLM_DEVICE`, `STT_DEVICE`, `TTS_DEVICE` | `CPU` (`LLM_DEVICE` is `GPU` with the GPU file) | compose |
| `OVMS_PORT` | `8000` (change `OVMS_BASE_URL` with it) | compose |
| `OVMS_MODELS` | `~/.cache/ovms/models` | compose |
| `OVMS_HOST_GPU` | `~/.cache/ovms/host-gpu` | compose, `host-gpu-driver.sh` |

The bot asks Whisper for English (`.language = "en"` in `main.cpp`).

## What to expect

One machine (i7-8550U with UHD 620), a 1.4 s clip and short prompts; not a benchmark:

| | CPU | GPU for the LLM |
|---|---|---|
| Transcription | 0.6 to 0.9 s | not moved to the GPU |
| LLM first token | 1.0 to 1.4 s | about 0.7 s |
| Server memory, without Kokoro | 1.4 GiB | 3.7 GiB |

Kokoro on the CPU returns a sentence only once all of it is synthesized: 1.2 s for "Hello.", 1.7 s for a 2.3 s
sentence and 3.4 s for a 4.4 s one. With all three models loaded and the LLM on the GPU, the server used 5.0 GiB.
Kokoro on the GPU has not been tried. Its phonemizer, espeak-ng (GPL-3.0), ships inside the server image;
pipecat.cpp talks to it over HTTP and does not link it.

Longer utterances and chat histories have not been measured.

## Tested

The compose setups were run on Ubuntu 24.04 on CPU and with the older-GPU files. A spoken conversation in a browser
worked with all three models served locally. Not yet tested: the GPU file on a Gen12 or newer GPU.

## Troubleshooting

- `permission denied` under `/models`: `OVMS_UID` and `OVMS_GID` are not set, or Docker created the folder as root.
- `set RENDER_GID`: export it as shown above.
- Port 8000 in use: set `OVMS_PORT` and `OVMS_BASE_URL`.
