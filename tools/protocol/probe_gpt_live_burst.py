#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.12"
# dependencies = ["aiortc==1.14.0", "numpy==2.3.3", "httpx==0.28.1"]
# ///
"""Does GPT-Live keep RTP audio that arrives faster than real time?

Models the device after a wake word: the user starts talking at wake (t=0),
the session becomes usable `--backlog` seconds later, so that much speech is
already buffered. At the trigger the sender drains the backlog at `--rate`x
real time (0 = instant) and then continues at 1x until the prompt ends, with
contiguous RTP timestamps. Before the trigger no RTP is sent (like the device).

Reads OPENAI_API_KEY from the environment; never prints it. Each run is one
paid GPT-Live session (closed with session.close). The prompt must be 48 kHz
mono s16 (e.g. `say -v Mónica -o p.aiff "..." && ffmpeg -i p.aiff -ar 48000
-ac 1 -sample_fmt s16 p.wav`). On Apple Silicon run it native so the av wheel
installs:

    OPENAI_API_KEY=... arch -arm64 uv run --python 3.13 --script \
        tools/protocol/probe_gpt_live_burst.py --wav p.wav --backlog 2 --rate 3

Prints one JSON line: the user/assistant transcripts, the input timeline span
and the reply latency after the last prompt audio.

Standby (2026-11-28): `--wake-policy speech --idle-timeout N` sets
session.wake_policy / idle_timeout_s; `--repeat-after S` plays the prompt again
after a quiet gap and `--hold S` stays connected, so the timeline shows
session.paused / session.resumed and any unprompted assistant speech.
"""

import argparse
import asyncio
import json
import os
import time
import wave
from fractions import Fraction

import av
import httpx
from aiortc import MediaStreamTrack, RTCConfiguration, RTCPeerConnection, RTCSessionDescription

RATE = 48_000
FRAME = 960  # 20 ms
FRAME_S = FRAME / RATE


class BacklogMic(MediaStreamTrack):
    kind = "audio"

    def __init__(self, pcm: bytes, trigger: asyncio.Event, backlog: float, rate: float):
        super().__init__()
        self.pcm, self.trigger, self.backlog, self.rate = pcm, trigger, backlog, rate
        self.k = 0  # frame index
        self.t_trig = None
        self.last_emit = None
        self.prompt_end_wall = None
        self.caught_up_wall = None
        # --repeat-after: frame index where the prompt plays again at 1x.
        self.repeat_k = None
        self.repeat_end_wall = None

    async def recv(self):
        if self.t_trig is None:
            await self.trigger.wait()
            self.t_trig = time.monotonic()
        k = self.k
        # Frame k was spoken at wake + k*20ms; wake = t_trig - backlog.
        available = self.t_trig - self.backlog + k * FRAME_S
        if self.rate <= 0:
            paced = self.t_trig
        else:
            paced = self.t_trig + k * FRAME_S / self.rate
        emit = max(available, paced)
        if self.caught_up_wall is None and available >= paced:
            self.caught_up_wall = time.monotonic()
        wait = emit - time.monotonic()
        if wait > 0:
            await asyncio.sleep(wait)
        start = k * FRAME * 2
        chunk = self.pcm[start:start + FRAME * 2]
        if chunk == b"" and self.prompt_end_wall is None and start >= len(self.pcm):
            self.prompt_end_wall = time.monotonic()
        if self.repeat_k is not None and k >= self.repeat_k:
            again = (k - self.repeat_k) * FRAME * 2
            chunk = self.pcm[again:again + FRAME * 2]
            if chunk == b"" and self.repeat_end_wall is None:
                self.repeat_end_wall = time.monotonic()
        chunk = chunk.ljust(FRAME * 2, b"\0")
        frame = av.AudioFrame(format="s16", layout="mono", samples=FRAME)
        frame.planes[0].update(chunk)
        frame.sample_rate, frame.pts, frame.time_base = RATE, k * FRAME, Fraction(1, RATE)
        self.k += 1
        return frame


def load_wav(path):
    with wave.open(path, "rb") as w:
        assert (w.getnchannels(), w.getsampwidth(), w.getframerate()) == (1, 2, RATE), "need 48k mono s16"
        return w.readframes(w.getnframes())


