#!/usr/bin/env bash
# Release Chasqui firmware over the air through IotCloud-devices' OTA tools
# (upload_ota.sh / deploy_ota.sh on csm-server). See docs/OTA.md.
#
#   tools/ota.sh release <target> [--dry-run]
#       Build, check the image, upload it (immutable) and roll it out to
#       <target>: a device id (or comma-separated ids), canary or early.
#   tools/ota.sh promote [--dry-run]
#       Deploy the already uploaded version to every CHASQUI device.
#
# The version is firmware/version.txt; the model is CHASQUI_MODEL in
# firmware/main/ota_policy.h. IOTCLOUD_DEVICES_DIR points at the IotCloud-devices
# checkout (default: next to this repo). A release needs a clean git tree, so
# every uploaded version maps to a commit (ALLOW_DIRTY=1 overrides).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEVICES_DIR="${IOTCLOUD_DEVICES_DIR:-$ROOT/../IotCloud-devices}"
VERSION="$(tr -d '[:space:]' < "$ROOT/firmware/version.txt")"
MODEL="$(sed -n 's/^#define CHASQUI_MODEL "\(.*\)"$/\1/p' "$ROOT/firmware/main/ota_policy.h")"
IMAGE="$ROOT/firmware/build/chasqui.bin"

usage() {
    sed -n '4,10p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

[[ $# -ge 1 ]] || usage
command="$1"
shift
target=""
dry_run=false
for arg in "$@"; do
    case "$arg" in
        --dry-run) dry_run=true ;;
        -*) usage ;;
        *) [[ -z "$target" ]] || usage; target="$arg" ;;
    esac
done

[[ -n "$MODEL" ]] || { echo "[ota] CHASQUI_MODEL not found in ota_policy.h" >&2; exit 1; }
[[ -n "$VERSION" ]] || { echo "[ota] firmware/version.txt is empty" >&2; exit 1; }
[[ -f "$DEVICES_DIR/tools/upload_ota.sh" ]] || {
    echo "[ota] IotCloud-devices not found at $DEVICES_DIR (set IOTCLOUD_DEVICES_DIR)" >&2
    exit 1
}

run() {
    echo "+ $*"
    "$dry_run" || "$@"
}

case "$command" in
release)
    [[ -n "$target" ]] || { echo "[ota] release needs a target: <device-id>[,<id>...], canary or early" >&2; exit 2; }
    if [[ "$target" == all ]]; then
        echo "[ota] roll out to a device or ring first, then: tools/ota.sh promote" >&2
        exit 2
    fi
    if [[ -n "$(git -C "$ROOT" status --porcelain)" && "${ALLOW_DIRTY:-}" != 1 ]]; then
        echo "[ota] uncommitted changes: commit first, so $VERSION maps to a commit (ALLOW_DIRTY=1 overrides)" >&2
        exit 1
    fi
    "$ROOT/tools/idf.sh" -C "$ROOT/firmware" build
    # esp_app_desc_t sits right after the image and first segment headers
    # (offset 32): magic, then version at +16 and project_name at +48.
    python3 - "$IMAGE" "$VERSION" <<'EOF'
import struct, sys
data = open(sys.argv[1], "rb").read(32 + 256)
magic, = struct.unpack_from("<I", data, 32)
version = data[48:80].split(b"\0")[0].decode()
project = data[80:112].split(b"\0")[0].decode()
if magic != 0xABCD5432 or project != "chasqui" or version != sys.argv[2]:
    sys.exit(f"[ota] image is {project!r} {version!r}, expected 'chasqui' {sys.argv[2]!r}")
print(f"[ota] image: {project} {version}")
EOF
    run bash "$DEVICES_DIR/tools/upload_ota.sh" --immutable "$IMAGE" "$MODEL" "$VERSION" "$target"
    ;;
promote)
    [[ -z "$target" ]] || usage
    run bash "$DEVICES_DIR/tools/deploy_ota.sh" "$MODEL" "$VERSION"
    ;;
*)
    usage
    ;;
esac
