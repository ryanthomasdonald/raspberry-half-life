#!/usr/bin/env bash
# Make an "engine" folder from the last scripts/build.sh: copied onto the
# HALFLIFE drive of a test image, it replaces the engine without a new image.
#
#   scripts/engine-update.sh [OUTDIR]      (default: dist/engine)
#
# To go back to the image's own engine, delete the folder from the card.
#
# It also holds the launcher: rhl.env (a script the launcher reads) can swap it
# in. The rhl.env written beside the folder does so, which also makes test1 and
# test2, whose launchers don't know the folder, use it.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-${ROOT}/dist/engine}"
TARGET="${ROOT}/output-${RHL_BOARD:-pi4}/target"
if [ -n "$(find "${ROOT}/xash3d" "${ROOT}/src" -newer "${TARGET}/usr/lib/rhl/libxash.so" -name '*.[ch]' | head -1)" ]; then
	echo "The engine's sources are newer than the last build: run scripts/build.sh rhl-engine-rebuild all" >&2
	exit 1
fi
rm -rf "${OUT}"; mkdir -p "${OUT}"
cp "${TARGET}"/usr/lib/rhl/* "${OUT}/"
cp "${TARGET}/usr/bin/rhl-launch" "${OUT}/"
cut -d' ' -f1 "${TARGET}/etc/rhl-version" > "${OUT}/version.txt"
echo "${RHL_BOARD:-pi4}" > "${OUT}/board.txt"
# With questions for the Pi: at its first start it answers them, in slow-frames.txt
[ -z "${RHL_MEASURE:-}" ] || cp "${ROOT}/scripts/measure.txt" "${OUT}/"
echo "${OUT}: $(cat "${OUT}/version.txt")"

{
	cat "${TARGET}/../images/rhl.env" # (with the board's own defaults)
	cat <<'X'

# Test updates: use the launcher in the "engine" folder instead of the image's.
if [ -r /boot/engine/rhl-launch ] && [ ! -e /etc/rhl-release ] \
	&& ! cmp -s /boot/engine/rhl-launch /usr/bin/rhl-launch; then
	cp /boot/engine/rhl-launch /tmp/rhl-launch.new
	chmod 755 /tmp/rhl-launch.new
	mount --bind /tmp/rhl-launch.new /usr/bin/rhl-launch \
		&& exec /usr/bin/rhl-launch
fi
X
} > "$(dirname "${OUT}")/rhl.env"
sh -n "$(dirname "${OUT}")/rhl.env"
