# Getting started with Emu68 PC driver development

Write the driver as an ordinary **68k AmigaOS driver**. Emu68 runs the CPU instructions. The driver discovers and operates real hardware through the AmigaOS libraries. Use QEMU to establish a working boot, then PXE-boot the same build on the machine with the actual card. Keep Kickstart intact and follow the existing Pi driver design wherever it applies. [Fork contribution rules](https://github.com/MBeijer/Emu68/blob/x86_64-wip/AGENTS.md)

**Fastest start for a disk-loaded driver:** Get a matching `Emu68.img` and `AROSBootstrap` from a working PC setup. On an existing PXE server, the active GRUB entry names both files (`multiboot` and the first `module`). Copy them and your own ROM (named `Kickstart.rom`) into `netboot/emu68/test/` and start at step 2. You can iterate on a network or graphics driver without rebuilding Emu68.

## 1. Build the PC image

Use an x86-64 Linux workstation with recent GCC/G++ supporting C23 and C++23, CMake, Ninja, Git, binutils, `dtc`, `xxd`, gzip and Docker. The PC port uses two repositories:

```sh
git clone --branch x86_64-wip --recurse-submodules https://github.com/AmigaPorts/x86ume.git
cd Emu68
git clone --branch feature/wip --recurse-submodules https://github.com/MBeijer/x86ume-tools.git tools
```

Use emulator commit `7e591005` or later for the USB build. The Q35 build compiles the bootstrap and the 68k Residents embedded in the PC image. [PC build fix](https://github.com/MBeijer/Emu68/commit/7e591005)

```sh
cmake -S . -B build-pc -G Ninja -DTARGET=q35 -DVARIANT=none \
    -DCMAKE_TOOLCHAIN_FILE=toolchains/x86_64-elf.cmake -DCMAKE_BUILD_TYPE=Release \
    -DAMIGA_MEMORY_LAYOUT=ON -DPC_ROM_USB=ON
cmake --build build-pc --target Emu68.elf --parallel

mkdir -p netboot/emu68/test
gzip -dc build-pc/Emu68.img.gz > netboot/emu68/test/Emu68.img
cp build-pc/emu68-tools-prefix/src/emu68-tools-build/AROSBootstrap/AROSBootstrap netboot/emu68/test/
cp /path/to/your/A1200.47.115.rom netboot/emu68/test/Kickstart.rom
```

Supply your own original Kickstart and a bootable AmigaOS disk. The example uses the A1200 AmigaOS 3.2.3 ROM. `AROSBootstrap` loads it as a separate module. Keep `FORCE_ROM_BOOT` off. `PC_ROM_USB` includes separately licensed Poseidon and xHCI modules for USB boot and input. For standalone programs such as SysInfo, use a separate default-layout build with both `AMIGA_MEMORY_LAYOUT` and `PC_ROM_USB` off. A standalone program needs neither Kickstart nor a disk.

## 2. Establish a QEMU baseline

Run this from the checkout, substituting a bootable raw disk image with an Amiga Rigid Disk Block (RDB). Close any other emulator using that image. `snapshot=on` discards guest writes at exit, which is useful for repeating the same test.

```sh
boot=netboot/emu68/test
qemu-system-x86_64 -machine q35 -cpu max -accel tcg,thread=multi \
    -smp 4 -m 4G -vga std -serial stdio -monitor none -no-reboot \
    -device qemu-xhci,id=usb -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0 \
    -kernel "$boot/Emu68.img" -initrd "$boot/AROSBootstrap,$boot/Kickstart.rom" \
    -append 'enable_cache kickstart=Kickstart.rom' \
    -drive file=/path/to/workbench.img,format=raw,if=none,id=os,snapshot=on \
    -device ide-hd,drive=os,bus=ide.0
```

Q35's `ide.0` here is a port on its AHCI controller. The expected result is Workbench. The insert-disk screen shows that Kickstart ran and is still looking for boot media. A working framebuffer is enough to start testing a network, audio or storage driver.

| Target setting | What to use |
|---|---|
| Network boot | Legacy BIOS/CSM, wired IPv4 PXE, network first. In a VM use SeaBIOS. The GRUB image below is for BIOS PXE. |
| CPU and interrupts | Start with four logical CPUs. The backend checks AVX, XSAVE, FMA, POPCNT and NX among its CPU requirements. Use xAPIC mode on hardware and leave the I/O APIC enabled. |
| Timer | Expose ACPI and a 64-bit HPET. For a libvirt VM check its XML for an explicitly disabled HPET. QEMU TCG works without host virtualization. |
| Boot disk | Use SATA in AHCI mode or a USB drive with a bootable RDB partition and its filesystem. The PXE NIC downloads the boot files. AmigaOS subsequently mounts its own disk. |
| PCI DMA | The current PCI library needs direct DMA. If firmware enables DMA remapping for the device, use a test configuration with VT-d/AMD IOMMU disabled. Above-4G decoding is a separate setting. For a VM that reports PCI memory outside the 320 GiB native window, a 38-bit guest physical-address width keeps firmware BAR placement in reach. |

## 3. Serve a repeatable PXE test

Install the GRUB BIOS modules and network utilities on the workstation (Debian packages `grub-pc-bin` and `grub-common`). Use the staging tree from step 1. Substitute your TFTP server's **static LAN address** for the example below. Embedding it matters when the DHCP server and TFTP server are different machines.

```sh
root="$PWD/netboot"
server=192.0.2.10
grub-mknetdir -d /usr/lib/grub/i386-pc --net-directory="$root" \
    --subdir=emu68/grub --locales='' --fonts=''
cat > "$root/early.cfg" <<EOF
set net_default_server=$server
set root=(tftp,$server)
set prefix=(tftp,$server)/emu68/grub
EOF
grub-mkimage -O i386-pc-pxe -d /usr/lib/grub/i386-pc \
    -p "(tftp,$server)/emu68/grub" -c "$root/early.cfg" \
    -o "$root/emu68/grub/i386-pc/core.0" pxe tftp
```

Save this as `netboot/emu68/grub/grub.cfg`. Keep the video selection **after** `multiboot` and the bootstrap **before** the ROM. The name after `kickstart=` must match the ROM module name.

```grub
serial --unit=0 --speed=115200
terminal_output console serial
insmod vbe
insmod video
multiboot /emu68/test/Emu68.img enable_cache kickstart=Kickstart.rom
set gfxpayload=1024x768x16
module /emu68/test/AROSBootstrap AROSBootstrap
module /emu68/test/Kickstart.rom Kickstart.rom
boot
```

To test PXE privately in QEMU first, generate the GRUB loader above with `server=10.0.2.2`, QEMU's built-in TFTP address. Reuse the step 2 command, replacing its `-kernel`, `-initrd` and `-append` arguments with these two lines. Keep the disk attached for Workbench. This exercises the firmware, GRUB, both modules and disk boot without changing LAN DHCP.

```sh
    -boot n \
    -nic "user,model=e1000e,tftp=$PWD/netboot,bootfile=emu68/grub/i386-pc/core.0"
```

Regenerate the loader with the LAN server address for physical hardware.

Serve `netboot/` as a read-only TFTP root on your test LAN. Configure the **wired test NIC's MAC** in DHCP with next-server set to the TFTP host and boot filename `emu68/grub/i386-pc/core.0`. Keep the licensed ROM on the private test network. If your router supplies addresses but cannot set a boot filename, a dedicated dnsmasq proxy can advertise PXE only to your test machine. Example with an existing TFTP service (replace the interface, subnet, MAC and server):

```ini
port=0
interface=enp1s0
bind-interfaces
dhcp-range=192.0.2.0,proxy,255.255.255.0
dhcp-host=02:00:00:00:00:01,set:emu68
dhcp-ignore=tag:!emu68
pxe-service=tag:emu68,x86PC,"Emu68",emu68/grub/i386-pc/core.0,192.0.2.10
dhcp-boot=tag:emu68,emu68/grub/i386-pc/core.0,,192.0.2.10
```

If you have no TFTP service yet, add `enable-tftp` and `tftp-root=/absolute/path/to/netboot` to the same config. dnsmasq then serves the files read-only. On a dedicated test host, save it as `emu68-pxe.conf` and run:

```sh
dnsmasq --test --conf-file="$PWD/emu68-pxe.conf" &&
    sudo dnsmasq --keep-in-foreground --conf-file="$PWD/emu68-pxe.conf"
```

From a second machine, fetch `emu68/grub/i386-pc/normal.mod` and `emu68/test/Emu68.img` via TFTP. If the first loader downloads but GRUB times out on `normal.mod`, check the embedded server, prefix and file permissions. A chrooted TFTP server needs the files inside its root or bind-mounted there. [dnsmasq proxy PXE reference](https://thekelleys.org.uk/dnsmasq/docs/dnsmasq-man.html)

## 4. Write and test one driver

- **Start with the closest working driver.** Use sata.device for storage, bcm5720.device for SANA-II networking, or matrox.card for Picasso96. Build the chosen project standalone first. For example, from the emulator checkout:

  ```sh
  build-scripts/build-m68k-amigaos-cmake -S tools/sata.device -B build-sata \
      -DM68K_CPU=custom -DM68K_FPU=custom -DM68K_CRT=custom -DCMAKE_BUILD_TYPE=Release \
      '-DCMAKE_C_FLAGS=-fomit-frame-pointer -finline-stringops=memcpy'
  build-scripts/build-m68k-amigaos-cmake --build build-sata --parallel
  ```

- **Discover hardware from the guest.** Record the PCI vendor, device, subsystem and revision. Enumerate and claim the matching function through `pcie.library`. Use its translated resources, DMA and interrupt APIs. Use `devicetree.resource` for firmware-described hardware and `interrupt.library` for controller operations. A BAR is a bus address and can sit above 4 GiB. Never cast it to a 68k pointer. Exercise teardown as well as startup. [PCI SDK](https://github.com/AmigaPorts/pcie.library) · [Interrupt SDK](https://github.com/AmigaPorts/interrupt.library)
- **Follow the AmigaPorts project standard.** Keep the driver in its own buildable repository with `src/`, private and public headers, the existing CMake/CPM helpers, Resident and linker layout, format settings, license notices and a short README. For an exported library ABI, keep the SFD authoritative and use the shared `sfdc(...)` CMake function. Preserve vector offsets, register arguments, structure layouts and errors. Release the install tree as an LhA asset. Keep binaries out of Git. [Graphics library build and style](https://github.com/AmigaPorts/graphics.library) · [Device example](https://github.com/AmigaPorts/sata.device)
- **Give the LLM a bounded task.** Supply the project's `AGENTS.md`, the reference driver, the exact hardware ID, a vendor manual or permissively licensed reference, and one observable result. For example: *“Follow bcm5720.device. First add a read-only probe for this PCI ID and report its MAC. Show how each register is documented. Then verify one transmitted packet on a second machine before enabling interrupts.”* Review the diff and source licenses. Keep GPL implementation out of new drivers. Retain attribution. Disclose AI assistance and name the tested hardware in the PR.
- **Deploy at the layer that loads the driver.** For a disk-loaded driver, back up the old binary, copy the new one to its standard location (for example `DEVS:Networks/` or `LIBS:Picasso96/`), and restart the consumer or reboot. For a boot-critical driver, follow sata.device's generated header and Zorro III board Resident registration. Keep a known-good GRUB menu entry pointing to its own directory. When only the embedded driver changed, the next iteration on the test entry is:

  ```sh
  cmake --build build-pc --target Emu68.elf --parallel &&
      gzip -dc build-pc/Emu68.img.gz > netboot/emu68/test/Emu68.img.new &&
      mv netboot/emu68/test/Emu68.img.new netboot/emu68/test/Emu68.img
  ```

  Reboot the target and select the test entry. Renaming on the same filesystem lets TFTP serve a complete image throughout. If the bootstrap changed too, stage the pair together in a fresh directory before selecting it.
- **Check what actually ran.** Record the driver version/build, serial output and one end-to-end result: a packet received by a peer, a disk block read back intact, or audio heard through the selected AHI unit. QEMU can validate boot and an emulated device it provides. Validate card-specific registers, DMA, interrupt delivery and recovery on the actual hardware.
