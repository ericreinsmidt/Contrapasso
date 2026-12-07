#!/bin/sh
# Runs inside the build container. /src is this repository (read-only); /work is
# a Docker volume, because Buildroot needs a case-sensitive filesystem and the
# Mac's isn't.
set -eu

BUILDROOT_VERSION=2026.02.3
BUILDROOT=/work/buildroot-$BUILDROOT_VERSION
OUTPUT=${CONTRAPASSO_OUTPUT:-/work/output}

mkdir -p /work/dl
if [ ! -d "$BUILDROOT" ]; then
	tarball=/work/dl/buildroot-$BUILDROOT_VERSION.tar.xz
	[ -f "$tarball" ] || wget -q -O "$tarball" "https://buildroot.org/downloads/buildroot-$BUILDROOT_VERSION.tar.xz"
	tar -C /work -xf "$tarball"
fi

# The speaker amps' settings file (aw88166_acf.bin), built into the kernel.
# From ROCKNIX's extra-firmware repository, pinned to the commit that added
# it and checked. No license is stated for it. (From burrow.)
AMP_COMMIT=efd83c69dfb475b6d8a8a3a9609419f5e18be202
AMP_SHA256=3f8a6a7fdd2dd550de620caf51828b8d62385542d4aec47450b7e68ce9c23794
mkdir -p /work/firmware
amp=/work/firmware/aw88166_acf.bin
if [ ! -f "$amp" ] || [ "$(sha256sum "$amp" | cut -d' ' -f1)" != "$AMP_SHA256" ]; then
	wget -q -O "$amp.part" "https://raw.githubusercontent.com/ROCKNIX/extra-firmware/$AMP_COMMIT/RK3566/aw88166_acf.bin"
	[ "$(sha256sum "$amp.part" | cut -d' ' -f1)" = "$AMP_SHA256" ] || { echo "aw88166_acf.bin: wrong checksum" >&2; exit 1; }
	mv "$amp.part" "$amp"
fi

make -C "$BUILDROOT" O="$OUTPUT" BR2_EXTERNAL=/src/buildroot BR2_DL_DIR=/work/dl rgdsplus_defconfig
# As fast as the machine goes: independent packages build side by side
# (BR2_PER_PACKAGE_DIRECTORIES), each with all the cores. Goals run one after
# another, so "linux-dirclean all" never cleans while it builds.
jobs=$(nproc)
# The boot screen, the test tool and diatom are built from this repository,
# which Buildroot copies in only once: taken afresh every time, so the card always has what's here now
make -C "$OUTPUT" contrapasso-splash-dirclean contrapasso-diatom-dirclean contrapasso-tv-dirclean
if [ $# -eq 0 ]; then
	make -C "$OUTPUT" -j"$jobs"
else
	for goal in "$@"; do
		make -C "$OUTPUT" -j"$jobs" "$goal"
	done
fi
