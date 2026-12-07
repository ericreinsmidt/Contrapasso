################################################################################
#
# contrapasso-diatom: the frontend, with the RG DS Plus port
#
################################################################################

CONTRAPASSO_DIATOM_VERSION = 1.0
CONTRAPASSO_DIATOM_SITE = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/../diatom
CONTRAPASSO_DIATOM_SITE_METHOD = local
CONTRAPASSO_DIATOM_LICENSE = Proprietary
CONTRAPASSO_DIATOM_DEPENDENCIES = mesa3d-contrapasso libdrm zlib host-pkgconf

# The target's flags go in through the environment, not the command line:
# on the command line they would replace the Makefile's own CFLAGS += lines
# (its include paths) instead of being added to.
define CONTRAPASSO_DIATOM_BUILD_CMDS
	$(TARGET_MAKE_ENV) CFLAGS="$(TARGET_CFLAGS)" LDFLAGS="$(TARGET_LDFLAGS)" \
		$(MAKE) -C $(@D) PORT=rgdsplus BUILD=build/device \
		CC="$(TARGET_CC)" PKG_CONFIG="$(PKG_CONFIG_HOST_BINARY)"
endef

define CONTRAPASSO_DIATOM_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/build/device/diatom $(TARGET_DIR)/usr/bin/diatom
endef

$(eval $(generic-package))
