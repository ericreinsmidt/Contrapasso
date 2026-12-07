# diatom, Contrapasso's: the RG DS Plus port only, built by Contrapasso's
# Buildroot (package/contrapasso-diatom), which sets CC and puts a pkg-config
# on PATH that answers for the image's Mesa (EGL, GLES, GBM) and libdrm. No
# SDL: sound is the kernel's ALSA interface and the clock CLOCK_MONOTONIC.
#
#   make PORT=rgdsplus

PORT ?= rgdsplus

CC      ?= cc
CFLAGS  += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2
CFLAGS  += -Iinclude -Isrc
# Header dependency tracking. Without it, changing a struct in diatom.h leaves
# stale objects calling through old member offsets - which on 2026-08-26 turned
# serialize_size() into a call to a different function entirely and made state
# saving report "no state" while every freshly built file was correct.
CFLAGS  += -MMD -MP
# zlib for zipped ROMs (src/zip.c)
LDFLAGS += -lz

PKG_CONFIG ?= pkg-config
RGDSPLUS_PKGS := egl glesv2 gbm libdrm
CFLAGS  += $(shell $(PKG_CONFIG) --cflags $(RGDSPLUS_PKGS))
LDFLAGS += $(shell $(PKG_CONFIG) --libs $(RGDSPLUS_PKGS)) -lm -ldl -lpthread

BUILD := build/$(PORT)
SRC   := src/main.c src/core.c src/env.c src/scale.c src/audio.c src/save.c src/proto.c src/options.c src/zip.c src/levels.c src/watch.c port/$(PORT).c
OBJ   := $(SRC:%.c=$(BUILD)/%.o)
BIN   := $(BUILD)/diatom

.PHONY: all clean

all: $(BIN)

$(BIN): $(OBJ)
	@mkdir -p $(BUILD)
	$(CC) -o $@ $(OBJ) $(LDFLAGS)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf build

# At the END, after `all:` is established: an included .d file's first rule
# would otherwise become the default goal, and `make` would silently build one
# object and stop.
-include $(OBJ:.o=.d)
