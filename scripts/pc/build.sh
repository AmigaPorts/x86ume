#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# Run from the repository root with the pinned tools checkout in tools/.
set -euo pipefail

out=$(realpath -m "${1:?Supply an empty build directory}")
mkdir -p "$out"/{ndk,pc}
m68k=amigadev/crosstools:m68k-amigaos-gcc10@sha256:4dc979551c4a58a115beeaa3f4b3513f62395e63aee9a155d777a11ea5e176c3
x86=x86ume-pc:$(sha256sum scripts/pc/Dockerfile | cut -c1-16)
docker build --load -t "$x86" - <scripts/pc/Dockerfile
container=(docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/src" -v "$out:/build"
           -w /src -e HOME=/build -e LC_ALL=C --entrypoint /bin/bash)

# Neptune and xHCI remain separate guest modules with their own build roots.
"${container[@]}" "$m68k" -ec '
    sdk=/opt/m68k-amigaos/m68k-amigaos
    cp -R "$sdk/ndk-include/." /build/ndk/
    cmake -G Ninja -S cmake/pc-tools -B /build/modules -DCMAKE_BUILD_TYPE=Release \
        -DM68K_CPU=custom -DM68K_FPU=custom -DM68K_CRT=custom \
        "-DCMAKE_C_FLAGS=-fomit-frame-pointer -finline-stringops=memcpy"
    cmake --build /build/modules --target pc_modules --parallel 4
    /usr/bin/cmake --install /build/modules --prefix /build --component pc_headers
    cp /build/modules/AROSBootstrap/AROSBootstrap /build/pc/

    export C_INCLUDE_PATH=/build/modules/devicetree.resource/include:/build/modules/mailbox.resource/include:/src/tools/mailbox.resource/include
    export MUI_INCLUDE_DIR="$sdk/include" SANA2_INCLUDE_DIR="$sdk/ndk-include"
    cmake -S tools/rondoval -B /build/usb
    cmake --build /build/usb --parallel 4
    cp /build/usb/*.h /build/include/
'

# The firmware is a 32-bit big-endian ELF converted to a raw ROM.
cmake -S tools/powerpc.library/ppc -B "$out/ppc" -G Ninja \
    -DPPC_REQUIRE_MAPPINGS=ON \
    -DCMAKE_TOOLCHAIN_FILE="$PWD/toolchains/ppc-linux-gnu.cmake" \
    -DCMAKE_C_FLAGS="-I$out/ndk"
cmake --build "$out/ppc" --parallel 4
cp "$out/ppc/ppc_rom.h" "$out/include/"

"${container[@]}" "$x86" -ec '
    dtc -I dts -O dtb -o /build/pc/pc.dtb scripts/q35-black.dts
    for variant in standalone amiga; do
        options=()
        if [[ $variant == amiga ]]; then
            options=(-DAMIGA_MEMORY_LAYOUT=ON -DPC_ROM_USB=ON -DPC_ROM_HEADERS_DIR=/build/include)
        fi
        cmake -G Ninja -S . -B "/build/$variant" -DTARGET=q35 -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_TOOLCHAIN_FILE=/src/toolchains/x86_64-elf.cmake "${options[@]}"
        cmake --build "/build/$variant" --parallel 4 --target Emu68.elf
        gzip -dc "/build/$variant/Emu68.img.gz" >"/build/pc/$variant.img"
    done
'
grub-file --is-x86-multiboot "$out/pc/standalone.img"
grub-file --is-x86-multiboot "$out/pc/amiga.img"

cp examples/SysInfo/sysinfo "$out/pc/SysInfo"
cp scripts/pc/{grub.cfg,make-usb.py} "$out/pc/"
(cd "$out" && python3 "$OLDPWD/scripts/pc/disk.py" pc)
