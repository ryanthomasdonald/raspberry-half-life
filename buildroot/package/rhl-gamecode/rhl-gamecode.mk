################################################################################
#
# rhl-gamecode
#
# Half-Life's own game code: Valve's Half-Life 1 SDK as maintained by FWGS
# (hlsdk-portable), which also builds for 64-bit ARM. Fetched, not kept in
# this repository, because its licence (Valve's, "for free only") isn't the
# GPL. The user's valve folder holds Valve's own builds for PCs (hl.dll,
# hl.so); the engine looks for hl_arm64.so, which is this one.
#
################################################################################

RHL_GAMECODE_VERSION = 7e48ed44f9283457b1e5521bd50338bc441aa412
RHL_GAMECODE_SITE = https://github.com/FWGS/hlsdk-portable
RHL_GAMECODE_SITE_METHOD = git
RHL_GAMECODE_GIT_SUBMODULES = YES
RHL_GAMECODE_LICENSE = Half Life 1 SDK LICENSE
RHL_GAMECODE_LICENSE_FILES = LICENSE
RHL_GAMECODE_REDISTRIBUTE = YES
RHL_GAMECODE_DEPENDENCIES = host-python3

RHL_GAMECODE_WAF = cd $(@D) && $(TARGET_MAKE_ENV) $(TARGET_CONFIGURE_OPTS) \
	$(HOST_DIR)/bin/python3 ./waf

define RHL_GAMECODE_CONFIGURE_CMDS
	$(RHL_GAMECODE_WAF) configure -T release
endef

define RHL_GAMECODE_BUILD_CMDS
	$(RHL_GAMECODE_WAF) build -j$(PARALLEL_JOBS)
endef

define RHL_GAMECODE_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/build/dlls/hl_arm64.so \
		$(TARGET_DIR)/usr/share/rhl/valve/dlls/hl_arm64.so
	$(INSTALL) -D -m 0755 $(@D)/build/cl_dll/client_arm64.so \
		$(TARGET_DIR)/usr/share/rhl/valve/cl_dlls/client_arm64.so
	$(INSTALL) -D -m 0644 $(@D)/LICENSE \
		$(TARGET_DIR)/usr/share/rhl/LICENSE.half-life-sdk
endef

$(eval $(generic-package))
