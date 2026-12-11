# Running the local voice bot on a Raspberry Pi (Docker)

Runs `examples/llamacpp_voice_bot` fully offline on a Raspberry Pi 4/5 (8 GB recommended): whisper.cpp (speech to
text) and llama.cpp (LLM) in one container, [Piper](https://github.com/OHF-Voice/piper1-gpl) (CPU) for text to speech,
and the [web UI](../../web/README.md) in a browser. The image is built on an aarch64 machine and copied to the Pi, so the
Pi never compiles anything.

```
browser mic -> SmallWebRTC -> Silero VAD -> whisper.cpp -> llama.cpp -> Piper (HTTP, 127.0.0.1:8881) -> browser
```

## Why this setup

| Question | Decision |
|---|---|
| Build on the Pi? | No. whisper.cpp and llama.cpp take hours to compile there, and Pi OS Bookworm ships GCC 12 while the project needs GCC 13+. Build in a container (Ubuntu 24.04) on any aarch64 machine. |
| GPU? | None used. The Pi's GPU has no ONNX Runtime or ggml backend; the ONNX models (VAD, turn detection, backchannel) are small and the heavy work is CPU ggml. |
| Text to speech | Piper. On a Pi 5 (4 cores, CPU only) Piper took about 0.5 s to first audio; Kokoro (CPU, PyTorch) took about 8 s and ran slower than real time. Any OpenAI-compatible TTS server works instead: set `TTS_BASE_URL`. |
| Compose? | `run_pi.sh` uses plain `docker run` (Docker Compose is not packaged on every Pi OS release). |

## Files here

| File | What it does |
|---|---|
| `run_pi.sh` | `up`, `down`, `logs`, `status`: starts the services, then the bot container with `--network host` |
| `install-services.sh` | Run once on the Pi: installs Piper and a voice, and two systemd user services (`pipecat-piper`, `pipecat-web`) that start at boot |
| `piper_server.py` | A small OpenAI-style `/v1/audio/speech` server over Piper (loopback only, no authentication) |
| `test_piper_server.py` | Checks `piper_server.py` with a stub voice; needs no Piper |
| `../../docker/Dockerfile.llamacpp-bot` | Builds the bot image |

## 1. Build the image (on an aarch64 machine)

```bash
docker build --network host -f docker/Dockerfile.llamacpp-bot -t pipecat-llamacpp-bot .
docker save pipecat-llamacpp-bot:latest | gzip > pipecat-llamacpp-bot.tar.gz
```

`--network host` avoids `apt-get` stalls on some networks. `GGML_ARCH` defaults to a Pi 5 (Cortex-A76) build; for a
Pi 4 use `--build-arg GGML_ARCH=armv8-a` (not tested). `Illegal instruction` at run time means the flags do not match
the board.

## 2. Build the web UI

```bash
cd web && npm ci && npm run build      # writes web/dist
```

## 3. Stage a directory and copy it to the Pi

Copy this directory to the Pi (any path without spaces; `~/pipecat` below) and add the rest:

```text
pipecat/
  run_pi.sh  install-services.sh  piper_server.py
  web/                                         the contents of web/dist
  images/pipecat-llamacpp-bot.tar.gz           from step 1 (optional if the image is already in Docker)
  models/ggml-base.en.bin
  models/qwen2.5-1.5b-instruct-q4_k_m.gguf
```

The two models are downloaded by CMake into `build/models/` when you build pipecat.cpp with whisper and llama.cpp
enabled, or fetch them from the whisper.cpp and Qwen model pages on Hugging Face.

## 4. First start on the Pi

```bash
sudo apt install -y docker.io curl python3-venv && sudo usermod -aG docker "$USER"   # then log out and back in
cd ~/pipecat && ./install-services.sh && ./run_pi.sh up
```

Open `http://localhost:8091`. To use a laptop's browser, microphone and speakers (the bot listens on loopback only,
and browsers allow the microphone only on `localhost`):

```bash
ssh -L 8091:127.0.0.1:8091 -L 7860:127.0.0.1:7860 <user>@<pi-address>
```

Both forwarded ports must be free on the laptop.

## Tuning

Environment variables read by `run_pi.sh`: `BOT_IMAGE`, `BACKCHANNEL`, `LLAMA_MODEL`, `WHISPER_MODEL`, `PIPER_PORT`.
`install-services.sh` reads `PIPER_VOICE` (default `en_US-lessac-medium`) and `PIPECAT_PI_DATA`.

If it is too slow: a smaller LLM (Qwen2.5-0.5B Q4), `ggml-tiny.en.bin` for Whisper, `BACKCHANNEL=0`, or boot to console
(`sudo systemctl set-default multi-user.target`). Use the official power supply and active cooling: under-voltage and
throttling slow everything (`vcgencmd get_throttled`).

## Licenses

Piper (`piper-tts`) is GPL-3.0 and each voice has its own license (see its model card). pipecat.cpp does not include
or link either: `piper_server.py` only calls Piper from a separate process, and the bot talks to it over HTTP.

## Troubleshooting

- `Piper is not answering`: `journalctl --user -u pipecat-piper`.
- Bot exits right away: `docker logs pipecat-bot`. A model-not-found error means the models are not in `models/`.
- `cannot talk to Docker`: Docker is not installed, or the user is not in the `docker` group (log out and in again).
- `Address already in use` on 7860 or 8091: another process or tunnel holds the port (the bot's port is fixed in code).
- The services do not start at boot: `loginctl show-user "$USER" -p Linger` must say `yes` (`sudo loginctl enable-linger "$USER"`).
