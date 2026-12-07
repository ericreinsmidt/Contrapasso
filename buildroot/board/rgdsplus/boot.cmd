# U-Boot boot script for the RG DS Plus. U-Boot's boot command runs it from the
# FAT boot partition. It loads the kernel and the device tree from that same
# partition and boots.
#
# No serial console: nothing is wired to the debug UART, and the kernel has no
# serial driver (linux-rgdsplus.config). Kernel messages go to the VT, which no
# one sees, and to pstore, which keeps them across a reset; loglevel=7 so a
# crash log has everything. The root partition is found by PARTUUID, so it
# doesn't matter whether the card comes up as mmcblk0 or mmcblk1.
#
# Test boots: a new kernel goes on the partition as /Image.try (and its device
# tree as /try.dtb, if it has its own). The first boot that finds it writes
# /tried, then boots it with contrapasso.try=1. If that boot is good, it's confirmed
# by renaming it to /Image and removing /tried; if it isn't, the next reset
# finds /tried and boots /Image as before. So a kernel that doesn't come up
# costs a press of reset, not a trip to the card reader. (local/xupdate try
# and xupdate confirm do the Linux side.)
#
# Keep the commands plain: one-line ifs, no nesting, and no apostrophes outside
# comments. U-Boot's old shell took one inside a quoted echo as a quote, gave
# up on the script before it booted anything, and the card had to come out.
#
# The quicker power button (the RK817 powering on after 100 ms instead of
# 500) is set by Linux's RK817 driver now, patches/linux/0007: here it was an
# I2C write, 12 ms of every boot.
#
# Development: xmark (u-boot/0010) adds bootstage marks between the steps,
# read back from Linux in /proc/device-tree/bootstage
#
# The boot flag: a word of RAM at 0x30040000 (reserved in the device tree,
# beside ramoops, so it survives a reset). This script writes a mark there
# just before it starts the kernel, and Linux clears it once the boot is
# through (/etc/init.d/S99bootdone). If the mark is still there, the last boot
# never got that far (a panic, a hang, a bad command line), so this script
# clears it and leaves the boot to /boot.good.scr, which U-Boot runs next. The
# command line then says contrapasso.last=unfinished. armed: the mark was set by
# this same U-Boot run (a booti that came back), not by a boot that died.
setexpr.l bootflag *0x30040000
setenv run_main 1
if test "${bootflag}" = 58594c42 && test "${armed}" != 1; then mw.l 0x30040000 0; setenv lastboot unfinished; setenv run_main 0; fi
setenv kernel /Image
setenv dtb /rk3568-anbernic-rg-ds-plus.dtb
setenv try 0
if test ${run_main} = 1 && test -e ${devtype} ${devnum}:${distro_bootpart} /Image.try && test ! -e ${devtype} ${devnum}:${distro_bootpart} /tried; then setenv try 1; fi
if test ${try} = 1; then fatwrite ${devtype} ${devnum}:${distro_bootpart} ${scriptaddr} /tried 1; setenv kernel /Image.try; fi
if test ${try} = 1 && test -e ${devtype} ${devnum}:${distro_bootpart} /try.dtb; then setenv dtb /try.dtb; fi
# The CPU clock is the boot loader's: 1800 MHz, set by the SPL once it has
# raised vdd_cpu (u-boot/0029, 0030). Until 2026-11-17 a write here undid
# U-Boot's halving of it.
xmark x:try_checks
# Development: timer5, started by the mainline SPL (u-boot/0021) and left
# running by BL31, read right after the mark above, as contrapasso.t5=: the time
# from the start of the SPL, across the counter restart in BL31. With the
# old APLL readout on the command line as well, the script stopped at the
# setenv bootargs line (cause not found), so that readout went.
setexpr.l t5 *0xfe5f00a8
setenv kloaded 0
if test ${run_main} = 1 && load ${devtype} ${devnum}:${distro_bootpart} ${kernel_addr_r} ${kernel}; then setenv kloaded 1; fi
setenv kload ${load_ms}
xmark x:kernel_loaded
# panic=1: a kernel panic reboots after a second; ramoops keeps its log for
# the next boot (/sys/fs/pstore). init=: the boot screen runs as init, then
# becomes busybox's init (package/contrapasso-splash). driver_async_probe=*: every
# driver that allows it probes in the background, on all four cores, instead
# of one after the other on one ahead of the root mount (the PMIC's 55 ms on
# I2C held the SD card's driver back, the sound card took 9 ms): init 46 ms
# sooner. It started with the Goodix touch controller alone, whose reset
# sequence sleeps about 90 ms. ro: root mounts read-only, and init remounts it
# read-write after rcS (etc/inittab): a read-write mount writes the superblock
# and waits for the card first. panfrost.dump_core=0: no copy of a timed-out
# GPU job's buffers. Panfrost makes one at the first timeout of a boot, for
# devcoredump, which this kernel doesn't have, so it was thrown away, and it
# took over 100 ms, long enough for the job to finish and the GPU to power
# off before the reset touched it (burrow's finding; linux/0025 fixes that).
setenv bootargs "root=PARTUUID=b921b045-1df0-41c3-af44-4c6f280d3fae rootwait ro rootfstype=ext4 console=tty1 loglevel=7 panic=1 init=/usr/bin/contrapasso-splash driver_async_probe=* panfrost.dump_core=0 contrapasso.try=${try} contrapasso.script=${script} contrapasso.mmc=${mmc_mode},${mmc_clock},${mmc_width} contrapasso.kload=${kload} contrapasso.tune=${mmc_tune} contrapasso.oploops=${op_loops} contrapasso.v18=${mmc_v18} contrapasso.cycled=${cycled} contrapasso.opresp=${op_resp} contrapasso.t5=${t5} contrapasso.last=${lastboot}"
setenv dloaded 0
if test ${run_main} = 1 && load ${devtype} ${devnum}:${distro_bootpart} ${fdt_addr_r} ${dtb}; then setenv dloaded 1; fi
xmark x:dtb_loaded
setenv go 0
if test ${kloaded} = 1 && test ${dloaded} = 1; then setenv go 1; fi
if test ${go} = 1; then mw.l 0x30040000 0x58594c42; setenv armed 1; fi
test ${go} = 1 && booti ${kernel_addr_r} - ${fdt_addr_r}
