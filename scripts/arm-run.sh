#!/usr/bin/env bash
# Run the engine as built for the Pi, on this PC, drawing to PPM files: to see
# what only happens on ARM. In step with a PC build, pixel for pixel, but for
# what the game code leaves to chance.
#
#   scripts/arm-run.sh GAMEDIR [engine arguments]
#
# Needs qemu-aarch64-static, and output-pi4 from scripts/build.sh (its compiler,
# libraries and game code). The build goes to build-arm. The variables are
# pc-run.sh's: RHL_FAKE_OUT, RHL_FAKE_FRAME, RHL_TEST_COMMANDS...
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GAME="$(cd "$1" && pwd)"; shift
OUT="${RHL_ARM_BUILD:-${ROOT}/build-arm}"
HOST="${ROOT}/output-pi4/host/bin" TARGET="${ROOT}/output-pi4/target"
mkdir -p "${OUT}"

rsync -a --delete --exclude=/build --exclude=/run --exclude='/.lock-waf*' --exclude='/.waf3*' \
	--exclude='/*.log' --exclude=/engine/platform/rpi/hw "${ROOT}/xash3d/" "${OUT}/"
rsync -a --delete "${ROOT}/src/platform/" "${OUT}/engine/platform/rpi/hw/"
(
	cd "${OUT}"
	export CC="${HOST}/aarch64-linux-gcc" CXX="${HOST}/aarch64-linux-g++" AR="${HOST}/aarch64-linux-ar"
	export STRIP="${HOST}/aarch64-linux-strip" PKGCONFIG="${HOST}/pkg-config"
	[ -f build/config.log ] || ./waf configure -T release --enable-rpi=ppm --enable-bundled-deps \
		--enable-stbtt --disable-werror > configure.log 2>&1 || { tail -20 configure.log; exit 1; }
	./waf build -j"${JOBS:-$(nproc)}" > build.log 2>&1 || { grep -E "error|undefined" build.log | head -30; exit 1; }
	./waf install --destdir="${OUT}/run" >> build.log 2>&1
)

cd "${OUT}/run"
VARS=(-E "XASH3D_BASEDIR=${GAME}" -E "XASH3D_RODIR=${TARGET}/usr/share/rhl" -E HOME=/tmp
	-E "LD_LIBRARY_PATH=${PWD}:${TARGET}/lib:${TARGET}/usr/lib")
for v in $(compgen -e RHL_); do VARS+=(-E "${v}=${!v}"); done
exec qemu-aarch64-static -L "${TARGET}" "${VARS[@]}" ./xash3d -ref soft -noip -nosound "$@"
