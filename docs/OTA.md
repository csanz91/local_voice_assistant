# OTA firmware updates

Chasqui updates over the air with the same protocol as IotCloud-arduino-lib
(`src/ota.cpp`), so IotCloud2's firmware-release API, rollout rings and rollback
tracking work for it unchanged.

## How it works

- **Connection.** `device_mqtt.c` holds the one MQTT connection to the IotCloud
  broker, configured by the provisioned `announce` block. The topic prefix
  `v1/{location}/{device}/` and the client id come from the announce topic,
  because the MQTT token is issued for that device id, not the board's MAC.
- **Presence.** On every connect it publishes `status` (`online`, with an
  `offline` last will), `ip`, `version`, `model` (`CHASQUI`),
  `lib_version` (`1.3.0`, the protocol level IotCloud2 requires for staged
  rollouts) and `reboot_reason`, all retained. It also publishes `health`
  every 5 minutes.
- **Requests.** A version arrives on `{prefix}ota/update` (retained, staged
  rollouts) or `v1/ota/update/CHASQUI` (model-wide). `ota.c` answers some
  requests right away: same version → ignored; older → 409; a version that
  already rolled back on this device → 410. Anything else waits for the idle
  loop, so a voice session is never interrupted.
- **Install.** With wake detection stopped and the ring on THINKING, it
  downloads `https://ota.iotcloud.es/CHASQUI/{version}`. The server's
  self-signed certificate is pinned (`main/certs/ota_iotcloud_es.pem`, valid
  to 2124). Before writing anything it checks the image header: project
  `chasqui`, and the version that was requested. On success it reports 200
  and restarts. On failure it reports 400 and detection resumes.
- **Confirmation.** The new image boots pending verification. `ota.c` confirms
  it, and reports 200 "New image confirmed", once the boot reached BOOT OK and
  MQTT has stayed up for 60 s. If that hasn't happened 10 minutes after boot,
  it reports 500 (when online) and rolls back. A panic or watchdog reset before
  confirmation makes the bootloader roll back on its own. No update is
  accepted while the running image is unconfirmed, because the other slot is
  the rollback target.
- **Status.** Results go to `{prefix}ota/status` as
  `{"code","message","requestedVersion"}`, stored by IotCloud2 in
  `device_ota_events`.

## Flash layout

`partitions.csv`: `nvs` and `phy_init` at their original offsets, so
provisioning survives the USB flash. Then two 3.875 MB app slots (`ota_0`,
`ota_1`), `otadata` and `coredump`. Rollback is a bootloader option
(`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`), so changing the layout or the
bootloader still needs a USB flash with `make flash PORT=...`.

Always flash the whole set (`make flash` or `make fw-flash`). After an OTA the
board may boot from `ota_1`. An app-only flash (`idf.py app-flash`) writes
`ota_0` and leaves `otadata` pointing at `ota_1`, so the new image never runs.
`make flash` rewrites `otadata` and boots `ota_0`.

## Releasing a version

`tools/ota.sh` wraps IotCloud-devices' `upload_ota.sh` / `deploy_ota.sh`. It
expects that checkout next to this repo; set `IOTCLOUD_DEVICES_DIR` if it's
elsewhere.

1. Bump `firmware/version.txt` (for example `v1.0.2`) and commit. That string is
   the image's version, the upload path and the rollout version.
2. Roll out to one device (or `canary` / `early`):

   ```bash
   make ota-release TARGET=sebastian-1c29043e06ac
   ```

   This builds, checks the image header (`chasqui` at that version), uploads
   it with `--immutable` (a version can't be replaced by a different image), and
   rolls it out. It refuses to run with uncommitted changes (`ALLOW_DIRTY=1`
   overrides). Add `--dry-run` via `tools/ota.sh release <target> --dry-run`
   to build and check without uploading.
3. Watch the result in syslog (`ota:` lines) and in the device's OTA events:
   200 "Update finished", then 200 "New image confirmed" about a minute after
   the restart.
4. Promote the same upload to every CHASQUI device: `make ota-promote`.

A version that rolled back can't be deployed again. Ship a newer one.
