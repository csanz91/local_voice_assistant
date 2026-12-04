.PHONY: check fw-test fw-fmt fw-build fw-build-docker fw-flash flash protocol-test http-test ota-release ota-promote logs
check: fw-test sdk-test protocol-test http-test provisioning-test ota-test

.PHONY: sdk-test
sdk-test:
	firmware/components/livekit/test_app/host/run.sh

fw-test:
	cd firmware && ../tools/zig.sh test core_test.zig

fw-fmt:
	tools/zig.sh fmt --check firmware/main firmware/core_test.zig firmware/build.zig

fw-build:
	tools/idf.sh build

fw-build-docker:
	tools/build_firmware_docker.sh

# Supply the board's identified port explicitly; do not flash a random device.
fw-flash:
	tools/idf.sh -p "$${PORT:?set PORT to the identified ESP32 serial port}" flash

flash:
	tools/flash.sh "$${PORT:?set PORT to the identified ESP32 serial port}"

# Over the air (docs/OTA.md): version from firmware/version.txt.
# TARGET is a device id (or comma-separated ids), canary or early.
ota-release:
	tools/ota.sh release "$${TARGET:?set TARGET to a device id, canary or early}"

ota-promote:
	tools/ota.sh promote

# Live device logs over the syslog sink (UDP 5514 on this machine).
logs:
	tools/logs.sh

protocol-test:
	python3 -m unittest discover -s tests/protocol -v

http-test:
	tools/test_session_http.sh

.PHONY: provisioning-test
provisioning-test:
	tools/test_provisioning.sh

.PHONY: ota-test
ota-test:
	cc -std=c11 -Wall -Wextra -Werror -I firmware/main tests/ota/ota_policy_test.c -o "$${TMPDIR:-/tmp}/ota-policy-test" && "$${TMPDIR:-/tmp}/ota-policy-test"
