# Haru voice bot

Talk to [Haru-4B](https://huggingface.co/higurashi-ai/Haru-4B) from a browser. Haru is a full-duplex
speech-to-speech model: it takes in your audio and produces its own, 133 ms at a time, and decides by itself when to
speak, so it can answer, interrupt and say "mm-hm" like a person on a phone call. There is no VAD, speech-to-text,
LLM or text-to-speech in the pipeline.

```
browser <-> WebRTC <-> example_haru_voice_bot <-> websocket <-> haru_server.py (Haru-4B on MLX)
```

The bot is `HaruSpeechService` (`include/pipecat/services/haru/speech.hpp`) in a pipeline of the WebRTC transport and
the service. The model runs in `server/haru_server.py`, a small Python server, because Haru-4B has no C++ runtime.

## Requirements

- A Mac with Apple silicon (the model runs on [MLX](https://github.com/ml-explore/mlx)), about 12 GB of free memory,
  and about 10 GB of disk for the weights, which download on the first run.
- [uv](https://docs.astral.sh/uv/) for the server, and Node 22 or newer for the web client.
- A pipecat.cpp build with `-DPIPECAT_WITH_WEBRTC=ON`.
- Headphones. Haru listens while it talks, so on speakers it hears itself.

## Run it

1. Start the server. The first run downloads the model.

   ```bash
   cd examples/haru_voice_bot/server && uv run haru_server.py
   ```

   `uv run check_server.py` (in another terminal) sends a few seconds of silence and prints the step timing: about
   45 ms against the 133 ms budget on an M-series Mac.

2. Build and start the bot, from the repository root:

   ```bash
   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPIPECAT_WITH_WEBRTC=ON
   cmake --build build --target example_haru_voice_bot
   HARU_SESSION_FILE=examples/haru_voice_bot/scenarios/voice_assistant.json ./build/examples/example_haru_voice_bot
   ```

3. Start the web client, then open <http://localhost:3700>, click **Connect** and allow the microphone:

   ```bash
   cd web && npm install && npm run dev
   ```

   The **prompt** panel edits the character card for the next session. Both the bot and the server listen on
   localhost only and have no authentication, so stop them when you are done.

## Settings

The bot takes its defaults from `HARU_SESSION_FILE` and these variables, and the web client can override the card per
session. Everything is sent to the server as the first message of the connection.

| Variable | Default |
|---|---|
| `HARU_URL` | `ws://127.0.0.1:8770` |
| `HARU_SESSION_FILE` | none: Haru's default card for the language |
| `HARU_LANG` | `en`; also `es`, `pt`, `de`, `fr`, `zh`, `ja`, `ru`, `ko` |
| `HARU_VOICE` | none: the model's own voice; see below |
| `HARU_SPEAK_FIRST` | `0`; `1` makes Haru open the conversation |
| `HARU_TEMPERATURE` | `0.7` |

A session file holds the card (`persona`, `name`, `gender` as `female` or `male`, `backchannel` as `low`, `mid` or
`high`, `other_name`, `relationship`, `situation`) and the settings above, plus `seed`, `guidance` (1 to 2) and
`eop_bias` (higher makes Haru start speaking sooner). Unknown keys are ignored.

**Voice.** Put a recording of one speaker, 3 seconds to 3 minutes, in `server/voices/<name>.wav` (only use a voice
you have the right to use) and set `HARU_VOICE=<name>`. `haru_server.py --voices DIR` reads another folder.

## Scenarios

Haru-4B is a base model: it chats like a person, and does not follow instructions or call tools. A scenario is
therefore a character card, facts about a person and a situation, and not a list of rules. Everything in these files
is fictional. Run one with `HARU_SESSION_FILE=examples/haru_voice_bot/scenarios/<file>.json`.

- `voice_assistant.json`: Haru is a warm, Alexa-style assistant in a kitchen speaker and speaks first. Ask for
  breakfast ideas, a fun fact, a plan for the weekend or a joke, and interrupt her halfway. She has no internet,
  clock, timers or smart-home control, so avoid weather, news and "set a timer": she may answer anyway, and the
  answer would be made up.
- `lost_luggage.json` and `clinic_reschedule.json`: role-plays where Haru is the caller and you pick up as the
  baggage agent or the receptionist. Try "Thank you for calling baggage services, how can I help you?".

## Limits

- Haru-4B is not a reliable source of facts, and it can say anything. It is a research model, not an assistant to
  rely on.
- Only the model's own words are transcribed. Your side of the conversation has no transcript.
- The model runs in a separate process on a Mac. The bot itself builds anywhere pipecat.cpp does, but needs the server
  to be reachable at `HARU_URL`.

Haru-4B and `haru-speech-mlx` are Apache-2.0 and are not part of this repository; see
[the model card](https://huggingface.co/higurashi-ai/Haru-4B) for its terms and intended use.

## The protocol

`haru_server.py` serves one conversation per websocket connection. The client sends the session settings as one
text message of JSON, then waits for `{"type":"ready"}` and streams microphone audio as binary messages: mono 16-bit
little-endian PCM at 24 kHz, any size. The server answers each 3200 samples with one binary message of the same
format, and sends `{"type":"text","text":"..."}` for each piece of what Haru says. Input that arrives faster than
real time is dropped. An invalid request gets `{"type":"error","message":"..."}` and the connection closes.