async def run(args):
    pcm = load_wav(args.wav)
    prompt_s = len(pcm) / 2 / RATE
    t0 = time.monotonic()
    marks = {}

    def mark(name):
        marks.setdefault(name, round(time.monotonic() - t0, 3))

    pc = RTCPeerConnection(RTCConfiguration(iceServers=[]))
    started, closed, channel_open, connected = (asyncio.Event() for _ in range(4))
    trigger = asyncio.Event()
    inp, out = [], []
    inp_times = []
    first_out_wall = None
    errors = []
    # Event types seen on the data channel, and the timeline of the ones that
    # matter for standby (paused/resumed) plus each assistant speech burst.
    seen_types = set()
    timeline = []
    last_out = [None]

    channel = pc.createDataChannel("oai-events", ordered=True)

    def on_open():
        mark("channel_open")
        channel_open.set()
        if args.trigger == "channel":
            trigger.set()

    channel.on("open", on_open)

    @channel.on("message")
    def on_message(message):
        nonlocal first_out_wall
        if isinstance(message, bytes):
            message = message.decode()
        ev = json.loads(message)
        kind = ev.get("type", "?")
        seen_types.add(kind)
        now = round(time.monotonic() - t0, 3)
        if kind in ("session.paused", "session.resumed"):
            timeline.append([now, kind])
        if kind == "session.started":
            mark("session_started")
            started.set()
            if args.trigger == "started":
                trigger.set()
        elif kind == "session.closed":
            mark("session_closed")
            marks["closed_reason"] = ev.get("reason")
            marks["usage_s"] = (ev.get("usage") or {}).get("seconds")
            closed.set()
        elif kind == "session.input_transcript.delta":
            inp.append(ev.get("delta", ""))
            inp_times.append((ev.get("start_ms"), ev.get("end_ms")))
        elif kind == "session.output_transcript.delta":
            if first_out_wall is None:
                first_out_wall = time.monotonic()
                mark("first_output")
            if last_out[0] is None or now - last_out[0] > 2:
                timeline.append([now, "output_burst"])
            last_out[0] = now
            out.append(ev.get("delta", ""))
        elif kind == "error":
            errors.append(json.dumps(ev)[:300])

    @pc.on("connectionstatechange")
    def on_state():
        if pc.connectionState == "connected":
            mark("peer_connected")
            connected.set()
            if args.trigger == "connected":
                trigger.set()

    sink_tasks = []

    @pc.on("track")
    def on_track(track):
        async def drain():
            while True:
                await track.recv()
        sink_tasks.append(asyncio.create_task(drain()))

    mic = BacklogMic(pcm, trigger, args.backlog, args.rate)
    pc.addTrack(mic)
    try:
        await pc.setLocalDescription(await pc.createOffer())
        mark("offer_ready")
        body = {
            "session": {
                "model": "gpt-live-1",
                "instructions": args.instructions,
            },
            "transport": {"type": "webrtc", "sdp": pc.localDescription.sdp},
        }
        if args.wake_policy:
            policy = {"type": args.wake_policy}
            if args.vad_threshold is not None:
                policy["vad_threshold"] = args.vad_threshold
            body["session"]["wake_policy"] = policy
        if args.idle_timeout is not None:
            body["session"]["idle_timeout_s"] = args.idle_timeout
        async with httpx.AsyncClient(timeout=20) as http:
            r = await http.post(
                "https://api.openai.com/v1/live/sessions",
                headers={"Authorization": "Bearer " + os.environ["OPENAI_API_KEY"]},
                json=body,
            )
        if r.status_code not in (200, 201):
            raise SystemExit(f"create failed HTTP {r.status_code}: {r.text[:400]}")
        res = r.json()
        mark("answer")
        await pc.setRemoteDescription(RTCSessionDescription(res["transport"]["sdp"], "answer"))
        await asyncio.wait_for(trigger.wait(), 20)
        await asyncio.wait_for(started.wait(), 20)
        # Wait for the prompt to be fully sent, then for the reply to settle.
        while mic.prompt_end_wall is None:
            await asyncio.sleep(0.05)
        mark("prompt_sent")
        deadline = time.monotonic() + args.linger
        last_len = -1
        while time.monotonic() < deadline:
            await asyncio.sleep(0.5)
            if first_out_wall and len(out) == last_len and time.monotonic() - first_out_wall > 3:
                break
            last_len = len(out)
        # Stay connected (sending silence) to watch standby and re-prompts.
        if args.repeat_after > 0:
            # A follow-up after a quiet gap (e.g. after standby paused).
            await asyncio.sleep(args.repeat_after)
            out_before = len(out)
            mark("repeat_start")
            mic.repeat_k = mic.k + 1
            while mic.repeat_end_wall is None:
                await asyncio.sleep(0.05)
            for _ in range(200):
                if len(out) > out_before:
                    marks["repeat_reply_latency_s"] = round(time.monotonic() - mic.repeat_end_wall, 2)
                    break
                await asyncio.sleep(0.05)
        if args.hold > 0:
            await asyncio.sleep(args.hold)
        mark("close_sent")
        if channel.readyState == "open":
            channel.send(json.dumps({"type": "session.close"}))
            try:
                await asyncio.wait_for(closed.wait(), 6)
            except asyncio.TimeoutError:
                pass
    finally:
        for t in sink_tasks:
            t.cancel()
        await pc.close()

    trig_wall = mic.t_trig
    result = {
        "label": args.label,
        "trigger": args.trigger,
        "rate": args.rate,
        "backlog_s": args.backlog,
        "prompt_s": round(prompt_s, 2),
        "marks": marks,
        "catchup_s": round(mic.caught_up_wall - trig_wall, 2) if mic.caught_up_wall and trig_wall else None,
        "reply_latency_s": round(first_out_wall - mic.prompt_end_wall, 2) if first_out_wall and mic.prompt_end_wall else None,
        "input_transcript": "".join(inp).strip(),
        "input_span_ms": [inp_times[0][0], inp_times[-1][1]] if inp_times else None,
        "output_transcript": "".join(out).strip(),
        "timeline": timeline,
        "event_types": sorted(seen_types),
        "errors": errors,
    }
    print(json.dumps(result, ensure_ascii=False))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--wav", required=True)
    p.add_argument("--backlog", type=float, default=2.0)
    p.add_argument("--rate", type=float, default=1.0, help="backlog drain speed; 0 = instant")
    p.add_argument("--trigger", choices=["channel", "connected", "started"], default="started")
    p.add_argument("--linger", type=float, default=15)
    p.add_argument("--repeat-after", type=float, default=0, help="play the prompt again after this quiet gap")
    p.add_argument("--hold", type=float, default=0, help="seconds to stay after the reply settles")
    p.add_argument("--wake-policy", choices=["speech"], help="standby: wait for speech before inference")
    p.add_argument("--vad-threshold", type=float)
    p.add_argument("--idle-timeout", type=int, help="standby: idle_timeout_s (5-60)")
    p.add_argument("--label", default="")
    p.add_argument("--instructions", default=(
        "Eres un asistente de voz. Responde siempre en español, en una o dos frases, "
        "y contesta a todas las preguntas que haga el usuario."))
    asyncio.run(run(p.parse_args()))


if __name__ == "__main__":
    main()
