"""Unit tests for wakeword/split_wakeword.py."""

from pathlib import Path
import sys
import tempfile
import unittest

try:
    import numpy as np
except ImportError:  # pragma: no cover
    np = None

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "wakeword"))


def _sine(duration_s: float, freq_hz: float = 200.0, amp: float = 0.4, sr: int = 16000):
    t = np.arange(int(duration_s * sr), dtype=np.float32) / sr
    return amp * np.sin(2.0 * np.pi * freq_hz * t).astype(np.float32)


@unittest.skipIf(np is None, "numpy not installed")
class SplitWakewordTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        import split_wakeword as sw

        cls.sw = sw

    def test_empty_and_short_audio_do_not_crash(self) -> None:
        cfg = self.sw.SplitConfig()
        for length in (0, 10, self.sw.FRAME - 1):
            pcm = np.zeros(length, dtype=np.float32)
            segs, floor, blips = self.sw.speech_segments(pcm, pcm, cfg)
            self.assertEqual(segs, [])
            self.assertEqual(blips, 0)
            self.assertTrue(np.isfinite(floor))

    def test_periodicity_handles_exact_window_and_voiced_tone(self) -> None:
        tone = _sine(0.04, freq_hz=200.0)  # exactly 640 samples = 1 window
        scores = self.sw.periodicity(tone)
        self.assertEqual(len(scores), 2)
        self.assertGreater(scores[0], 0.7)

        short = np.zeros(self.sw.FRAME, dtype=np.float32)  # < 640 win
        self.assertEqual(len(self.sw.periodicity(short)), 1)
        self.assertEqual(float(self.sw.periodicity(short)[0]), 0.0)

    def test_edge_widening_never_overlaps_adjacent_segments(self) -> None:
        # Two voiced bursts separated by a loud unvoiced noise gap (0.4 s)
        # that is wider than merge_gap (0.2 s) but narrower than 2 * edge (0.6 s).
        rng = np.random.default_rng(0)
        silence = np.zeros(int(1.0 * self.sw.SR), dtype=np.float32)
        voiced = _sine(0.5, freq_hz=200.0, amp=0.5)
        unvoiced_gap = rng.uniform(-0.3, 0.3, int(0.4 * self.sw.SR)).astype(np.float32)
        pcm = np.concatenate([silence, voiced, unvoiced_gap, voiced, silence])

        cfg = self.sw.SplitConfig(
            above_db=12.0,
            merge_gap=0.2,
            voicing=0.45,
            min_voiced=0.08,
            edge=0.3,
        )
        segs, _, _ = self.sw.speech_segments(pcm, pcm, cfg)
        self.assertEqual(len(segs), 2)
        self.assertLessEqual(segs[0][1], segs[1][0])

    def test_clean_previous_clips_only_removes_matching_label(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            review = out / "_review"
            review.mkdir()
            targets = [
                out / "foo_0001.wav",
                out / "foo_0052.wav",
                review / "foo_short_001_0.20s.wav",
                review / "foo_long_002_3.10s.wav",
            ]
            keepers = [
                out / "foo_bar_0001.wav",
                out / "other_0001.wav",
                review / "foo_bar_short_001_0.20s.wav",
                out / "notes.txt",
            ]
            for path in targets + keepers:
                path.write_bytes(b"x")

            self.sw.clean_previous_clips(out, "foo")

            for path in targets:
                self.assertFalse(path.exists(), f"expected {path} to be removed")
            for path in keepers:
                self.assertTrue(path.exists(), f"expected {path} to be kept")

    def test_parse_band_and_validate_label(self) -> None:
        self.assertEqual(self.sw.parse_band("250-4000"), (250, 4000))
        for bad in ("250", "4000-250", "0-4000", "250-8000", "abc-def"):
            with self.assertRaises(ValueError):
                self.sw.parse_band(bad)

        self.assertEqual(self.sw.validate_label("oye_chaski_1m"), "oye_chaski_1m")
        for bad in ("", ".", "..", "a/b", r"a\b"):
            with self.assertRaises(ValueError):
                self.sw.validate_label(bad)


if __name__ == "__main__":
    unittest.main()
