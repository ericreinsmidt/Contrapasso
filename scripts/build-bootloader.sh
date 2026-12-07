#!/bin/sh
# The RG DS Plus bootloader: U-Boot's SPL flow for the RK3568, the same flow
# stock uses (DDR init, SPL, BL31, U-Boot). Rockchip's prebuilt DDR init, SPL
# and BL31 come from rkbin, pinned and checked by sha256; U-Boot is built from
# source. Native aarch64 in the build container, so no cross-compiler.
#
# The SPL is mainline's, built here (2026-11-17). It used to hang on this board
# because its card setup cut the card's power; u-boot/0020 holds the power pin.
# Against Rockchip's rk356x_spl_v1.14, which stock ships and the card carried
# until then: 91 KB for the boot ROM to read instead of 257 (the ROM reads the
# card at about 3.6 MB/s), u-boot.itb read at 50 MHz instead of 25, and no
# hash check. About 150 ms less from power-on to U-Boot (measured in xylem's bring-up).
# Rockchip's SPL is still fetched: sent over USB in maskrom with the DDR init,
# it boots a card whose own first stage doesn't (local recovery).
#
# Output in board/rgdsplus/bootloader: idbloader.img (DDR + SPL, sector 64) and
# u-boot.itb (U-Boot + BL31 in a FIT, 8 MiB). genimage.cfg writes both to the
# card.
set -eu

UBOOT_VERSION=v2025.10
UBOOT_SHA256=5414ee86562abc5ed524c6dc5e092511ad281441020a88e7027de6e83fd16116
# rkbin at a pinned commit (2026-06-26)
RKBIN=3e288fe814e059dd06833495f845cab04ac20a5c

# /src is read-only; the result lands in the work volume and the Makefile
# copies it out to board/rgdsplus/bootloader on the host.
WORK=/work/bootloader
OUT=$WORK/out
SRC=$WORK/u-boot-$UBOOT_VERSION

mkdir -p /work/dl "$WORK/rkbin"

# Rockchip's prebuilt pieces. The board is "DEEP LP3", so LPDDR3: the 1056 MHz
# DDR init. BL31 v1.46, the same version stock ships.
rkbin() {
	f="$WORK/rkbin/$(basename "$1")"
	[ -f "$f" ] || wget -q -O "$f" "https://raw.githubusercontent.com/rockchip-linux/rkbin/$RKBIN/$1"
	echo "$2  $f" | sha256sum -c - >/dev/null
}
rkbin bin/rk35/rk3568_ddr_1056MHz_v1.26.bin 1af305b6930af4d7afe3af8ddc88d1b353427dae451bfdb4a2e1dbc52488f725
rkbin bin/rk35/rk3568_bl31_v1.46.elf c81ac7e8e1fd727cf7f0db62a9aaea760bde2b270e34d98eb264a264b86df749
rkbin bin/rk35/rk356x_spl_v1.14.bin add54b882996c06b3c22f4bdc1bc3f1be90edb5a306d6d72a1c348b452997236

tarball=/work/dl/u-boot-$UBOOT_VERSION.tar.gz
[ -f "$tarball" ] || wget -q -O "$tarball" "https://github.com/u-boot/u-boot/archive/refs/tags/$UBOOT_VERSION.tar.gz"
echo "$UBOOT_SHA256  $tarball" | sha256sum -c -
rm -rf "$SRC"; mkdir -p "$SRC"
tar -C "$SRC" --strip-components=1 -xzf "$tarball"
cd "$SRC"

# The board's U-Boot patches, in order (board/rgdsplus/u-boot/*.patch): each
# says what it changes and why
for p in /src/buildroot/board/rgdsplus/u-boot/*.patch; do
	[ -f "$p" ] || continue
	patch -p1 < "$p"
done

# The generic RK3568 EVB config: it brings up the SD and runs our boot command,
# which loads boot.scr from the FAT partition. The RG DS Plus panels and
# controls aren't U-Boot's concern; it only has to load the kernel. The
# board's changes on top, each with its reason, are in rgdsplus.config.
make evb-rk3568_defconfig
scripts/kconfig/merge_config.sh -m .config /src/buildroot/board/rgdsplus/u-boot/rgdsplus.config
make olddefconfig

make -j"$(nproc)" \
	BL31="$WORK/rkbin/rk3568_bl31_v1.46.elf" \
	ROCKCHIP_TPL="$WORK/rkbin/rk3568_ddr_1056MHz_v1.26.bin"

# The card's first stage is the build's idbloader.img: the DDR init and
# mainline SPL
mkdir -p "$OUT"
cp idbloader.img u-boot.itb "$OUT/"
ls -l "$OUT"
