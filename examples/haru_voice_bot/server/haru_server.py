"""Websocket server for Haru-4B, the speech-to-speech model that example_haru_voice_bot talks to.

Haru-4B runs on Apple silicon through MLX (the `haru-speech-mlx` package). One connection is one conversation.

Protocol:
  client -> server  first message, text: JSON session settings (see `parse_settings`), every key optional
  server -> client  text: {"type": "ready"} when the session has started, or {"type": "error", "message": ...}
  client -> server  binary: mono 16-bit little-endian PCM at 24 kHz, any size
  server -> client  binary: mono 16-bit little-endian PCM at 24 kHz, one 3200-sample (133 ms) frame per model step
  server -> client  text: {"type": "text", "text": ...} for each piece of what Haru says

    uv run haru_server.py [--port 8770] [--voices DIR] [--quantize 8]

It listens on 127.0.0.1 only and has no authentication: do not expose it.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import logging
import re
import time
from importlib import resources
from pathlib import Path

import numpy as np
from haru_mlx import DuplexConfig, DuplexSession, HaruModel
from haru_mlx.audio import load_audio, prepare_reference
from haru_mlx.prompt import card_templates, render_card
from haru_mlx.worker import MLXWorker
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
log = logging.getLogger("haru-server")

REPO = "higurashi-ai/Haru-4B"
FRAME = 3_200  # samples per model step: 133 ms at 24 kHz
MAX_LAG = 8  # input frames queued before more are dropped, so latency cannot grow without bound
CARD_FIELDS = ("persona", "name", "gender", "backchannel", "other_name", "relationship", "situation")

TEMPLATES = card_templates()["templates"]
worker = MLXWorker()  # MLX must run on one thread
_models: dict[int | None, HaruModel] = {}
voices_dir = Path(__file__).parent / "voices"


def get_model(quantize: int | None) -> HaruModel:
    """Loads the bf16 model, or its 8-bit backbone, once. The first run downloads about 10 GB."""
    if quantize not in _models:
        log.info("loading %s (%s) ...", REPO, "8-bit" if quantize else "bf16")
        t = time.time()
        _models[quantize] = worker.submit(lambda: HaruModel.from_pretrained(REPO, quantize=quantize)).result()
        log.info("loaded in %.1fs", time.time() - t)
    return _models[quantize]


def default_card(lang: str) -> dict:
    path = resources.files("haru_mlx") / "assets" / "cards" / f"{lang}.json"
    return json.loads(path.read_text(encoding="utf-8"))["chat"]


def parse_settings(msg: dict) -> tuple[str, DuplexConfig, object | None, int | None]:
    """Settings JSON -> (system prompt, config, voice reference or None, quantize bits or None).

    Card fields (persona, name, gender, backchannel, other_name, relationship, situation) override the
    language's default card. Other keys: lang, voice, speak_first, temperature, guidance, eop_bias, seed, quantize.
    """
    lang = str(msg.get("lang", "en"))
    if lang not in TEMPLATES:
        raise ValueError(f"unknown lang {lang!r}; one of {sorted(TEMPLATES)}")
    card = {k: v for k, v in default_card(lang).items() if k in CARD_FIELDS}
    card.update({k: str(msg[k]) for k in CARD_FIELDS if k in msg})
    card["name"] = card.get("name") or "Haru"
    if card.get("gender") not in ("female", "male"):
        card["gender"] = "female"
    if card.get("backchannel") not in ("low", "mid", "high"):
        card["backchannel"] = "mid"
    system_prompt = render_card(card, TEMPLATES[lang])

    reference = None
    if voice := msg.get("voice"):
        if not re.fullmatch(r"[A-Za-z0-9_-]+", str(voice)) or not (voices_dir / f"{voice}.wav").exists():
            raise ValueError(f"unknown voice {voice!r}: put a {voice}.wav of one speaker (3 s to 3 min) in {voices_dir}")
        reference = prepare_reference(load_audio(str(voices_dir / f"{voice}.wav")))

    quantize = 8 if int(msg.get("quantize") or 0) == 8 else None
    seed = msg.get("seed")
    config = DuplexConfig(
        speak_first=bool(msg.get("speak_first", False)),
        temperature=float(msg.get("temperature", 0.7)),
        guidance_scale=float(msg.get("guidance", 1.5)),
        eop_bias=float(msg.get("eop_bias", 0.0)),
        seed=int(seed) if seed is not None else None,
    )
    return system_prompt, config, reference, quantize


def to_pcm16(audio: np.ndarray) -> bytes:
    return (np.clip(audio, -1, 1) * 32767).astype("<i2").tobytes()


async def send_frame(ws, frame) -> None:
    await ws.send(to_pcm16(frame.audio))
    if frame.text.strip():
        await ws.send(json.dumps({"type": "text", "text": frame.text}))


async def handle(ws) -> None:
    log.info("client connected: %s", ws.remote_address)
    try:
        first = await asyncio.wait_for(ws.recv(), timeout=10)
        if isinstance(first, bytes):
            raise ValueError("the first message must be the settings JSON (text)")
        prompt, config, reference, quantize = parse_settings(json.loads(first))
        model = await asyncio.to_thread(get_model, quantize)

        def boot():
            session = DuplexSession(model, system_prompt=prompt, reference=reference, config=config)
            return session, session.start()

        t = time.time()
        session, first_frame = await asyncio.wrap_future(worker.submit(boot))
        log.info("session started in %.1fs (speak_first=%s, temperature=%.2f)", time.time() - t, config.speak_first,
                 config.temperature)
        await ws.send(json.dumps({"type": "ready"}))
        await send_frame(ws, first_frame)
    except (ValueError, TypeError, asyncio.TimeoutError, json.JSONDecodeError) as e:
        log.warning("bad session request: %r", e)
        try:
            await ws.send(json.dumps({"type": "error", "message": str(e) or type(e).__name__}))
        except ConnectionClosed:
            pass
        await ws.close(1008, "bad session request")
        return
    except ConnectionClosed:
        return

    chunks: asyncio.Queue[np.ndarray] = asyncio.Queue()
    dropped = 0

    async def step_loop() -> None:
        n, ms_sum, ms_worst, t_log = 0, 0.0, 0.0, time.time()
        while True:
            frame = await asyncio.wrap_future(worker.submit(session.step, await chunks.get()))
            ms = frame.seconds * 1000
            n, ms_sum, ms_worst = n + 1, ms_sum + ms, max(ms_worst, ms)
            await send_frame(ws, frame)
            if time.time() - t_log >= 5:
                log.info("5s: %d frames, step avg %.0f ms worst %.0f ms (budget 133), queued %d, dropped %d",
                         n, ms_sum / n, ms_worst, chunks.qsize(), dropped)
                n, ms_sum, ms_worst, t_log = 0, 0.0, 0.0, time.time()

    step_task = asyncio.create_task(step_loop())
    buf = np.zeros(0, dtype=np.float32)
    try:
        async for msg in ws:
            if isinstance(msg, str):
                continue  # there are no control messages after the first
            pcm = np.frombuffer(msg[: len(msg) // 2 * 2], dtype="<i2").astype(np.float32) / 32768.0
            buf = np.concatenate([buf, pcm])
            while len(buf) >= FRAME:
                chunk, buf = buf[:FRAME], buf[FRAME:]
                if chunks.qsize() > MAX_LAG:
                    dropped += 1  # behind real time: drop input rather than let the latency grow
                else:
                    chunks.put_nowait(chunk)
    except ConnectionClosed:
        pass
    finally:
        step_task.cancel()
        try:
            await step_task
        except (asyncio.CancelledError, ConnectionClosed):
            pass
        except Exception:  # a failed step ends the conversation
            log.exception("step failed")
        log.info("client disconnected: %s", ws.remote_address)


async def main(port: int, quantize: int | None) -> None:
    await asyncio.to_thread(get_model, quantize)  # load now, so the first call starts quickly
    async with serve(handle, "127.0.0.1", port, max_size=1 << 20):
        log.info("Haru server on ws://127.0.0.1:%d", port)
        await asyncio.Future()


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8770)
    ap.add_argument("--voices", type=Path, default=voices_dir, help="folder of <name>.wav voice references")
    ap.add_argument("--quantize", type=int, choices=[8], default=None, help="load the 8-bit backbone instead of bf16")
    args = ap.parse_args()
    voices_dir = args.voices
    try:
        asyncio.run(main(args.port, args.quantize))
    except KeyboardInterrupt:
        pass
