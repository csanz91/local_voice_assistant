#!/usr/bin/env bash
# Wrapper around idf.py for both native macOS/Linux hosts and devcontainer/Docker.
# - Container: idf.py is already in PATH -> runs directly.
# - Host: activates $IDF_PATH/export.sh (default ~/esp/esp-idf) using the
#   installed ESP-IDF Python venv so unrelated Python binaries in PATH
#   (PlatformIO, Homebrew) do not break environment detection.
set -euo pipefail

if ! command -v idf.py >/dev/null 2>&1; then
    TASK_IDF="${IDF_PATH:-$HOME/esp/esp-idf}"
    if [[ ! -f "$TASK_IDF/export.sh" ]]; then
        echo "[idf.sh] Missing ESP-IDF at $TASK_IDF (set IDF_PATH or install ESP-IDF)" >&2
        exit 1
    fi

    # Prepend the matching IDF python_env bin dir so detect_python.sh selects
    # the Python version the venv was actually built with.
    TASK_TOOLS="${IDF_TOOLS_PATH:-$HOME/.espressif}"
    TASK_IDF_VER=""
    if [[ -f "$TASK_IDF/tools/cmake/version.cmake" ]]; then
        TASK_IDF_MAJOR=$(sed -n 's/^set(IDF_VERSION_MAJOR \([0-9]*\)).*/\1/p' "$TASK_IDF/tools/cmake/version.cmake")
        TASK_IDF_MINOR=$(sed -n 's/^set(IDF_VERSION_MINOR \([0-9]*\)).*/\1/p' "$TASK_IDF/tools/cmake/version.cmake")
        if [[ -n "$TASK_IDF_MAJOR" && -n "$TASK_IDF_MINOR" ]]; then
            TASK_IDF_VER="${TASK_IDF_MAJOR}.${TASK_IDF_MINOR}"
        fi
    fi

    TASK_PY_BIN=""
    for TASK_PY in \
        "$TASK_TOOLS"/python_env/idf"${TASK_IDF_VER}"_py*_env/bin/python \
        "$TASK_TOOLS"/python_env/idf*_py*_env/bin/python; do
        if [[ -x "$TASK_PY" ]]; then
            TASK_PY_BIN="$(dirname "$TASK_PY")"
            break
        fi
    done
    if [[ -n "$TASK_PY_BIN" ]]; then
        export PATH="$TASK_PY_BIN:$PATH"
    fi

    TASK_LOG=$(mktemp)
    # shellcheck disable=SC1091
    if ! source "$TASK_IDF/export.sh" >"$TASK_LOG" 2>&1; then
        cat "$TASK_LOG" >&2
        rm -f "$TASK_LOG"
        exit 1
    fi
    rm -f "$TASK_LOG"
fi

canon_dir() {
    local d="${1%/}"
    if [[ -d "$d" ]]; then
        (cd "$d" && pwd -P)
    else
        printf '%s\n' "$d"
    fi
}

TASK_FW="$(canon_dir "$(dirname "$0")/../firmware")"
cd "$TASK_FW"

# Keep the committed relative livekit path in dependencies.lock so neither
# native nor Docker builds leave machine-specific absolute paths behind.
normalize_livekit_lock() {
    [[ -f dependencies.lock ]] || return 0
    python3 - <<'PY'
from pathlib import Path
import re

lock = Path("dependencies.lock")
text = lock.read_text()
updated = re.sub(
    r"""^([ \t]*path:[ \t]*)(['"]?)/[^\n]*components/livekit\2[ \t]*$""",
    r"\1../components/livekit",
    text,
    flags=re.MULTILINE,
)
if updated != text:
    lock.write_text(updated)
PY
}

normalize_livekit_lock
trap normalize_livekit_lock EXIT

# Detect -B <dir> / -B<dir> / --build-dir <dir> and whether this invocation runs
# a build/configure action so stale Docker/host caches are cleared cleanly
# without wiping build artifacts needed by read-only commands (monitor, size).
TASK_BUILD_DIR="build"
TASK_NEEDS_BUILD=0
TASK_PREV=""
for TASK_ARG in "$@"; do
    if [[ "$TASK_PREV" == "-B" || "$TASK_PREV" == "--build-dir" ]]; then
        TASK_BUILD_DIR="$TASK_ARG"
        TASK_PREV=""
        continue
    fi
    if [[ "$TASK_PREV" == "skip" ]]; then
        TASK_PREV=""
        continue
    fi
    case "$TASK_ARG" in
        -B|--build-dir) TASK_PREV="$TASK_ARG" ;;
        -B*) TASK_BUILD_DIR="${TASK_ARG#-B}" ;;
        --build-dir=*) TASK_BUILD_DIR="${TASK_ARG#--build-dir=}" ;;
        -C|-p|--port|-b|--baud|-D|-G|--generator) TASK_PREV="skip" ;;
        build|all|app|bootloader|partition-table|reconfigure|menuconfig|confserver|set-target|save-defconfig|flash|app-flash|bootloader-flash|partition-table-flash|encrypted-flash|encrypted-app-flash|dfu|dfu-flash|uf2|uf2-app)
            TASK_NEEDS_BUILD=1
            ;;
    esac
done

if (( TASK_NEEDS_BUILD )); then
    TASK_STALE=""
    if [[ -f "$TASK_BUILD_DIR/CMakeCache.txt" ]]; then
        TASK_CACHE_SRC=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$TASK_BUILD_DIR/CMakeCache.txt" | head -n1)
        if [[ -n "$TASK_CACHE_SRC" && "$(canon_dir "$TASK_CACHE_SRC")" != "$TASK_FW" ]]; then
            TASK_STALE="source=$TASK_CACHE_SRC"
        fi
    fi
    if [[ -z "$TASK_STALE" && -f "$TASK_BUILD_DIR/bootloader/CMakeCache.txt" ]]; then
        TASK_BL_SRC=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$TASK_BUILD_DIR/bootloader/CMakeCache.txt" | head -n1)
        TASK_EXPECTED_BL="$(canon_dir "${IDF_PATH:-$HOME/esp/esp-idf}/components/bootloader/subproject")"
        if [[ -n "$TASK_BL_SRC" && "$(canon_dir "$TASK_BL_SRC")" != "$TASK_EXPECTED_BL" ]]; then
            TASK_STALE="bootloader=$TASK_BL_SRC"
        fi
    fi
    if [[ -n "$TASK_STALE" ]]; then
        echo "[idf.sh] Cleaning $TASK_BUILD_DIR (cached for $TASK_STALE)" >&2
        rm -rf "$TASK_BUILD_DIR"
    fi
fi

idf.py "$@"
