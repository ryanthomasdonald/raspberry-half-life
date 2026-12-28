#!/usr/bin/env bash
# Build the engine and the game code for this Linux PC, for tests without a
# Pi: the screen is written to PPM files, the sound to a WAV file.
#
#   scripts/pc-build.sh              build into build-pc/run
#   scripts/pc-run.sh ...            then run it (see that script)
#
# The game code (Valve's Half-Life SDK, as maintained by FWGS) is fetched at
# the commit buildroot/package/rhl-gamecode pins.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${RHL_PC_BUILD:-${ROOT}/build-pc}"
JOBS="${JOBS:-$(nproc)}"
MK="${ROOT}/buildroot/package/rhl-gamecode/rhl-gamecode.mk"
SDK_URL="$(sed -n 's/^RHL_GAMECODE_SITE = //p' "${MK}")"
SDK_REV="$(sed -n 's/^RHL_GAMECODE_VERSION = //p' "${MK}")"
mkdir -p "${OUT}"

if [ "$(git -C "${OUT}/gamecode" rev-parse HEAD 2>/dev/null || true)" != "${SDK_REV}" ]; then
	rm -rf "${OUT}/gamecode"
	git init -q "${OUT}/gamecode"
	git -C "${OUT}/gamecode" fetch -q --depth 1 "${SDK_URL}" "${SDK_REV}"
	git -C "${OUT}/gamecode" checkout -q FETCH_HEAD
	git -C "${OUT}/gamecode" submodule update -q --init --depth 1 freevgui
fi
# with our patches, as Buildroot applies them
PATCHES="$(cat "${MK%/*}"/*.patch | sha256sum)"
if [ "$(cat "${OUT}/gamecode/.rhl-patches" 2>/dev/null || true)" != "${PATCHES}" ]; then
	git -C "${OUT}/gamecode" checkout -q .
	cat "${MK%/*}"/*.patch | git -C "${OUT}/gamecode" apply
	echo "${PATCHES}" > "${OUT}/gamecode/.rhl-patches"
	rm -f "${OUT}/gamecode/.rhl-built"
fi

# waf keeps its lock and cache beside the sources: work on a copy, with the
# hardware layer in place of the link to it
rsync -a --delete --exclude=/build --exclude='/.lock-waf*' --exclude='/.waf3*' \
	--exclude=__pycache__ --exclude=/engine/platform/rpi/hw "${ROOT}/xash3d/" "${OUT}/engine/"
rsync -a --delete "${ROOT}/src/platform/" "${OUT}/engine/engine/platform/rpi/hw/"

cd "${OUT}/engine"
[ -f build/config.log ] && [ -f .rhl-configured ] || {
	./waf configure -8 -T "${RHL_PC_TYPE:-release}" --enable-rpi=ppm --enable-bundled-deps \
		--enable-stbtt --disable-werror > configure.log 2>&1 || { tail -20 configure.log; exit 1; }
	touch .rhl-configured
}
./waf build -j"${JOBS}" > build.log 2>&1 || { grep -E "error|undefined" build.log | head -30; tail -5 build.log; exit 1; }
./waf install --destdir="${OUT}/run" >> build.log 2>&1

cd "${OUT}/gamecode"
if [ ! -f .rhl-built ]; then
	./waf configure -8 -T release > configure.log 2>&1 || { tail -20 configure.log; exit 1; }
	./waf build -j"${JOBS}" > build.log 2>&1 || { tail -20 build.log; exit 1; }
	touch .rhl-built
fi
# the system's own folder (/usr/share/rhl on the Pi)
mkdir -p "${OUT}/system/valve/dlls" "${OUT}/system/valve/cl_dlls"
cp build/dlls/hl*.so "${OUT}/system/valve/dlls/"
cp build/cl_dll/client*.so "${OUT}/system/valve/cl_dlls/"
mv -f "${OUT}/run/valve/extras.pk3" "${OUT}/system/valve/" 2>/dev/null || true
echo "Built: ${OUT}/run (engine), ${OUT}/system (game code)"
