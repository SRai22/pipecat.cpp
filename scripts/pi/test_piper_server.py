"""Checks piper_server.py with a stub voice (no Piper needed): python3 scripts/pi/test_piper_server.py"""
import json
import os
import sys
import threading
import unittest
import urllib.error
import urllib.request
import wave
import io
from http.server import ThreadingHTTPServer
from types import SimpleNamespace

sys.path.insert(0, os.path.dirname(__file__))
import piper_server  # noqa: E402


class StubVoice:
    config = SimpleNamespace(sample_rate=22050)

    def synthesize(self, text):
        yield SimpleNamespace(audio_int16_bytes=b"\x01\x00" * 100)


class ServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), piper_server.make_handler(StubVoice()))
        cls.base = f"http://127.0.0.1:{cls.server.server_port}"
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def post(self, body):
        req = urllib.request.Request(self.base + "/v1/audio/speech", body, {"Content-Type": "application/json"})
        return urllib.request.urlopen(req)

    def test_health(self):
        self.assertEqual(urllib.request.urlopen(self.base + "/health").status, 200)

    def test_speech_is_a_mono_wav_at_the_voice_rate(self):
        data = self.post(json.dumps({"input": "hello"}).encode()).read()
        with wave.open(io.BytesIO(data)) as w:
            self.assertEqual((w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()), (1, 2, 22050, 100))

    def test_bad_input_is_rejected(self):
        for body, code in ((b"not json", 400), (b'{"input": ""}', 400), (b'{"input": 5}', 400), (b"x" * 30000, 413)):
            with self.assertRaises(urllib.error.HTTPError) as e:
                self.post(body)
            self.assertEqual(e.exception.code, code, body[:20])


if __name__ == "__main__":
    unittest.main()
