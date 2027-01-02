#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
# Keep these paths stable for repeatable local AmigaOS testing.
set -euo pipefail

repo_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
kernel="$repo_root/build-q35-bootstrap/Emu68.img.gz"
bootstrap="$repo_root/build-amigaos/AROSBootstrap-runtime/AROSBootstrap"
# This stable path contains an exact copy of the user-supplied original ROM.
# No Kickstart patch generator or patched-ROM payload is used.
kickstart="$repo_root/build-amigaos/A1200.47.115.q35.rom"
disk="/home/marlon/Downloads/Marlon3_1.img"

for input in "$kernel" "$bootstrap" "$kickstart" "$disk"; do
    if [[ ! -r "$input" ]]; then
        echo "Missing boot input: $input" >&2
        exit 1
    fi
done

# FS-UAE and QEMU must not write this same filesystem concurrently. This
# catches an existing opener; keep the image closed in other emulators too.
if ! command -v fuser >/dev/null 2>&1; then
    echo "Missing fuser: install psmisc to check whether the disk image is in use." >&2
    exit 1
fi
if fuser -s "$disk"; then
    echo "Disk image is already open. Close the other emulator before starting QEMU." >&2
    fuser -v "$disk" >&2 || true
    exit 1
fi

temporary=$(mktemp -d -t emu68-amigaos-XXXXXX)
trap 'rm -rf -- "$temporary"' EXIT
gzip -dc -- "$kernel" > "$temporary/Emu68.img"
dtc -I dts -O dtb -o "$temporary/q35-black.dtb" "$repo_root/scripts/q35-black.dts"

# This disk supplies P96. Its monitor loads the libraries after Startup-Sequence
# prepares ENV:, which P96's background task needs. The card remains in the ROM.
qemu-system-x86_64 \
    -machine q35 -cpu max -accel tcg,thread=multi \
    -m 4G -smp 4 -vga std \
    -device qemu-xhci,id=usb \
    -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0 \
    -serial stdio -monitor none -no-reboot \
    -kernel "$temporary/Emu68.img" \
    -initrd "$bootstrap,$kickstart,$temporary/q35-black.dtb" \
    -append "enable_cache ppc_enable kickstart=A1200.47.115.q35.rom" \
    -blockdev "driver=file,node-name=amiga_file,filename=$disk" \
    -blockdev driver=raw,node-name=amiga_disk,file=amiga_file \
    -device ide-hd,drive=amiga_disk,bus=ide.0 \
    "$@"
