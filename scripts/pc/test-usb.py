# SPDX-License-Identifier: MPL-2.0
"""Check the USB helper shipped in a PC release, without a ROM or a physical drive."""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zipfile


def digest(stream):
    checksum = hashlib.sha256()
    for chunk in iter(lambda: stream.read(1024 * 1024), b''):
        checksum.update(chunk)
    return checksum.digest()


def rdb(length=64, sector_size=512, low=0, high=15):
    words = [0] * 128
    words[0] = int.from_bytes(b'RDSK', 'big')
    words[1] = length
    words[4] = sector_size
    words[32:34] = low, high
    words[2] = -sum(words[:length]) & 0xffffffff
    return struct.pack('>128I', *words)


def run(directory, error=None):
    command = [sys.executable, 'make-usb.py', 'disk.rdb', 'my-usb.img']
    result = subprocess.run(command, cwd=directory, capture_output=True, text=True)
    if error is None:
        assert result.returncode == 0, result.stderr
    else:
        assert result.returncode == 2 and error in result.stderr, result.stderr


def check(directory):
    base = directory / 'x86ume-usb.img'
    source = directory / 'disk.rdb'
    output = directory / 'my-usb.img'
    for header in (bytes(512), b'RDSK' + bytes(508), rdb(length=37), rdb(length=129),
                   rdb(sector_size=4096), rdb(low=8, high=7), rdb(high=16)):
        source.write_bytes(header + bytes(15 * 512))
        run(directory, 'RDB')
        assert not output.exists()

    damaged = bytearray(rdb())
    damaged[8] ^= 1
    source.write_bytes(damaged + bytes(15 * 512) + rdb())
    run(directory, 'RDB')
    assert not output.exists()

    # Scan through a bad checksum to the last legal header. Preserve all sectors.
    disk = damaged + bytes(14 * 512) + rdb() + b'A' * 512
    source.write_bytes(disk)
    with base.open('rb') as original:
        mbr = original.read(512)
        body = digest(original)

    assert mbr[510:] == b'\x55\xaa' and mbr[450] == 0x0c and not any(mbr[462:510])
    start = sum(struct.unpack_from('<II', mbr, 454))
    assert start * 512 == base.stat().st_size
    run(directory)
    run(directory, 'never overwritten')
    assert source.read_bytes() == disk
    with output.open('rb') as combined, base.open('rb') as original:
        updated = combined.read(512)
        assert updated[:462] == mbr[:462] and updated[478:] == mbr[478:]
        assert updated[466] == 0x76
        assert struct.unpack_from('<II', updated, 470) == (start, len(disk) // 512)
        assert original.read(512) == mbr
        checksum = hashlib.sha256()
        for chunk in iter(lambda: original.read(1024 * 1024), b''):
            checksum.update(chunk)
            assert combined.read(len(chunk)) == chunk
        assert checksum.digest() == body
        assert combined.read() == disk


with tempfile.TemporaryDirectory(prefix='PC USB ') as temp:
    with zipfile.ZipFile(sys.argv[1]) as archive:
        for name in ('make-usb.py', 'x86ume-usb.img'):
            archive.extract(name, temp)
    check(Path(temp))
    print('USB image checks passed on', sys.platform)
