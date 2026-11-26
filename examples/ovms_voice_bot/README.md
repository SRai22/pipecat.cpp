# ovms_voice_bot

A voice bot you talk to from your browser over WebRTC, with speech-to-text and the LLM running locally on
[OpenVINO Model Server](https://docs.openvino.ai/2026/model-server/ovms_docs_clients_genai.html) (OVMS):

```
browser -> Silero VAD -> Whisper (OVMS) -> LLM (OVMS) -> ElevenLabs TTS -> browser
```

Text-to-speech still uses ElevenLabs, so the bot is not fully offline and the reply text leaves your machine.

## You need

- Linux with Docker and Docker Compose v2
- About 1.1 GB of disk for the server image and 1 GB for the models (both Apache-2.0)
- An `ELEVENLABS_API_KEY`
- A browser, and Python 3 to serve the client page. The browser cancels echo, so speakers work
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

The first start downloads the models. The server is ready when `curl localhost:8000/v3/models` lists both.
It listens on localhost only and has no authentication. Stop it with `Ctrl+C`, then `docker compose down`.

### Intel GPU

The LLM runs on the GPU and Whisper stays on the CPU.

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
export ELEVENLABS_API_KEY=your-key
```

```bash
./build/examples/example_ovms_voice_bot
```

## 3. Open the client

In another terminal, from the repository root:

```bash
python3 -m http.server 8080 --bind 127.0.0.1 --directory examples/ovms_voice_bot
```

Open <http://localhost:8080/client.html>, click **Connect** and allow the microphone. The bot greets you; then talk.
The bot listens on localhost port 7860 only. It has no authentication and accepts any web origin, so stop it when you
are done.

## Settings

| Variable | Default | Used by |
|---|---|---|
| `ELEVENLABS_API_KEY` | none | bot |
| `ELEVENLABS_VOICE_ID` | `21m00Tcm4TlvDq8ikWAM` | bot |
| `OVMS_BASE_URL` | `http://localhost:8000/v3` | bot |
| `OVMS_LLM_MODEL` | `OpenVINO/Qwen2.5-1.5B-Instruct-int4-ov` | bot and compose |
| `OVMS_STT_MODEL` | `OpenVINO/whisper-base-int8-ov` | bot and compose |
| `LLM_DEVICE`, `STT_DEVICE` | `CPU` (`LLM_DEVICE` is `GPU` with the GPU file) | compose |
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
| Server memory | 1.4 GiB | 3.7 GiB |

Longer utterances and chat histories have not been measured.

## Tested

The compose setups were run on Ubuntu 24.04 on CPU and with the older-GPU files, with one chat request and one
transcription each. The client page was connected to the bot with a recording in place of the microphone: the
speech was transcribed and the LLM's reply reached text-to-speech. A spoken conversation in a browser also worked,
without the bot hearing itself. Not yet tested: the GPU file on a Gen12 or newer GPU.

## Troubleshooting

- `permission denied` under `/models`: `OVMS_UID` and `OVMS_GID` are not set, or Docker created the folder as root.
- `set RENDER_GID`: export it as shown above.
- Port 8080 in use: serve the page on another port and open that one.
- Port 8000 in use: set `OVMS_PORT` and `OVMS_BASE_URL`.
