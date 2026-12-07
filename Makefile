# contrapasso builds in Docker. `make` produces out/sdcard.img, ready to write to a
# card at sector 0. The RG DS Plus boots the whole chain from the card.
IMAGE := contrapasso-builder
VOLUME := contrapasso-work

.PHONY: all builder volume image release rebuild toolchain linux-rebuild bootloader shell clean copy-out

all: image

builder:
	docker build -q -t $(IMAGE) docker

# The volume is created owned by root; the build runs as uid 1000
volume:
	docker volume create $(VOLUME) >/dev/null
	docker run --rm -v $(VOLUME):/work --user root $(IMAGE) chown 1000:1000 /work

DOCKER_RUN := docker run --rm -t -v $(CURDIR):/src:ro -v $(VOLUME):/work $(IMAGE)

# out/sdcard.img: the base system, kernel and device tree on a card image.
# Needs the bootloader (make bootloader) to actually boot.
image: builder volume
	$(DOCKER_RUN) sh /src/scripts/build.sh
	$(MAKE) copy-out

# out/contrapasso.img.xz: the image for a release. The same build, without
# the developer's SSH key (post-build.sh), compressed for Raspberry Pi Imager
# or balenaEtcher, which both write .img.xz as it is. A plain `make` after it
# puts the key back.
release: builder volume
	docker run --rm -t -e CONTRAPASSO_RELEASE=1 -v $(CURDIR):/src:ro -v $(VOLUME):/work $(IMAGE) sh /src/scripts/build.sh
	$(MAKE) copy-out
	rm -f out/contrapasso.img.xz
	xz -T0 -6 -c out/sdcard.img > out/contrapasso.img.xz.part
	mv out/contrapasso.img.xz.part out/contrapasso.img.xz
	@ls -l out

# Just the cross-toolchain: the long first build, run on its own so the rest
# builds fast afterwards.
toolchain: builder volume
	$(DOCKER_RUN) sh /src/scripts/build.sh toolchain

# Rebuild just the kernel after changing its config, patches or device tree
linux-rebuild: builder volume
	$(DOCKER_RUN) sh /src/scripts/build.sh linux-dirclean all
	$(MAKE) copy-out

# The RG DS Plus bootloader: U-Boot's SPL flow (idbloader.img + u-boot.itb)
# with Rockchip's prebuilt DDR init and BL31 from rkbin. See
# scripts/build-bootloader.sh. Built in the volume, then copied out.
bootloader: builder volume
	$(DOCKER_RUN) sh /src/scripts/build-bootloader.sh
	mkdir -p buildroot/board/rgdsplus/bootloader
	docker run --rm -v $(VOLUME):/work -v $(CURDIR)/buildroot/board/rgdsplus/bootloader:/out \
		--user root $(IMAGE) sh -c 'cp /work/bootloader/out/idbloader.img /work/bootloader/out/u-boot.itb /out/ && \
		chown $(shell id -u):$(shell id -g) /out/idbloader.img /out/u-boot.itb'
	@ls -l buildroot/board/rgdsplus/bootloader/

shell: builder volume
	docker run --rm -it -v $(CURDIR):/src:ro -v $(VOLUME):/work $(IMAGE) bash

# Copy the card image out and check it arrived whole. The image is sparse, and
# a sparse cp through the Docker bind mount fails partway ("error deallocating:
# Invalid argument"), which once left a truncated card image. So copy it dense,
# to a temporary name, compare checksums, and only then rename it.
copy-out:
	mkdir -p out
	rm -f out/sdcard.img out/sdcard.img.part
	docker run --rm -v $(VOLUME):/work -v $(CURDIR)/out:/out --user root $(IMAGE) sh -c '\
		set -e; cp --sparse=never /work/output/images/sdcard.img /out/sdcard.img.part; sync; \
		want=$$(sha256sum < /work/output/images/sdcard.img); got=$$(sha256sum < /out/sdcard.img.part); \
		[ "$$want" = "$$got" ] || { echo "copy-out: sdcard.img came out different, not using it" >&2; exit 1; }; \
		chown $(shell id -u):$(shell id -g) /out/sdcard.img.part; mv /out/sdcard.img.part /out/sdcard.img'
	@ls -l out

# Everything again from what's in the repository: run this after a pull.
# Buildroot builds each package once and doesn't notice when its inputs here
# change (the kernel patches, linux.config, the DTS, boot.cmd, the splash, the
# defconfig), and it never deletes files from the root that the overlay no
# longer has, so a plain `make` after a pull can mix new and old. This keeps
# the downloads and Buildroot itself, drops the rest of the build.
rebuild: builder volume
	docker run --rm -v $(VOLUME):/work $(IMAGE) rm -rf /work/output
	$(MAKE) image

clean:
	docker volume rm $(VOLUME) 2>/dev/null || true
	rm -rf out
