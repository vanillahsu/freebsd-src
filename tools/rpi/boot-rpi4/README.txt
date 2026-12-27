Boot files for the Raspberry Pi 4 and Compute Module 4, copied by
"build-image.sh -B rpi4" to the FAT partition. They are not in this repository,
see ../README.md. Taken unchanged from two FreeBSD
packages for FreeBSD:16:aarch64
(https://pkg.freebsd.org/FreeBSD:16:aarch64/latest/All/) on 2026-12-25:

u-boot-rpi-arm64-2026.10_2.pkg
  sha256 d310aaf9719e612a99925af57908120ca5ffa23bf4a61511be00a0f8553544a8
  u-boot.bin (GPLv2, source: https://source.denx.de/u-boot/u-boot, v2026.10)
rpi-firmware-1.20260521.g20260521_2.pkg
  sha256 ac314c9a77e4cdca876a4d27482ecef8e4fd39521adc17c87716573b55098615
  start4.elf, fixup4.dat (licences/LICENCE.broadcom)
  armstub8-gic.bin, which has the PSCI service (built by FreeBSD from
  https://github.com/freebsd/rpi3-psci-monitor, 558620c)
  bcm2711-rpi-4-b.dtb, bcm2711-rpi-400.dtb, bcm2711-rpi-cm4.dtb,
  bcm2711-rpi-cm4s.dtb, overlays/mmc.dtbo, overlays/disable-bt.dtbo,
  overlays/dwc2.dtbo (GPLv2, see licences/COPYING.linux, source:
  https://github.com/raspberrypi/linux, arch/arm64/boot/dts)
