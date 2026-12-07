"""Checks a running haru_server.py: sends 40 frames of silence at real-time pace and prints timing and text.

    uv run check_server.py [ws://127.0.0.1:8770]
"""
import asyncio
import json
import sys
import time

import numpy as np
from websockets.asyncio.client import connect

URL = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:8770"
FRAME = 3200  # samples per model step, 133 ms at 24 kHz


async def main() -> None:
    async with connect(URL, max_size=1 << 20) as ws:
        await ws.send(json.dumps({"speak_first": True}))
        reply = json.loads(await ws.recv())
        assert reply["type"] == "ready", reply
        silence = np.zeros(FRAME, dtype="<i2").tobytes()

        async def feed() -> None:  # the server drops input that arrives faster than real time
            for _ in range(40):
                await ws.send(silence)
                await asyncio.sleep(0.133)

        feeder = asyncio.create_task(feed())
        text, frames, gaps, last = "", 0, [], time.time()
        while frames < 41:  # the opening frame, then one per step
            message = await asyncio.wait_for(ws.recv(), timeout=10)
            if isinstance(message, bytes):
                assert len(message) == FRAME * 2, len(message)
                frames += 1
                gaps.append(time.time() - last)
                last = time.time()
            else:
                text += json.loads(message)["text"]
        await feeder
        print(f"{frames} audio frames; mean gap {np.mean(gaps[1:]) * 1000:.0f} ms (real time is 133 ms)")
        print("text:", repr(text))


asyncio.run(main())
