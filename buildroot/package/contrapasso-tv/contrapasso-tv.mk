################################################################################
#
# contrapasso-tv: the TV on the bottom panel, and the game's launcher
#
################################################################################

CONTRAPASSO_TV_VERSION = 1.0
CONTRAPASSO_TV_SITE = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/package/contrapasso-tv/src
CONTRAPASSO_TV_SITE_METHOD = local
CONTRAPASSO_TV_LICENSE = Proprietary
CONTRAPASSO_TV_DEPENDENCIES = mesa3d-contrapasso libdrm ffmpeg zlib

# Contra's own lettering for the stats (local/boot-logo/font/font.mjs, from
# Eric's ROM, so in local/ and never in the repository); without it the TV's
# 5x7 font
CONTRAPASSO_TV_FONT = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/../local/boot-logo/font.bin

# The commercials, in the TV's format (local/clips/make-tv.sh: H.264 and AAC,
# 640x480), built into the image when they're here (Eric, 2026-12-07: "include
# them in the image"); other people's, so in local/ and never in the
# repository. The only ones: the card has no folder for more.
CONTRAPASSO_TV_CLIPS = $(BR2_EXTERNAL_CONTRAPASSO_PATH)/../local/clips/tv

define CONTRAPASSO_TV_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -O2 -Wall -Wextra \
		-I$(STAGING_DIR)/usr/include/libdrm \
		-o $(@D)/contrapasso-tv $(@D)/contrapasso-tv.c \
		-lEGL -lGLESv2 -lgbm -ldrm -lavformat -lavcodec -lavutil -lz -lpthread -lm
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -O2 -Wall -Wextra \
		-I$(BR2_EXTERNAL_CONTRAPASSO_PATH)/../diatom/src \
		-o $(@D)/contrapasso-title $(@D)/contrapasso-title.c -ldl -lz
endef

define CONTRAPASSO_TV_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/contrapasso-tv $(TARGET_DIR)/usr/bin/contrapasso-tv
	$(INSTALL) -D -m 0755 $(@D)/contrapasso-title $(TARGET_DIR)/usr/bin/contrapasso-title
	if [ -f $(CONTRAPASSO_TV_FONT) ]; then \
		$(INSTALL) -D -m 0644 $(CONTRAPASSO_TV_FONT) $(TARGET_DIR)/usr/share/contrapasso/font.bin; \
	else \
		rm -f $(TARGET_DIR)/usr/share/contrapasso/font.bin; \
	fi
	rm -rf $(TARGET_DIR)/usr/share/contrapasso/clips
	if [ -d $(CONTRAPASSO_TV_CLIPS) ]; then \
		mkdir -p $(TARGET_DIR)/usr/share/contrapasso/clips; \
		for f in $(CONTRAPASSO_TV_CLIPS)/[!._]*.mp4; do \
			[ -f "$$f" ] && $(INSTALL) -m 0644 "$$f" $(TARGET_DIR)/usr/share/contrapasso/clips/; \
		done; \
	fi
	for f in set glass bezel; do \
		$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_CONTRAPASSO_PATH)/package/contrapasso-tv/res/$$f.png \
			$(TARGET_DIR)/usr/share/contrapasso/tv/$$f.png; \
	done
endef

$(eval $(generic-package))
