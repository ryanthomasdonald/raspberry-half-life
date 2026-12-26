#!/usr/bin/env bash
# Load maps one after another in the PC build, look all around in each, and
# report crashes and frame times.
#
#   scripts/map-sweep.sh GAMEDIR [map ...]     (default: the whole campaign)
#
# GAMEDIR as for pc-run.sh. JOBS runs at once (default 3); FRAMES per map
# (default 400). Logs and a picture of each map go to OUT (default
# build-pc/sweep).
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GAME="$1"; shift
export OUT="${OUT:-${ROOT}/build-pc/sweep}" FRAMES="${FRAMES:-400}" ROOT GAME
mkdir -p "${OUT}"; rm -f "${OUT}"/*.log "${OUT}"/*.ppm
if [ $# -eq 0 ]; then
	set -- $(cd "${GAME}/valve/maps" && ls | grep -E '^(t0a|c[0-5]a).*\.bsp$' | sed 's/\.bsp$//')
fi
one() {
	m="$1"
	RHL_TEST_COMMANDS="20:cl_yawspeed 90;21:+left;$((FRAMES / 2)):+lookdown" \
	RHL_FAKE_PANEL="${RHL_FAKE_PANEL:-800x600}" RHL_SCALE_BANDS=1 RHL_AUDIO=0 RHL_STATS=off \
	RHL_FAKE_FRAME="${FRAMES}" RHL_FAKE_OUT="${OUT}/${m}.ppm" \
		timeout "${LIMIT:-60}" "${ROOT}/scripts/pc-run.sh" "${GAME}" -nosound -nowriteconfig +sw_threads 4 +skill 2 +map "${m}" \
		> "${OUT}/${m}.log" 2>&1
	st=$?
	if [ $st -eq 0 ] && [ -s "${OUT}/${m}.ppm" ]; then echo "ok   ${m}"; else echo "FAIL ${m} (status ${st})"; fi
}
export -f one
printf '%s\n' "$@" | xargs -P "${JOBS:-3}" -I{} bash -c 'one {}' | sort | tee "${OUT}/results.txt" | grep -v '^ok' || true
echo "$(grep -c '^ok' "${OUT}/results.txt") of $# maps ok"
