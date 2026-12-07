################################################################################
#
# contrapasso-fceumm: the NES core, a prebuilt libretro core pinned by hash
#
################################################################################

CONTRAPASSO_FCEUMM_VERSION = v1
CONTRAPASSO_FCEUMM_SITE = https://github.com/ericreinsmidt/scutes/releases/download/$(CONTRAPASSO_FCEUMM_VERSION)
CONTRAPASSO_FCEUMM_SOURCE = fceumm_libretro.so
CONTRAPASSO_FCEUMM_LICENSE = GPL-2.0
# A shared object, not an archive: copied as it is
define CONTRAPASSO_FCEUMM_EXTRACT_CMDS
	cp $(CONTRAPASSO_FCEUMM_DL_DIR)/$(CONTRAPASSO_FCEUMM_SOURCE) $(@D)/
endef

define CONTRAPASSO_FCEUMM_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0644 $(@D)/fceumm_libretro.so $(TARGET_DIR)/usr/lib/libretro/fceumm_libretro.so
endef

$(eval $(generic-package))
