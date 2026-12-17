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
newer). Its prompt panel sets the system prompt. During a session, edit the prompt and press **Apply**: it takes effect from the next reply. Anyone who can connect can
rewrite the bot's instructions this way, so a public deployment should not call `accept_system_prompt_changes()`.
From the repository root:

```bash
cd web && npm install && npm run dev
```

Open <http://localhost:3700>, click **Connect**, allow the microphone and ask "What do you see?". The
camera is on while a client is connected. The bot listens on localhost only and has no authentication, so stop it when
you are done.

## See what the bot sees

While a client is connected, the bot serves its frames as an MJPEG stream at `http://127.0.0.1:7861/stream.mjpg` (one
frame at `/snapshot.jpg`, the detector's boxes as JSON at `/detections.json`), on loopback only. Each frame is encoded as
JPEG once and shared by the stream, the detector and the model. The web UI shows it in a **camera** panel above the transcript, on port 7861
of the host in its start endpoint, so forward that port too when the bot is on another machine:

```bash
ssh -L 7860:127.0.0.1:7860 -L 7861:127.0.0.1:7861 <user>@<bot-host>
```

For a repeatable demo, play a video file instead of a camera: `CAMERA=/path/to/clip.mp4`. It loops, at the file's own
frame rate. Use a clip you have the right to show; a street or office scene with people works best.

### An object detector (optional)

Set `YOLO_URL` to an HTTP endpoint that takes a JPEG in a POST body and answers
`{"width": W, "detections": [{"label": "person", "x": 10, "y": 20, "w": 50, "h": 90, "confidence": 0.9}, ...]}` (pixels in the
sent frame). The web UI draws the boxes over the stream, and the findings ("2 persons (left, middle), 1 laptop (right)") are
added to each question, which makes the model's counts and positions more reliable. If a trigger-happy detector
reports an object that is not there, the model may repeat it. Without `YOLO_URL` the stream shows the plain video.

On an NVIDIA Jetson Orin, [yolo-camera-app](https://github.com/SRai22/yolo-camera-app) is a ready-made detector: a TensorRT
container serving stock COCO YOLOX models (80 classes) on `http://127.0.0.1:8000/detect`, which is the format above. Start it with
`./run.sh up` there and set `YOLO_URL=http://127.0.0.1:8000/detect`. It is a separate project, and any server with the same
request and response works too.

### Speaking up on its own (needs the detector)

Say what to watch for, and the bot tells you when it happens, without being asked again:

| You say | It announces |
|---|---|
| "Tell me when someone walks in" / "let me know when a cup appears" | "A person just appeared." |
| "Tell me when the person leaves" / "warn me if the laptop is gone" | "The person is gone." |
| "Warn me if there are more than 3 chairs" / "at least two cups" | "I can see 4 chairs now." |
| "Stop watching" / "cancel all alerts" | clears every rule |

It knows the 80 COCO objects a stock detector reports (people, chairs, cups, laptops, ...), plus words like "someone", "phone"
and "sofa". Behaviour to know about:

- A thing must be in view for 1 s (gone for 2 s) before it counts, so one flickering box does not trigger speech. The same rule
  stays quiet for 10 s after it speaks. Only detections with confidence of 0.5 or more count.
- Appear and disappear rules react to a change in how many are in view, so they work with people always in the picture: with two
  in view, "tell me when someone walks in" fires when a third arrives, and "the person leaves" fires when one of them goes
  ("A person left."; "The person is gone." when none is left). What is already in view when you set a rule does not trigger it.
- It waits while you or it are talking, and drops news older than 15 s instead of saying it late.
- Up to 8 rules; rules last until you clear them or the session ends. "Is the chair empty?"-style rules and line crossing are not
  supported. The logic is in [rules.hpp](rules.hpp), which has no pipecat dependency, and tested in `tests/test_vision_rules.cpp`.

## Settings

| Variable | Default |
|---|---|
| `WHISPER_MODEL` | required: a `ggml-*.bin` file |
| `VLM_BASE_URL` | `http://localhost:8002/v1` (any OpenAI-compatible server with a vision model) |
| `CAMERA` | `0` (a camera index, a video file or a stream URL) |
| `CAMERA_FPS` | `10` (frames per second taken from the source; the model always uses the newest one) |
| `CAMERA_LOOP` | `1` (a video file starts again when it ends; `0` plays it once) |
| `STREAM_PORT` | `7861` (the camera stream below; `0` turns it off) |
| `YOLO_URL` | unset (an object detector's `/detect` URL; see below) |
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
