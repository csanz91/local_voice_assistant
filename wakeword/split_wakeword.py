# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy"]
# ///
"""Split one recorded session (the same phrase said many times) into clips.

Record a session through "Sebastian Mic" (QuickTime .m4a or any WAV), saying
the phrase with a 3-4 s pause between takes (at least 2 s), then:

    uv run wakeword/split_wakeword.py session.m4a --label oye_chaski_1m \
        --out ~/chaski/positives --expect 50

Each take becomes <label>_NNNN.wav (16 kHz mono 16-bit, the trainer's format),
ready for the trainer's Samples bulk import (Personal or Negative).

How it splits, and why:
- A take is found by its VOICING: vowels repeat at the voice's pitch
  (80-400 Hz); footsteps, bumps, clicks and the room noise the XVF's AGC
  boosts between far takes do not. Measured on real sessions: take frames
  have a median periodicity of ~0.55, steps/noise in the gaps ~0.3. Only
  voiced stretches (--voicing) louder than the noise floor (+ --above-db)
  start a take, so steps can neither create a clip nor bridge two takes.
- Each take is then widened by plain loudness (up to --edge s per side) to
  keep its unvoiced sounds ("ch", "s", "k"), and padded by --pad.
  The written clips are NOT filtered; only where to cut is decided this way.
- Gaps shorter than --merge-gap (1 s) are bridged: "oye ... chaski" stays ONE
  clip even with a breath in the middle. A clip of just "chaski" would teach
  the model the wrong phrase. This is why takes need >= 2 s between them.
- Levels are kept as recorded: a quiet far-field take is information, not a
  defect, and the trainer does its own gain augmentation.
- Segments that are too short or too long are not cut to fit; they go to
  <out>/_review/ for you to listen to (a cough, two takes run together, ...).
"""

import argparse
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np

SR = 16000
FRAME = 320  # 20 ms analysis frames


def load(path: Path, af: str | None = None) -> np.ndarray:
    """Decode any format ffmpeg reads to 16 kHz mono float32 (optionally filtered)."""
    cmd = ["ffmpeg", "-v", "error", "-i", str(path), "-ac", "1", "-ar", str(SR)]
    if af:
        cmd += ["-af", af]
    raw = subprocess.run(cmd + ["-f", "s16le", "-"], check=True, capture_output=True).stdout
    return np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0


