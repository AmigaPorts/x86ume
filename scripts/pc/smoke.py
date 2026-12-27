# SPDX-License-Identifier: MPL-2.0
"""Start the release USB disk with QEMU and wait for the 68k program to return."""
from pathlib import Path
import subprocess
import sys
import time

disk = Path(sys.argv[1]).resolve()
log = disk.parent.parent / 'pc-serial.log'
log.write_bytes(b'')
with subprocess.Popen([
    'qemu-system-x86_64', '-machine', 'q35', '-cpu', 'max', '-accel', 'tcg,thread=multi',
    '-smp', '4', '-m', '4G', '-vga', 'std', '-display', 'none', '-nic', 'none',
    '-serial', f'file:{log}', '-monitor', 'none', '-no-reboot',
    '-drive', f'file={disk},format=raw,if=ide,snapshot=on',
]) as vm:
    try:
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            text = log.read_text(errors='replace')
            if 'Startup failed:' in text or 'Exception with vector' in text:
                break
            if 'Back from translated code.' in text and 'Number of x86_64 TSC ticks consumed:' in text:
                print('GRUB booted the PC release and SysInfo returned.')
                sys.exit(0)
            if vm.poll() is not None:
                break
            time.sleep(1)
        sys.exit('PC boot failed or timed out.\n' + text[-2000:])
    finally:
        if vm.poll() is None:
            vm.terminate()
