# Third-party parts

Contrapasso builds on other people's work. Each part keeps its own license.

## The system

- **Linux** (GPLv2): the kernel.
- **ROCKNIX** (GPLv2): kernel patches and the RG DS Plus device tree, and the
  aw88166 amplifier settings file from its extra firmware.
- **U-Boot** (GPLv2+), **Trusted Firmware-A** (BSD-3-Clause) and Rockchip's
  **rkbin** boot blobs (Rockchip's own terms): the boot chain.
- **Buildroot** (GPLv2+), **BusyBox** (GPLv2), **glibc** (LGPLv2.1+),
  **util-linux** (GPLv2+ and others), **exfatprogs** (GPLv2) and **Dropbear**
  (MIT-style).

## Graphics, video and the game

- **Mesa** (MIT): Panfrost, GBM, EGL and GLES.
- **FFmpeg** (LGPLv2.1+): the H.264 and AAC decoders, for the commercials.
- **FCEUmm** (GPLv2): the NES emulator core.
- **libretro.h** (MIT-style, the RetroArch team): the core interface.

## The game's memory map

- **[nes-contra-us](https://github.com/vermiceli/nes-contra-us)**, vermiceli's
  disassembly of Contra: where the game keeps its stage, lives, deaths and
  bosses.

Contra is Konami's. The banner in `docs/logo.png`, the boot screen and the
stats are drawn in the lettering of its title screen. No ROM ships here.

The commercials built into the release image are NES-era TV ads, cut from a
compilation of them; each belongs to whoever made it.
