# SPDX-License-Identifier: MPL-2.0
"""Boot SysInfo and check the AmigaOS loader without providing a Kickstart ROM."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time


def boot(log, devices, expected, cpu='max'):
    log.write_bytes(b'')
    with subprocess.Popen([
        'qemu-system-x86_64', '-machine', 'q35', '-cpu', cpu, '-accel', 'tcg,thread=multi',
        '-smp', '4', '-m', '4G', '-vga', 'std', '-display', 'none', '-nic', 'none',
        '-serial', f'file:{log}', '-monitor', 'none', '-no-reboot', *devices,
    ]) as vm:
        try:
            deadline = time.monotonic() + 180
            while time.monotonic() < deadline:
                text = log.read_text(errors='replace')
                if 'Startup failed:' in text or 'Exception with vector' in text:
                    break
                if 'Number of x86_64 TSC ticks consumed:' in text:
                    if all(marker in text for marker in expected + ['Back from translated code.']):
                        return
                    break
                if vm.poll() is not None:
                    break
                time.sleep(1)
            sys.exit(f'{log.name} boot failed or timed out. Expected {expected}\n' + text[-2000:])
        finally:
            if vm.poll() is None:
                vm.terminate()


def prepare_usb(disk, usb):
    # Only change the temporary copy. Keep both GRUB menu entries as shipped.
    shutil.copyfile(disk, usb)
    with disk.open('rb') as original:
        first_sector = struct.unpack_from('<I', original.read(512), 454)[0]
    image = f'{usb}@@{first_sector * 512}'
    config = '::boot/grub/grub.cfg'
    copy = ['mcopy', '-i', image]
    menu = subprocess.check_output([*copy, config, '-'])
    subprocess.run([*copy, '-o', '-', config], input=menu + b'\nset default=1\nset timeout=0\n', check=True)
    subprocess.run([*copy, '-', '::kick.rom'], input=b'Invalid ROM size test\n', check=True)


disk = Path(sys.argv[1]).resolve()
logs = disk.parent.parent
boot(logs / 'pc-serial.log', [
    '-drive', f'file={disk},format=raw,if=ide,snapshot=on',
], ['Loading HUNK executable'])
print('GRUB booted the PC release and SysInfo returned.')

with tempfile.TemporaryDirectory(dir=logs) as temp:
    usb = Path(temp) / 'usb.img'
    prepare_usb(disk, usb)

    def boot_usb(name, device, controller, expected, cpu='max'):
        boot(logs / f'pc-{name}.log', [
            '-device', device, '-device', controller,
            '-drive', f'file={usb},format=raw,if=none,snapshot=on,id=stick',
            '-device', 'usb-storage,bus=usb.0,drive=stick,bootindex=1',
        ], expected + ['Standalone Amiga memory layout',
            '[AROSBootstrap] Unsupported raw Kickstart size'], cpu=cpu)
        print(f'{name} USB boot reached AROSBootstrap and rejected the invalid input.')

    for iommu, table in [('intel-iommu', 'DMAR'), ('amd-iommu', 'IVRS')]:
        boot_usb(table, iommu, 'qemu-xhci,id=usb', [f'[ACPI:INFO] {table} '])

    # Keep the SHPC BAR within the native physical window. GRUB leaves
    # xHCI bus mastering behind this bridge, so forwarding must stay live.
    boot_usb('SHPC', 'pci-bridge,id=bridge,chassis_nr=1,shpc=on',
             'qemu-xhci,id=usb,bus=bridge', [], cpu='max,phys-bits=38')
