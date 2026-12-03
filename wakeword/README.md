# Wake word assets

The firmware embeds one model, chosen at compile time by `ACTIVE` in
[wakeword.zig](../firmware/main/wakeword.zig). Its copy in `firmware/main/` must
stay byte-identical to the one here. See [WAKE_WORD](../docs/WAKE_WORD.md).

| Model | Phrase | Status |
| --- | --- | --- |
| `ok_chaski.tflite` + `ok_chaski.json` | "ok chaski" (es) | Active. Custom, trained 2026-12-03 with the microWakeWord trainer for Apple Silicon (run `20261203T073750_529734_0000-full`). |
| `okay_nabu.tflite` + `okay_nabu.json` | "Okay Nabu" (en) | Stock fallback (Kevin Ahrendt / ESPHome). |

`ok_chaski.wake-bundle.json` is the trainer's full bundle: calibration, SHA-256
of both models, and the `wake_boundary` entry. `ok_chaski.boundary.tflite` is
that boundary model. It finds where the wake word ends, so the audio handed to
the session can start right after it. The firmware does not use it yet.

SHA-256:

- `ok_chaski.tflite`: `1ce89bf51d820138ebd97ff32e2ad91d6224cd96d49aef738c275a0ad14662cd`
- `ok_chaski.boundary.tflite`: `37bb9e02feea4d83ff31670dfd45f9cea01e2f9b1272729583a3aa57fada7601`

Use `uv run wakeword/split_wakeword.py` to split a recorded session into 16 kHz
mono WAV clips for custom model training.
