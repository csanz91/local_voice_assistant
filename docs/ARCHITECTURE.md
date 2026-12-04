# Firmware architecture

The common boot path initializes the board, serial provisioning, device identity,
profiles, XVF firmware/DSP and LED UI. TinyUSB takes the shared USB PHY after a
5-second provisioning window (extended by configuration read). The active profile
then selects LiveKit conversation mode or a standalone USB microphone.

Conversation flow:

1. The local wake word detector ("ok chaski") consumes LEFT/comms I2S audio and fills pre-roll.
2. A wake requests a session at the complete provisioned HTTPS endpoint, using
   the owner-issued, voice-scoped device bearer credential.
3. LiveKit connects using the response's WSS URL and short-lived token. The
   application waits for room/agent readiness before handing microphone ownership
   from wake detection to the live capture path.
4. Bounded raw PCM pre-roll uses the native RoomIO stream and the published mic
   SID after `roomio_audio` appears. RoomIO preserves pre-roll-before-live order.
5. The standard `lk.agent.state` attribute drives LEDs and half-duplex gating.
   Wake flushes and gates the renderer, and a reliable correlated request invokes
   the normal agent interruption API. Local drain bounds, disconnect and
   silence/max-duration watchdogs govern recovery.
6. Clean teardown resets the gates and returns to local wake listening. The
   watchdog bounds blocking transport calls.

Profile mode `gpt_live` replaces steps 3–5 with a direct GPT-Live WebRTC peer
(`live_peer.c`). The wake endpoint returns the SDP answer, and the `oai-events`
data channel drives the LEDs and the gate through `core/live_events.zig`.

- **Wake backlog.** GPT-Live only takes input audio from the RTP track. After
  `session.started`, `mic_src` replays the pre-roll ring, starting 200 ms
  before detection. It is upsampled to 48 kHz and sent at up to 3x real time
  until it catches up, then switches to live I2S (`core/backlog_core.zig`).
- **Idle close.** The server closes idle sessions after the template's
  `user_away_timeout`, like the LiveKit agent, and the device tears down on
  `session.closed`. The device's 60 s silence timer remains a watchdog only.
- **Planned standby window.** Pause after the away timeout, close at about
  20 s, and show a paused LED state on `session.paused`. See IoTCloud's
  `voice/docs/architecture/live-device-sessions.md` for the plan and the probe
  results (`tools/protocol/probe_gpt_live_burst.py`).

**Spoken reminders.** `device_mqtt.c` keeps a plain MQTT connection to the
IoTCloud broker (provisioned `announce` block); `announce.c` queues (up to four)
the clip ids published on the speaker sensor's `aux/announce` topic. The idle wake loop
polls the queue, downloads each clip (48 kHz mono s16le PCM) with the device
credential into PSRAM, and writes it to the I2S TX widened to 32-bit stereo at
80% volume (the device sits by the door). A wake heard during
playback starts its session when the clip ends.

**Firmware updates.** The same connection reports presence and takes OTA
requests (`ota.c`). Updates install only while idle, from two app slots, with
bootloader rollback unless the new image proves healthy. See [OTA](OTA.md).

`core/session_reducer.zig` owns host-tested session transitions;
`core/arbiter_core.zig` controls USB ownership hysteresis. In agent mode, sustained
host capture causes clean session teardown and gives the microphone to USB.
After host capture stops, wake detection resumes. `usb_mic` profiles keep the
microphone without creating sessions and can disable WiFi completely.

The board keeps separate I2S RX/TX ports, LEFT/comms capture, codec setup and XVF
AEC fallback. PSRAM holds large buffers and the wake arena; scarce internal
DMA RAM remains available to USB/WiFi/TLS. See [FIRMWARE](FIRMWARE.md),
[AEC](AEC.md), [USB_MIC](USB_MIC.md) and [PROTOCOL](PROTOCOL.md).

Only USB provisioning and local profile selection modify persistent settings.
There is no fleet polling, UDP adoption, meeting recording path or production
backend in this repository. IoTCloud owns credential issuance, normal session
creation and the small opt-in wake handler; audio processing stays in RoomIO.
