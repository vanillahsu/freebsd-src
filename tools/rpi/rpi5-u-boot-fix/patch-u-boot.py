#!/usr/bin/env python3
# Changes the built-in environment of the packaged u-boot.bin, without
# touching any code.
#
# usage: patch-u-boot.py original.bin patched.bin [partition]
#
# With a partition of the SD card, U-Boot starts EFI/BOOT/bootaa64.efi of that
# one only and searches nowhere else.  When this fails, it resets the board, so
# that the firmware can go back to the other system (docs/specs/ab-update.md).
#
# bootdelay=-2: noise on the open receive line of the debug UART counts as
# "any key" and stops the boot, so do not look at the input at all.
# stdin=nulldev: the FreeBSD loader reads its keys through U-Boot, the same
# noise would stop its countdown too.
# bootcmd: when nothing boots, show why on the screen and try once directly.
import sys

if len(sys.argv) not in (3, 4):
    sys.exit('usage: patch-u-boot.py original.bin patched.bin [partition]')
src, dst = sys.argv[1:3]
part = int(sys.argv[3]) if len(sys.argv) == 4 else 0
data = open(src, 'rb').read()
start = data.find(b'bootcmd=bootflow scan\0')
end = data.find(b'\0\0', start) + 1
if start <= 0 or end <= 0 or data.count(b'bootcmd=bootflow scan\0') != 1:
    sys.exit('unknown u-boot.bin, nothing changed')
env = data[start:end].decode().split('\0')[:-1]
# Only used for network boot and for compressed Linux kernels
drop = ('dhcpuboot=', 'pxefile_addr_r=', 'kernel_comp_addr_r=',
    'kernel_comp_size=')
env = [v for v in env if not v.startswith(drop)]
new = {
    'bootcmd': 'bootflow scan;echo SD check;mmc list;'
               'mmc dev 0;mmc info;mmc part;ls mmc 0:1;'
               'load mmc 0:1 $kernel_addr_r EFI/BOOT/bootaa64.efi&&'
               'bootefi $kernel_addr_r $fdt_addr',
    'bootdelay': '-2',
    'boot_targets': 'mmc',
    'stdin': 'nulldev',
}
if part:
    new['bootcmd'] = ('mmc dev 0;'
        'load mmc 0:%x $kernel_addr_r EFI/BOOT/bootaa64.efi&&'
        'bootefi $kernel_addr_r $fdt_addr;'
        'echo No system on partition %d, restart;mmc part;sleep 10;reset'
        % (part, part))
    # Without USB disks, the SD card is always the first disk of the loader.
    new['preboot'] = 'pci enum;'
for i, v in enumerate(env):
    name = v.split('=', 1)[0]
    if name in new:
        env[i] = name + '=' + new.pop(name)
if new:
    sys.exit('variables not found: ' + ' '.join(new))
blob = ('\0'.join(env) + '\0').encode()
size = end - start
if len(blob) > size:
    sys.exit('environment too long by %d bytes' % (len(blob) - size))
data = data[:start] + blob.ljust(size, b'\0') + data[end:]
open(dst, 'wb').write(data)
print('environment: %d of %d bytes used' % (len(blob), size))
