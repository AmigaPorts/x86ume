#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Collect only public release files. Keep SDKs, ROMs and private disks out.
set -euo pipefail

out=$(realpath "${1:?Supply the PC build directory}")
pc="$out/pc"
sources="$out/sources"
notices="$pc/licenses"
stack="$out/usb/usb-driver-stack-prefix/src/usb-driver-stack"
mkdir -p "$notices" "$sources"
cp docs/tutorials/PC_Boot.md "$pc/README.md"
cp LICENSE "$notices/Emu68-MPL-2.0"
cp external/tiny-stl/LICENSE "$notices/tiny-stl"
cp external/uacpi/LICENSE "$notices/uACPI"
cp external/libdeflate/COPYING "$notices/libdeflate"
cp /usr/share/common-licenses/GPL-3 "$notices/GRUB-GPL-3"
cp /usr/share/doc/grub-pc-bin/copyright "$notices/GRUB-copyright"
cp -R "$out/usb/licenses/." "$notices/"
for module in tools/{AROSBootstrap,apic.intc,battclock.resource,cia.resource,dracomouse.resource,draco.resource,Emu68rom,graphics.library,interrupt.library,pcie.library,powerpc.library,sata.device,timer.device}; do
    mkdir -p "$notices/${module##*/}"
    cp "$module"/LICENSE* "$notices/${module##*/}/"
done
cp tools/interrupt.library/cmake/CMakeAmigaCommon/LICENSE "$notices/interrupt.library/CMakeAmigaCommon-MPL-2.0"
cp tools/AROSBootstrap/README.md "$notices/AROSBootstrap/"

# The standalone kernel embeds upstream's ROM. The AmigaOS kernel uses
# the separate powerpc.library revision recorded by the tools gitlink.
firmware=$(LC_ALL=C strings -a "$pc/standalone.img" |
    sed -nE 's/^\$VER: Emu68-PowerPC-ROM .* git:([0-9a-f]+)$/\1/p')
if [[ ! $firmware =~ ^[0-9a-f]{7,40}$ ]]; then
    echo "Expected one PowerPC ROM revision in standalone.img" >&2
    exit 1
fi

{
    echo "https://github.com/AmigaPorts/x86ume/tree/$(git rev-parse HEAD)"
    echo "SysInfo font: examples/SysInfo/topaz.c, Copyright 1995-2011 The AROS Development Team (APL 1.1)"
    echo "Standalone PowerPC firmware: https://github.com/michalsc/powerpc.library/tree/$firmware"
    echo "https://github.com/AmigaPorts/x86ume-tools/tree/$(git -C tools rev-parse HEAD)"
    git submodule status
    git -C tools submodule status | grep '^ '
    git -C tools/interrupt.library submodule status
    git -C tools/rondoval/poseidon submodule status
    echo "https://github.com/rondoval/emu68-driver-stack/tree/$(git -C "$stack" rev-parse HEAD)"
    dpkg-query -W grub-pc-bin
} >"$pc/SOURCES.txt"

# The independent GRUB and xHCI programs ship with corresponding sources.
# Keep the release toolchains and SDKs outside the source archive.
git -C tools/rondoval/xhci archive --prefix=xhci/ HEAD | tar xf - -C "$sources"
git -C "$stack" archive --prefix=driver-stack/ HEAD | tar xf - -C "$sources"
for dep in emu68-common emu68-gic400-library emu68-pcie-library; do
    git -C "$stack/components/$dep" archive --prefix="driver-stack/components/$dep/" HEAD |
        tar xf - -C "$sources"
done
cp tools/rondoval/CMakeLists.txt "$sources/"
cp -R tools/rondoval/cmake scripts/pc "$sources/"
cp "$pc/SOURCES.txt" "$sources/"
test -n "$(find "$sources/grub" -name '*.dsc' -print -quit)"
(
    cd "$pc"
    sha256sum standalone.img amiga.img AROSBootstrap SysInfo pc.dtb x86ume-usb.img > SHA256SUMS
    zip -qr "$out/x86ume-pc.zip" README.md SOURCES.txt SHA256SUMS licenses \
        standalone.img amiga.img AROSBootstrap SysInfo pc.dtb x86ume-usb.img make-usb.py grub.cfg
)
(cd "$out" && zip -qr x86ume-pc-sources.zip sources)