def periodicity(y: np.ndarray, win: int = 640) -> np.ndarray:
    """Per FRAME: peak normalized autocorrelation over 80-400 Hz pitch lags."""
    n = max(0, (len(y) - win) // FRAME)
    out = np.zeros(len(y) // FRAME, dtype=np.float32)
    lo, hi, hann = SR // 400, SR // 80, np.hanning(win)
    for b in range(0, n, 2048):  # chunked to bound memory on long sessions
        m = min(2048, n - b)
        idx = np.arange(win)[None, :] + FRAME * (b + np.arange(m))[:, None]
        ac = np.fft.irfft(np.abs(np.fft.rfft(y[idx] * hann, 2048)) ** 2)[:, :win]
        out[b: b + m] = ac[:, lo:hi].max(1) / (ac[:, 0] + 1e-12)
    return out


def speech_segments(y: np.ndarray, voiced_src: np.ndarray, above_db: float,
                    merge_gap: float, voicing: float, min_voiced: float, edge: float):
    n = len(y) // FRAME
    frames = y[: n * FRAME].reshape(n, FRAME)
    db = 10 * np.log10(np.mean(frames**2, axis=1) + 1e-10)
    floor = np.percentile(db, 10)
    loud = db > floor + above_db
    v = periodicity(voiced_src)[:n]
    v = np.pad(v, (0, n - len(v)))
    on = loud & (v > voicing)
    segs, start = [], None
    for i, v in enumerate(on):
        if v and start is None:
            start = i
        elif not v and start is not None:
            segs.append([start, i])
            start = None
    if start is not None:
        segs.append([start, n])
    min_frames = max(1, int(min_voiced * SR / FRAME))
    blips = sum(1 for s, e in segs if e - s < min_frames)
    segs = [[s, e] for s, e in segs if e - s >= min_frames]
    merged = []
    max_gap = int(merge_gap * SR / FRAME)
    for s, e in segs:
        if merged and s - merged[-1][1] <= max_gap:
            merged[-1][1] = e
        else:
            merged.append([s, e])
    # Widen by loudness alone (bounded) to keep the take's unvoiced edges.
    max_edge = int(edge * SR / FRAME)
    for seg in merged:
        k = 0
        while k < max_edge and seg[0] > 0 and loud[seg[0] - 1]:
            seg[0] -= 1
            k += 1
        k = 0
        while k < max_edge and seg[1] < n and loud[seg[1]]:
            seg[1] += 1
            k += 1
    return [(s * FRAME, e * FRAME) for s, e in merged], floor, blips


def write(path: Path, clip: np.ndarray) -> None:
    pcm = np.clip(clip * 32768.0, -32768, 32767).astype(np.int16)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes(pcm.tobytes())


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session", type=Path)
    ap.add_argument("--label", required=True, help="file prefix, e.g. oye_chaski_1m")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--expect", type=int, help="takes you said; warns on a mismatch")
    ap.add_argument("--min", type=float, default=0.4, help="shortest clip, s (default 0.4)")
    ap.add_argument("--max", type=float, default=2.5, help="longest clip, s (default 2.5; raise for long negative phrases)")
    ap.add_argument("--merge-gap", type=float, default=1.0, help="bridge pauses up to this, s (default 1.0; keep it under half the gap between takes)")
    ap.add_argument("--above-db", type=float, default=12.0, help="speech threshold over the noise floor, dB (default 12)")
    ap.add_argument("--pad", type=float, default=0.2, help="context kept on each side, s (default 0.2)")
    ap.add_argument("--band", default="250-4000", help="band used for loudness, Hz (default 250-4000)")
    ap.add_argument("--voicing", type=float, default=0.45, help="periodicity that counts as voice, 0-1 (default 0.45; lower if takes are missed, raise if noise still counts)")
    ap.add_argument("--min-voiced", type=float, default=0.08, help="ignore voiced bursts shorter than this, s (default 0.08)")
    ap.add_argument("--edge", type=float, default=0.3, help="max widening by loudness per side, s (default 0.3)")
    a = ap.parse_args()

    lo, hi = (int(v) for v in a.band.split("-"))
    y = load(a.session)
    detect = load(a.session, f"highpass=f={lo}:poles=2,highpass=f={lo}:poles=2,lowpass=f={hi}")
    voiced_src = load(a.session, f"highpass=f=100:poles=2,lowpass=f={hi}")
    segs, floor, blips = speech_segments(detect, voiced_src, a.above_db, a.merge_gap,
                                         a.voicing, a.min_voiced, a.edge)
    review = a.out / "_review"
    a.out.mkdir(parents=True, exist_ok=True)
    pad = int(a.pad * SR)
    kept = flagged = 0
    for s, e in segs:
        dur = (e - s) / SR
        clip = y[max(0, s - pad): min(len(y), e + pad)]
        if a.min <= dur <= a.max:
            kept += 1
            write(a.out / f"{a.label}_{kept:04d}.wav", clip)
        else:
            flagged += 1
            review.mkdir(exist_ok=True)
            why = "short" if dur < a.min else "long"
            write(review / f"{a.label}_{why}_{flagged:03d}_{dur:.2f}s.wav", clip)
        if np.max(np.abs(clip)) >= 0.99:
            print(f"  warning: take ending at {e / SR:.1f}s is clipped (too loud / too close)")

    print(f"session {len(y) / SR:.1f}s, noise floor {floor:.0f} dBFS, {len(segs)} segments"
          f" ({blips} short voiced bursts ignored)")
    print(f"kept {kept} clips -> {a.out}")
    if flagged:
        print(f"{flagged} to listen to -> {review}  (move good ones up, delete the rest)")
    # Compare every segment, not just the kept ones: a take split in two can
    # leave one half kept and one half flagged, matching the count by accident.
    if a.expect is not None and (len(segs) != a.expect or flagged):
        print(f"WARNING: expected {a.expect} takes, found {len(segs)} segments "
              f"({kept} kept, {flagged} flagged). Listen to _review/; tune "
              f"--above-db (lower = more sensitive) or --merge-gap.")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
