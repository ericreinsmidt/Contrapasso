################################################################################
#
# contrapasso-splash: the boot screen, with how long the boot took
#
################################################################################

CONTRAPASSO_SPLASH_VERSION = 1.0
CONTRAPASSO_SPLASH_SITE = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/package/contrapasso-splash/src
CONTRAPASSO_SPLASH_SITE_METHOD = local
CONTRAPASSO_SPLASH_LICENSE = Proprietary
# Not the splash's own: board/rgdsplus/post-image.sh compresses the kernel
# with the host's lz4, and Buildroot has no option to build host-lz4 on its
# own (a BR2_PACKAGE_HOST_LZ4 line in the defconfig was silently ignored, so
# a fresh build failed in post-image). This package is always built.
CONTRAPASSO_SPLASH_DEPENDENCIES = host-lz4 libdrm

# The boot logo, when it's on this machine: the top picture, made on the Mac
# by local/boot-logo/make-splash.py from the real Contra letters in Eric's
# ROM, so kept out of the repository, in local/; and the fire's starting
# state (local/boot-logo/fire/fire-tune.c). Without the picture the boot
# screen is the text one; without the state the fire warms up first.
CONTRAPASSO_SPLASH_DATA = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/../local/boot-logo/splash.bin
CONTRAPASSO_SPLASH_FIRE = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/../local/boot-logo/fire.bin

define CONTRAPASSO_SPLASH_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -O2 -Wall -Wextra \
		-I$(STAGING_DIR)/usr/include/libdrm \
		-o $(@D)/contrapasso-splash $(@D)/contrapasso-splash.c -ldrm
endef

define CONTRAPASSO_SPLASH_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/contrapasso-splash $(TARGET_DIR)/usr/bin/contrapasso-splash
	if [ -f $(CONTRAPASSO_SPLASH_DATA) ]; then \
		$(INSTALL) -D -m 0644 $(CONTRAPASSO_SPLASH_DATA) $(TARGET_DIR)/usr/share/contrapasso/splash.bin; \
	else \
		rm -f $(TARGET_DIR)/usr/share/contrapasso/splash.bin; \
	fi
	if [ -f $(CONTRAPASSO_SPLASH_FIRE) ]; then \
		$(INSTALL) -D -m 0644 $(CONTRAPASSO_SPLASH_FIRE) $(TARGET_DIR)/usr/share/contrapasso/fire.bin; \
	else \
		rm -f $(TARGET_DIR)/usr/share/contrapasso/fire.bin; \
	fi
endef

$(eval $(generic-package))
