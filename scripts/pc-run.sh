#!/usr/bin/env bash
# Run the PC build (scripts/pc-build.sh) headless.
#
#   scripts/pc-run.sh GAMEDIR [engine arguments]
#
# GAMEDIR is a folder holding your Half-Life "valve" folder; settings and
# saves are written there, so use a copy. The screen goes to PPM files, the
# sound to a WAV: see src/platform/video_ppm.c and audio_wav.c for the
# RHL_FAKE_* variables. Example, 5 pictures of the first map:
#
#   RHL_FAKE_PANEL=1920x1200 RHL_FAKE_FRAME=200 RHL_FAKE_EVERY=200 \
#   RHL_FAKE_COUNT=5 RHL_FAKE_OUT=/tmp/f%d.ppm \
#     scripts/pc-run.sh ~/half-life-copy +map c1a0
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${RHL_PC_BUILD:-${ROOT}/build-pc}"
GAME="$(cd "$1" && pwd)"; shift
cd "${OUT}/run"
export XASH3D_BASEDIR="${GAME}" XASH3D_RODIR="${OUT}/system"
export LD_LIBRARY_PATH="${OUT}/run" HOME="${RHL_PC_HOME:-${TMPDIR:-/tmp}}"
exec ./xash3d -ref soft -noip "$@"
