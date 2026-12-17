# llamacpp_voice_bot

A voice bot you talk to from your browser over WebRTC, with speech-to-text and the LLM running inside the bot's own
process on [whisper.cpp](https://github.com/ggml-org/whisper.cpp) and
[llama.cpp](https://github.com/ggml-org/llama.cpp):

```
browser -> Silero VAD -> whisper.cpp -> llama.cpp -> Kokoro (a server) -> browser
```

pipecat.cpp has no in-process text-to-speech, so speech comes from an OpenAI-compatible server. These steps use Kokoro
on OpenVINO Model Server. For all models on that server instead, see [ovms_voice_bot](../ovms_voice_bot/README.md).

## You need

- Linux with Docker and Docker Compose v2 (for Kokoro)
- About 1.3 GB of disk for the two models, and the server image and Kokoro (about 1.3 GB)
- A browser, and Python 3 to serve the client page. The browser cancels echo, so speakers work
- The pipecat.cpp build dependencies (see the top-level README)

## 1. Start Kokoro

In `examples/ovms_voice_bot`, serving only the text-to-speech model:

```bash
mkdir -p ~/.cache/ovms/models
```

```bash
OVMS_UID=$(id -u) OVMS_GID=$(id -g) OVMS_LLM_MODEL=none OVMS_STT_MODEL=none docker compose up
```

## 2. Get the models

A GGUF chat model (1.1 GB, Apache-2.0) and a whisper.cpp model (148 MB, MIT):

```bash
mkdir -p ~/models
```

```bash
curl -L -o ~/models/qwen2.5-1.5b-instruct-q4_k_m.gguf https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf
```

```bash
curl -L -o ~/models/ggml-base.en.bin https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin
```

## 3. Build and run the bot

From the repository root. This fetches llama.cpp and whisper.cpp (about 50 MB) and the WebRTC libraries. Build it as
`Release`: models run many times slower in a Debug build.

```bash
cmake -S . -B build-local -DCMAKE_BUILD_TYPE=Release -DPIPECAT_WITH_WEBRTC=ON -DPIPECAT_WITH_LLAMA=ON -DPIPECAT_WITH_WHISPER=ON
```

```bash
cmake --build build-local -j --target example_llamacpp_voice_bot
```

```bash
WHISPER_MODEL=$HOME/models/ggml-base.en.bin LLAMA_MODEL=$HOME/models/qwen2.5-1.5b-instruct-q4_k_m.gguf ./build-local/examples/example_llamacpp_voice_bot
```

## 4. Open the client

The client is the web app in `web/`, built on [Pipecat UI](https://github.com/pipecat-ai/pipecat-ui) (Node 22 or
newer). Its prompt panel sets the system prompt. During a session, edit the prompt and press **Apply**: it takes effect from the next reply. Anyone who can connect can
rewrite the bot's instructions this way, so a public deployment should not call `accept_system_prompt_changes()`.
From the repository root:

```bash
cd web && npm install && npm run dev
```

Open <http://localhost:3700>, click **Connect** and allow the microphone. The bot listens on localhost port
7860 only. It has no authentication and accepts any web origin, so stop it when you are done.

## Settings

| Variable | Default |
|---|---|
| `LLAMA_MODEL` | required: a GGUF chat model |
| `WHISPER_MODEL` | required: a `ggml-*.bin` file |
| `TTS_BASE_URL` | `http://localhost:8000/v3` |
| `TTS_MODEL` | `OpenVINO/Kokoro-82M-int8-ov` |
| `TTS_VOICE` | `af_heart` |
| `BACKCHANNEL` | `1`; `0` lets any speech interrupt the bot |

Whisper is asked for English. The models are loaded once and shared by all sessions.

## Backchannels

Saying "mm-hmm" or "right" while the bot talks should not stop it; "wait" or "no" should. This is
`BackchannelUserTurnStartStrategy` (English only). To try it, ask for a long answer, then interject. The bot logs
`Backchannel, talking on: <words>` for what it talked through (only if Whisper transcribed something), and with
`PIPECAT_LOG_LEVEL=DEBUG` also `the user takes the floor`. Compare with `BACKCHANNEL=0`. Not yet tried with a
live microphone.

## Tested

On Ubuntu 24.04, i7-8550U, CPU only, with a recorded sentence as the microphone: transcription took about 0.5 to 1.8 s,
the first reply token 0.6 to 1.3 s, and the bot used 2.1 GiB. A spoken conversation in a browser worked.
Not tried: GPU, OpenVINO, Windows.
