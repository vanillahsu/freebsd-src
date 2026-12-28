Boot files for the Raspberry Pi 5, copied by build-image.sh to the FAT
partition. They are not in this repository, see ../README.md. Taken unchanged from two FreeBSD packages for FreeBSD:16:aarch64
(https://pkg.freebsd.org/FreeBSD:16:aarch64/latest/All/) on 2026-12-25:

u-boot-rpi-arm64-2026.10_2.pkg
  sha256 d310aaf9719e612a99925af57908120ca5ffa23bf4a61511be00a0f8553544a8
  u-boot.bin (GPLv2, source: https://source.denx.de/u-boot/u-boot, v2026.10)
rpi-firmware-1.20260521.g20260521_2.pkg
  sha256 ac314c9a77e4cdca876a4d27482ecef8e4fd39521adc17c87716573b55098615
  bcm2712-rpi-5-b.dtb, bcm2712d0-rpi-5-b.dtb, overlays/bcm2712d0.dtbo,
  overlays/imx219.dtbo (GPLv2, see licences/COPYING.linux, source:
  https://github.com/raspberrypi/linux, arch/arm64/boot/dts)

build-image.sh changes the built-in environment (no code) of the copy of
u-boot.bin in the image, see rpi5-u-boot-fix/patch-u-boot.py.

overlays/rpi5-i2s.dtbo and overlays/imx519.dtbo are not from these packages, they
are built from ../rpi5-i2s.dtso and ../imx519.dtso:
  dtc -@ -I dts -O dtb -o imx519.dtbo imx519.dtso
Use the dtc of the Linux people (dtc in Homebrew and in the packages).  The one in
the base system of FreeBSD writes a label that is used twice as two properties of
the same name in __fixups__, and the firmware would only see the first.
