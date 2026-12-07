#!/bin/sh
# Install the developer's SSH public key, if local/authorized_keys exists.
# local/ is gitignored, so the key never lands in the repository. Without a key
# nobody can log in over SSH (root has no password and dropbear turns down an
# empty one), which is what a release wants.
set -eu
KEYS=$BR2_EXTERNAL_CONTRAPASSO_PATH/../local/authorized_keys

# A release (make release) leaves it out, and takes out one an earlier build
# left in the target folder, which is kept between builds
if [ "${CONTRAPASSO_RELEASE:-}" = 1 ]; then
	rm -rf "$TARGET_DIR/root/.ssh"
elif [ -f "$KEYS" ]; then
	install -d -m 700 "$TARGET_DIR/root/.ssh"
	install -m 600 "$KEYS" "$TARGET_DIR/root/.ssh/authorized_keys"
fi

# rcS runs only what contrapasso needs: the USB gadget (S10usbgadget, which also
# brings up loopback) and dropbear. Packages install these others; each was
# measured at 10-30 ms of boot, and none earns it here:
#   S01seedrng   urandom-scripts: the kernel seeds its own RNG (5.18 and later)
#   S01syslogd   busybox: dmesg and pstore cover logging
#   S02klogd     busybox: likewise
#   S02sysctl    busybox: no sysctl.conf settings
#   S11modules   init scripts: the kernel has no modules
#   S40network   ifupdown-scripts: only loopback, now in S10usbgadget
#   S50crond     busybox: nothing to schedule
for script in S01seedrng S01syslogd S02klogd S02sysctl S11modules S40network S50crond; do
	rm -f "$TARGET_DIR/etc/init.d/$script"
done

# Finder leaves .DS_Store files in the overlay folders on a Mac
find "$TARGET_DIR" -name .DS_Store -delete

# The data partition's mount point (etc/init.d/data): the root is read-only
# when it's mounted
install -d "$TARGET_DIR/data"

# Of exfatprogs, only what the first boot formats the data partition with and
# the check of one not unmounted cleanly; of util-linux's partition tools,
# only partx, which tells the kernel of the partitions the first boot adds
# (from burrow)
for tool in tune.exfat exfatlabel dump.exfat exfat2img defrag.exfat addpart delpart resizepart; do
	rm -f "$TARGET_DIR/usr/sbin/$tool" "$TARGET_DIR/sbin/$tool" "$TARGET_DIR/usr/bin/$tool"
done

# Left by older builds in the target folder, which is kept between builds:
# the color bars, retired for the boot logo 2026-12-07
rm -f "$TARGET_DIR/usr/bin/contrapasso-testcard"
# and contrapasso-play, retired for the TV's guide the same day
rm -f "$TARGET_DIR/usr/bin/contrapasso-play"
# and the bring-up checks for the sound and the GPU, out before the release
rm -f "$TARGET_DIR/usr/bin/contrapasso-hwtest"
