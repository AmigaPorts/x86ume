# SPDX-License-Identifier: MPL-2.0
"""Build a legacy BIOS image from the staged PC release files."""
import struct
import subprocess
import sys
from pathlib import Path

grub = Path('/usr/lib/grub/i386-pc')
stage = Path(sys.argv[1]).resolve()
disk = stage / 'x86ume-usb.img'
first = 2048
sectors = 128 * 2048
core = Path('core.img')
subprocess.run([
    'grub-mkimage', '-O', 'i386-pc', '-d', grub, '-p', '(,msdos1)/boot/grub',
    '-o', core, 'biosdisk', 'part_msdos', 'fat', 'normal', 'configfile',
    'multiboot', 'vbe', 'video', 'video_fb', 'test', 'echo',
], check=True)

# GRUB's stock boot.img loads sector 1. diskboot.img reads the following
# contiguous sectors. Check both before using the unpartitioned first MiB.
mbr = bytearray((grub / 'boot.img').read_bytes())
loader = core.read_bytes()
if (len(mbr) != 512 or mbr[510:] != b'\x55\xaa' or
        struct.unpack_from('<Q', mbr, 92)[0] != 1 or
        struct.unpack_from('<QH', loader, 500) != (2, (len(loader) - 1) // 512) or
        len(loader) > (first - 1) * 512):
    sys.exit('Unsupported GRUB BIOS sector layout')

mbr[446:510] = bytes(64)
struct.pack_into('<B3sB3sII', mbr, 446, 0x80, b'\x20\x21\x00', 0x0c,
                 b'\xfe\xff\xff', first, sectors)
with disk.open('wb') as output:
    output.write(mbr)
    output.write(loader)
    output.truncate((first + sectors) * 512)

image = str(disk) + '@@' + str(first * 512)
subprocess.run(['mformat', '-i', image, '-F', '-T', str(sectors), '-H', str(first),
                '-v', 'X86UME', '::'], check=True)
subprocess.run(['mmd', '-i', image, '::boot', '::boot/grub'], check=True)
subprocess.run(['mcopy', '-i', image, stage / 'grub.cfg', '::boot/grub/grub.cfg'], check=True)
for name in ('standalone.img', 'SysInfo', 'amiga.img', 'AROSBootstrap', 'pc.dtb'):
    subprocess.run(['mcopy', '-i', image, stage / name, '::'], check=True)
