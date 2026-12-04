# Activación local: «ok chaski»

Estado contrastado con el código en **2026-12-03**. El firmware incorpora un
único modelo, elegido en compilación por `ACTIVE` en
[wakeword.zig](../firmware/main/wakeword.zig):

| Modelo | Palabra | Input | Umbral / ventana | Arena PSRAM |
| --- | --- | --- | --- | --- |
| `ok_chaski` (activo) | **«ok chaski»** | `[1, 2, 40]`, una inferencia cada 20 ms | 0,96 / 5 | 64 KB provisionales |
| `okay_nabu` (reserva) | «Okay Nabu» | `[1, 3, 40]`, una inferencia cada 30 ms | 0,95 / 5 | 40 KB (36 268 B medidos) |

- `ok_chaski` (~135 KB) se entrenó el 2026-12-03 con el microWakeWord trainer
  para Apple Silicon. Umbral y ventana salen de su calibración: objetivo de
  0,25 falsas activaciones/h, *recall* 0,937 y ninguna falsa activación en
  9,7 h de ambiente. Usa los mismos ops y la misma cuantización que
  `okay_nabu`. Cambiar de modelo es una línea más una recompilación.
- Audio LEFT/comms a 48 kHz, decimado a 16 kHz mediante FIR de 19 taps.
- El shim lee del modelo los frames por inferencia y la cuantización. La
  detección es la media móvil de las últimas cinco probabilidades contra el
  umbral.
- La arena TFLite vive en **PSRAM**, dimensionada por modelo desde
  `wakeword.zig`. Se trasladó allí en `76cd441f` para que TinyUSB y LiveKit
  convivan sin agotar la RAM interna. Para `ok_chaski` hay que recortarla a la
  cifra `tensor arena: used=…` del arranque más un 10 %.
- La detección abre una sesión autenticada y entrega el pre-roll. El anillo
  retiene hasta 12 s; el envío está limitado a 2,5 s/80 KB desde `4dc968d4`.
- El pre-roll y el modo dúplex efectivo están documentados en [PROTOCOL](PROTOCOL.md).

Pendiente de validar en placa con `ok_chaski`:

- `feed_max` y `gap_max` en la telemetría de 5 s. El modelo pesa 2,3 veces más
  e infiere 1,5 veces más a menudo, y la DMA I2S solo retiene 30 ms.
- La arena realmente usada.
- «ok chaski» durante la llamada: cuelga (cierre `wake_stop`), no interrumpe.
  Solo escucha mientras el agente habla (o con el micro cerrado en half-duplex).
  Las líneas `barge window`/`barge prob spike` del log dan la probabilidad
  por ventana para ver si el modelo detecta la palabra sobre el eco.
- Que el *replay* de GPT-Live no arrastre el final de «chaski». Ese
  `WAKE_LEAD_MS = 200` se ajustó con `okay_nabu`.

Fuentes: [wakeword.zig](../firmware/main/wakeword.zig),
[mww.cpp](../firmware/components/mww/mww.cpp),
[pre_roll_core.zig](../firmware/main/core/pre_roll_core.zig) y los activos de
[wakeword/](../wakeword/README.md). Allí también están el modelo `boundary`
(final de la palabra, aún sin usar) y
[split_wakeword.py](../wakeword/split_wakeword.py), que trocea sesiones grabadas
en clips listos para entrenar.
