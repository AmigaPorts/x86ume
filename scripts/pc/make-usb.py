# SPDX-License-Identifier: MPL-2.0
"""Append an Amiga RDB disk to a new copy of the x86ume BIOS image."""
import argparse
import shutil
import struct
from pathlib import Path


def has_rdb(source, sectors):
    # Match the 512-byte RDB header checks in sata.device's findRdb().
    for _ in range(min(16, sectors)):
        block = source.read(512)
        if len(block) != 512 or block[:4] != b'RDSK':
            continue

        words = struct.unpack('>128I', block)
        length = words[1]
        if not 38 <= length <= len(words) or sum(words[:length]) & 0xffffffff:
            continue

        low, high = words[32:34]
        if words[4] == 512 and low <= high < sectors:
            return True

    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('disk', type=Path, help='raw, 512-byte-sector RDB disk image')
    parser.add_argument('output', type=Path, help='new USB image filename')
    args = parser.parse_args()
    base = Path(__file__).with_name('x86ume-usb.img')
    if not args.disk.is_file() or not base.is_file():
        parser.error('Supply a disk image file and keep x86ume-usb.img beside this script.')
    if args.output.exists() or args.output.is_symlink():
        parser.error('Choose an unused output filename. Existing files are never overwritten.')

    start, remainder = divmod(base.stat().st_size, 512)
    count, partial = divmod(args.disk.stat().st_size, 512)
    if remainder or partial or not count or start + count > 2**32:
        parser.error('Images must contain whole 512-byte sectors and fit in an MBR disk.')

    with base.open('rb') as boot, args.disk.open('rb') as source:
        mbr = bytearray(boot.read(512))
        if (mbr[510:] != b'\x55\xaa' or mbr[450] != 0x0c or any(mbr[462:510]) or
                sum(struct.unpack_from('<II', mbr, 454)) != start):
            parser.error('Expected the original x86ume boot image with one FAT32 partition.')
        if not has_rdb(source, count):
            parser.error('No valid RDB in the first 16 sectors. Check the header checksum, '
                         '512-byte sector size and reserved block range of the whole disk image.')
        source.seek(0)
        struct.pack_into('<B3sB3sII', mbr, 462, 0, b'\xfe\xff\xff', 0x76,
                         b'\xfe\xff\xff', start, count)
        with args.output.open('xb') as output:
            output.write(mbr)
            shutil.copyfileobj(boot, output)
            shutil.copyfileobj(source, output)
            if output.tell() != (start + count) * 512:
                raise ValueError('Input size changed during the copy. Discard the incomplete image.')
    print(f'Created {args.output} with a {count * 512:,}-byte Amiga partition.')


if __name__ == '__main__':
    main()
