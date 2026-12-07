# vision_voice_bot

Ask out loud what is in front of the camera, and the bot answers aloud:

```
browser mic -> Silero VAD -> whisper.cpp -> SmolVLM2 + camera frame (llama-server) -> Kokoro (a server) -> browser
```

The camera is the one on the machine running the bot (a robot's, say), read with OpenCV. The browser is only the
microphone and speaker. Each question goes to the model with the newest frame and no earlier turns, so it does not
remember the conversation.

## You need

- Linux with Docker and Docker Compose v2 (for Kokoro), a camera, a browser and Python 3
- OpenCV 4 development files (`libopencv-dev` on Ubuntu) and the pipecat.cpp build dependencies
- About 0.7 GB of disk for the two models, besides the Kokoro server image and model (about 1.3 GB)
- `llama-server` from llama.cpp; [ovms_voice_bot](../ovms_voice_bot/README.md#use-llamacpp-for-the-llm) shows how to
  build it (tried with v1.1.0)

## 1. Start Kokoro

In `examples/ovms_voice_bot`:

```bash
mkdir -p ~/.cache/ovms/models
```

```bash
OVMS_UID=$(id -u) OVMS_GID=$(id -g) OVMS_LLM_MODEL=none OVMS_STT_MODEL=none docker compose up
```

## 2. Start the vision model

SmolVLM2 500M and its image encoder (Apache-2.0), and a whisper.cpp model (MIT):

```bash
mkdir -p ~/models
```

```bash
curl -L -o ~/models/SmolVLM2-500M-Video-Instruct-Q8_0.gguf https://huggingface.co/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/resolve/main/SmolVLM2-500M-Video-Instruct-Q8_0.gguf
```

```bash
curl -L -o ~/models/mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf https://huggingface.co/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/resolve/main/mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf
```

```bash
curl -L -o ~/models/ggml-base.en.bin https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin
```

```bash
~/llama.cpp/build/bin/llama-server -m ~/models/SmolVLM2-500M-Video-Instruct-Q8_0.gguf --mmproj ~/models/mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf --host 127.0.0.1 --port 8002 -c 4096 --jinja
```

## 3. Build and run the bot

From the repository root:

```bash
cmake -S . -B build-local -DCMAKE_BUILD_TYPE=Release -DPIPECAT_WITH_WEBRTC=ON -DPIPECAT_WITH_OPENCV=ON -DPIPECAT_WITH_WHISPER=ON
```

```bash
cmake --build build-local -j --target example_vision_voice_bot
```

```bash
WHISPER_MODEL=$HOME/models/ggml-base.en.bin ./build-local/examples/example_vision_voice_bot
```

## 4. Open the client

The client is the web app in `web/`, built on [Pipecat UI](https://github.com/pipecat-ai/pipecat-ui) (Node 22 or
newer). Its prompt panel sets the system prompt for the next session. From the repository root:

```bash
cd web && npm install && npm run dev
```

Open <http://localhost:3700>, click **Connect**, allow the microphone and ask "What do you see?". The
camera is on while a client is connected. The bot listens on localhost only and has no authentication, so stop it when
you are done.

## Settings

| Variable | Default |
|---|---|
| `WHISPER_MODEL` | required: a `ggml-*.bin` file |
| `VLM_BASE_URL` | `http://localhost:8002/v1` (any OpenAI-compatible server with a vision model) |
| `CAMERA` | `0` (a camera index, a video file or a stream URL) |
| `TTS_BASE_URL` | `http://localhost:8000/v3` |
| `TTS_MODEL` | `OpenVINO/Kokoro-82M-int8-ov` |
| `TTS_VOICE` | `af_heart` |
| `BOT_PORT` | `7860` (the client page expects this one) |

## What to expect

One machine (i7-8550U, CPU only), one spoken question; not a benchmark: transcription 1.5 s, the vision model's
answer 6.6 s, Kokoro 4.2 s for the sentence. About 12 s passed between the end of the question and the start of the
spoken answer. Asked directly, the model spent about 5.5 s of each request reading the 640x480 image, and a half-size
image was no faster.

SmolVLM2 500M describes a scene reasonably but can miss what you asked: asked what was on a table, it described the
person instead.

## Tested

On Ubuntu 24.04, with a synthesized spoken question as the microphone and a laptop camera. Not tried: other cameras or
sources, GPU, Windows.
