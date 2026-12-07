#!/bin/sh
# Assemble out/sdcard.img from the kernel, device tree, boot script, root
# filesystem and the bootloader. The bootloader (make bootloader) must have run
# first; if it hasn't, say so rather than making an unbootable card.
set -eu
BOARD_DIR=$(dirname "$0")
BOOTLOADER="$BOARD_DIR/bootloader"

if [ ! -f "$BOOTLOADER/idbloader.img" ] || [ ! -f "$BOOTLOADER/u-boot.itb" ]; then
	echo "no bootloader in $BOOTLOADER: run 'make bootloader' first" >&2
	exit 1
fi
cp "$BOOTLOADER/idbloader.img" "$BOOTLOADER/u-boot.itb" "$BINARIES_DIR/"

# The kernel goes on the card LZ4-compressed, still named /Image: booti
# recognizes LZ4 by its first bytes and unpacks it itself. 7.1 MB read in about
# 104 ms and unpacked in about 60 ms (u-boot/0008), against about 204 ms to
# read the plain 14 MB. The frame format with independent blocks, which is what
# U-Boot's LZ4 takes (the kernel's own Image.lz4 is LZ4's legacy format).
"$HOST_DIR/bin/lz4" -9 -BI -f -q "$BINARIES_DIR/Image" "$BINARIES_DIR/Image.lz4"
support/scripts/genimage.sh -c "$BOARD_DIR/genimage.cfg"
