"""Interop check: aiortc, the WebRTC stack upstream Pipecat uses, as the client of a pipecat.cpp bot.

Run the echo example (`example_smallwebrtc_echo`), then:

    python3 tests/interop/aiortc_client.py [http://localhost:7860]

It sends a 440 Hz tone and a data-channel message through POST /api/offer, and checks that the bot's
audio (the tone, echoed) and the echoed message come back. Exits 0 on success. Needs `aiortc`, `numpy`
and `av` (pip install aiortc).
"""

import asyncio
import fractions
import json
import sys

import numpy as np
import urllib.request
from aiortc import RTCPeerConnection, RTCSessionDescription
from aiortc.mediastreams import AudioStreamTrack
from av import AudioFrame

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://localhost:7860"
RATE = 48000


class Tone(AudioStreamTrack):
    """440 Hz in real time, 20 ms at a time."""

    def __init__(self):
        super().__init__()
        self._t = 0
        self._start = None

    async def recv(self):
        import time

        if self._start is None:
            self._start = time.time()
        wait = self._start + self._t / RATE - time.time()
        if wait > 0:
            await asyncio.sleep(wait)
        n = RATE // 50
        samples = (8000 * np.sin(2 * np.pi * 440 * (self._t + np.arange(n)) / RATE)).astype(np.int16)
        frame = AudioFrame.from_ndarray(samples[None, :], layout="mono")
        frame.sample_rate = RATE
        frame.pts = self._t
        frame.time_base = fractions.Fraction(1, RATE)
        self._t += n
        return frame


def post(path, body, method="POST"):
    req = urllib.request.Request(
        BASE + path, data=json.dumps(body).encode(), method=method, headers={"Content-Type": "application/json"}
    )
    with urllib.request.urlopen(req, timeout=20) as response:
        return json.loads(response.read())


async def main():
    pc = RTCPeerConnection()
    pc.addTrack(Tone())
    pc.addTransceiver("video", direction="recvonly")  # the web client has a video m-line too
    channel = pc.createDataChannel("pipecat")
    messages = []
    samples = []

    @channel.on("open")
    def on_open():
        channel.send("ping 1")
        channel.send(json.dumps({"hello": "bot"}))

    @channel.on("message")
    def on_message(message):
        messages.append(message)

    @pc.on("track")
    def on_track(track):
        async def read():
            try:
                while True:
                    frame = await track.recv()
                    samples.append(np.abs(frame.to_ndarray()).max())
            except Exception:
                pass

        if track.kind == "audio":
            asyncio.ensure_future(read())

    await pc.setLocalDescription(await pc.createOffer())
    answer = post("/api/offer", {"sdp": pc.localDescription.sdp, "type": pc.localDescription.type})
    await pc.setRemoteDescription(RTCSessionDescription(sdp=answer["sdp"], type=answer["type"]))

    for _ in range(150):  # up to 15 s
        await asyncio.sleep(0.1)
        loud = sum(1 for s in samples if s > 1000)
        if loud >= 50 and any('"echo"' in str(m) for m in messages):
            break
    await pc.close()

    loud = sum(1 for s in samples if s > 1000)
    print(f"audio frames: {len(samples)}, loud: {loud}; messages: {messages}")
    ok = loud >= 50 and any('"echo"' in str(m) for m in messages)
    print("PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


asyncio.run(main())
