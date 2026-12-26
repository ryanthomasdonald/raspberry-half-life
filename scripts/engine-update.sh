#!/usr/bin/env bash
# Make an "engine" folder from the last scripts/build.sh: copied onto the
# HALFLIFE drive of a test image, it replaces the engine without a new image.
#
#   scripts/engine-update.sh [OUTDIR]      (default: dist/engine)
#
# To go back to the image's own engine, delete the folder from the card.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-${ROOT}/dist/engine}"
TARGET="${ROOT}/output-${RHL_BOARD:-pi4}/target"
rm -rf "${OUT}"; mkdir -p "${OUT}"
cp "${TARGET}"/usr/lib/rhl/* "${OUT}/"
cut -d' ' -f1 "${TARGET}/etc/rhl-version" > "${OUT}/version.txt"
echo "${OUT}: $(cat "${OUT}/version.txt")"
