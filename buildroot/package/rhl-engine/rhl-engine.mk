################################################################################
#
# rhl-engine
#
# The Xash3D FWGS engine (xash3d/), software renderer only, on this
# repository's hardware layer (src/platform).
#
#   /usr/lib/rhl          the engine
#   /usr/share/rhl        the engine's read-only data folder (XASH3D_RODIR):
#                         its own artwork here, the game code from
#                         rhl-gamecode. The user's files are on the card.
#
################################################################################

RHL_ENGINE_VERSION = 0.1
RHL_ENGINE_SITE = $(BR2_EXTERNAL_RASPBERRY_HALF_LIFE_PATH)/../xash3d
RHL_ENGINE_SITE_METHOD = local
RHL_ENGINE_LICENSE = GPL-3.0+
RHL_ENGINE_LICENSE_FILES = COPYING
RHL_ENGINE_DEPENDENCIES = libdrm alsa-lib host-pkgconf host-python3

# (the link, which would get in the way of the files copied over it)
RHL_ENGINE_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = \
	--exclude=/engine/platform/rpi/hw --exclude=/build

# The hardware layer is a link in the repository: bring in the real files.
define RHL_ENGINE_COPY_PLATFORM
	# (Buildroot copies the sources but leaves deleted ones: this only deletes)
	rsync -a --delete --existing --ignore-existing \
		--exclude=/build --exclude=/inst --exclude='/.*' --exclude=/COPYING \
		--exclude=/engine/platform/rpi/hw --exclude=__pycache__ \
		$(RHL_ENGINE_SITE)/ $(@D)/
	rsync -a --delete $(BR2_EXTERNAL_RASPBERRY_HALF_LIFE_PATH)/../src/platform/ \
		$(@D)/engine/platform/rpi/hw/
	cp $(BR2_EXTERNAL_RASPBERRY_HALF_LIFE_PATH)/../LICENSE $(@D)/COPYING
endef
RHL_ENGINE_POST_RSYNC_HOOKS += RHL_ENGINE_COPY_PLATFORM

RHL_ENGINE_WAF = cd $(@D) && $(TARGET_MAKE_ENV) $(TARGET_CONFIGURE_OPTS) \
	PKGCONFIG="$(PKG_CONFIG_HOST_BINARY)" $(HOST_DIR)/bin/python3 ./waf

define RHL_ENGINE_CONFIGURE_CMDS
	$(RHL_ENGINE_WAF) configure -T release --enable-rpi=drm \
		--enable-bundled-deps --enable-stbtt --disable-werror
endef

define RHL_ENGINE_BUILD_CMDS
	$(RHL_ENGINE_WAF) build -j$(PARALLEL_JOBS)
endef

define RHL_ENGINE_INSTALL_TARGET_CMDS
	rm -rf $(@D)/inst
	$(RHL_ENGINE_WAF) install --destdir=$(@D)/inst
	mkdir -p $(TARGET_DIR)/usr/lib/rhl $(TARGET_DIR)/usr/share/rhl/valve
	$(INSTALL) -m 0755 $(@D)/inst/xash3d $(@D)/inst/*.so $(TARGET_DIR)/usr/lib/rhl/
	$(INSTALL) -m 0644 $(@D)/inst/valve/extras.pk3 $(TARGET_DIR)/usr/share/rhl/valve/
endef

$(eval $(generic-package))
