#!/bin/bash
# Raspberry Half-Life post-image: assembles the boot partition and sdcard.img.
#
# Boot (FAT32, 3 GiB, "HALFLIFE"): firmware config, kernel, device trees,
#   overlays, rhl.env and the Half-Life folder, where the user copies their
#   own "valve" folder (about 630 MB; about 1.4 GB with Opposing Force, Blue
#   Shift and Team Fortress Classic); settings and saves go there too.
# Root (ext4): the Buildroot root filesystem.
set -euo pipefail

BOARD_DIR="$(dirname "$0")"
GENIMAGE_CFG="${BINARIES_DIR}/genimage.cfg"
GENIMAGE_TMP="${BUILD_DIR}/genimage.tmp"

# The game goes on the FAT partition so it can be managed from any PC. It is
# the user's own and never in this repository: the image has an empty folder
# with a note. (A development card can start with the game: RHL_GAME_DIR
# names a folder holding "valve", copied in here.)
rm -rf "${BINARIES_DIR}/Half-Life"
mkdir -p "${BINARIES_DIR}/Half-Life"
cp "${BOARD_DIR}/bootfs/Half-Life/README.txt" "${BINARIES_DIR}/Half-Life/"
if [ -n "${RHL_GAME_DIR:-}" ]; then
	echo "post-image: copying the game from ${RHL_GAME_DIR}: do not share this image"
	cp -r "${RHL_GAME_DIR}/valve" "${BINARIES_DIR}/Half-Life/"
fi
cp "${BOARD_DIR}/bootfs/rhl.env" "${BINARIES_DIR}/rhl.env"
# Per-board defaults: board/<board>/rhl.env (the board being the folder
# of the defconfig's config.txt), if there is one, replaces the matching
# KEY=value lines (the Pi 5, which has no jack, picks its sound card
# automatically).
FW_CONFIG="$(sed -n 's/^BR2_PACKAGE_RPI_FIRMWARE_CONFIG_FILE="\(.*\)"$/\1/p' "${BR2_CONFIG}")"
BOARD_ENV="${BOARD_DIR}/../$(basename "$(dirname "${FW_CONFIG}")")/rhl.env"
if [ -n "${FW_CONFIG}" ] && [ -f "${BOARD_ENV}" ]; then
	# (not a pipe into the loop: its exit must stop the build)
	while IFS= read -r line; do
		key="${line%%=*}"
		if ! grep -q "^${key}=" "${BINARIES_DIR}/rhl.env"; then
			echo "post-image: ${key} (from ${BOARD_ENV}) is not in rhl.env" >&2
			exit 1
		fi
		# (| as the delimiter; escape the replacement's \ & |)
		val="$(printf '%s' "${line}" | sed 's/[\\&|]/\\&/g')"
		sed -i "s|^${key}=.*|${val}|" "${BINARIES_DIR}/rhl.env"
	done < <(grep -E '^[A-Z_][A-Z0-9_]*=' "${BOARD_ENV}")
fi

FILES=()
for f in "${BINARIES_DIR}"/*.dtb "${BINARIES_DIR}"/rpi-firmware/*; do
	FILES+=( "${f#${BINARIES_DIR}/}" )
done
FILES+=( Image rhl.env Half-Life )

{
	echo 'image boot.vfat {'
	echo '	vfat {'
	echo '		label = "HALFLIFE"'
	echo '		files = {'
	for f in "${FILES[@]}"; do
		echo "			\"${f}\","
	done
	echo '		}'
	echo '	}'
	echo '	size = 3G'
	echo '}'
	echo
	echo 'image sdcard.img {'
	echo '	hdimage {'
	echo '	}'
	echo '	partition boot {'
	echo '		partition-type = 0xC'
	echo '		bootable = "true"'
	echo '		image = "boot.vfat"'
	echo '	}'
	echo '	partition rootfs {'
	echo '		partition-type = 0x83'
	echo '		image = "rootfs.ext4"'
	echo '	}'
	echo '}'
} > "${GENIMAGE_CFG}"

trap 'rm -rf "${ROOTPATH_TMP}"' EXIT
ROOTPATH_TMP="$(mktemp -d)"
rm -rf "${GENIMAGE_TMP}"

genimage \
	--rootpath "${ROOTPATH_TMP}" \
	--tmppath "${GENIMAGE_TMP}" \
	--inputpath "${BINARIES_DIR}" \
	--outputpath "${BINARIES_DIR}" \
	--config "${GENIMAGE_CFG}"
