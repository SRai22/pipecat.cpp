#!/usr/bin/env python3
"""A minimal OpenAI-style text-to-speech server on top of Piper (CPU), for pipecat.cpp's OpenAITTSService.

    piper_server.py VOICE.onnx [PORT]        listens on 127.0.0.1:PORT (default 8881)

POST /v1/audio/speech with {"input": "text"} returns one mono 16-bit WAV (at the voice's sample rate, which the bot
accepts). GET /health returns 200. Other request fields (model, voice, response_format, ...) are ignored: the voice
is the one given on the command line. Piper is a separate GPL-3.0 program that this script only calls; it is not
part of pipecat.cpp (install it with `pip install piper-tts`).
"""
import io
import json
import sys
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

MAX_BODY = 20_000  # bytes; the request comes from a client, so keep it small


def synthesize(voice, text):
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(voice.config.sample_rate)
        for chunk in voice.synthesize(text):
            w.writeframes(chunk.audio_int16_bytes)
    return buf.getvalue()


def make_handler(voice):
    class Handler(BaseHTTPRequestHandler):
        def _send(self, code, body, ctype="application/json"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/health":
                self._send(200, b'{"status":"healthy"}')
            else:
                self._send(404, b"{}")

        def do_POST(self):
            if self.path != "/v1/audio/speech":
                return self._send(404, b"{}")
            n = int(self.headers.get("Content-Length") or 0)
            if n > MAX_BODY:
                return self._send(413, b"{}")
            try:
                text = json.loads(self.rfile.read(n)).get("input")
            except (ValueError, AttributeError):
                text = None
            if not isinstance(text, str) or not text.strip():
                return self._send(400, b'{"error":"input must be a non-empty string"}')
            self._send(200, synthesize(voice, text), "audio/wav")

        def log_message(self, *args):
            pass

    return Handler


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    try:
        from piper_tts import PiperVoice  # piper-tts >= 1.9
    except ImportError:
        from piper import PiperVoice
    voice = PiperVoice.load(argv[1])
    port = int(argv[2]) if len(argv) > 2 else 8881
    ThreadingHTTPServer(("127.0.0.1", port), make_handler(voice)).serve_forever()  # loopback only: no authentication


if __name__ == "__main__":
    main(sys.argv)
