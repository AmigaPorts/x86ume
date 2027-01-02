# Boot x86ume on a PC or in QEMU

Download **x86ume-pc.zip** from [Releases](https://github.com/AmigaPorts/x86ume/releases)
and extract it. Start with **standalone SysInfo** to check the CPU and display.
It needs no Amiga files. The **AmigaOS** option uses your own Kickstart and
bootable Amiga hard disk image.

| Start here | Standalone | AmigaOS |
| --- | --- | --- |
| [QEMU](#boot-in-qemu) | Boot the supplied GRUB image | Pass your ROM and disk directly to QEMU |
| [PC](#boot-a-pc-from-usb) | Flash the supplied image | Create a combined image, flash it and copy your ROM |

## Prepare your computer

You can prepare a stick on any of these systems. Only install the tools you
need. [Etcher](https://etcher.balena.io/) writes the USB stick on all three.
Python 3 is only needed to add an Amiga disk to the stick.

| Host | QEMU | Python for the AmigaOS stick |
| --- | --- | --- |
| macOS | `brew install qemu` with Homebrew | `brew install python` |
| Debian / Ubuntu | `sudo apt install qemu-system-x86` | `sudo apt install python3` |
| Windows | Install the 64-bit build linked from [QEMU](https://www.qemu.org/download/#windows) | Install [Python 3](https://www.python.org/downloads/windows/) with the Python launcher |

Open Terminal or PowerShell **in the extracted folder** containing
`x86ume-usb.img`. On Windows, if QEMU is missing from PATH, run
`$env:Path += ";C:\Program Files\qemu"` in that PowerShell window.

### Files for AmigaOS

Put copies of these two files in the extracted folder. Keep the originals safe.

* **kick.rom** — a raw Kickstart ROM. The reference setup uses a 512 KiB
  A1200 Kickstart 47.115 with AmigaOS 3.2.3. AROSBootstrap loads it at boot.
* **disk.rdb** — an uncompressed, whole Amiga hard disk image with 512-byte
  sectors, a Rigid Disk Block (RDB), and an installed system on a bootable
  partition. A single filesystem hardfile or an ADF won't work.

Close any emulator or tool using the disk before continuing. These files and
Picasso96 are separate from the release.

## Boot in QEMU

Each command is a single line and works in Terminal or PowerShell. These
examples use Q35, software CPU emulation (TCG) and standard VGA. Hardware
virtualization is optional. The first boot may take a little while.
Press **Ctrl+Alt** to release the mouse.

### Standalone in QEMU

```text
qemu-system-x86_64 -machine q35 -cpu max -accel tcg,thread=multi -smp 4 -m 4G -vga std -nic none -drive "file=x86ume-usb.img,format=raw,if=ide,snapshot=on"
```

Let GRUB select **x86ume - standalone (SysInfo)**. Look for benchmark
results on the display. This example finishes and leaves the results on
screen. Close QEMU when done.

### AmigaOS in QEMU

With both [AmigaOS files](#files-for-amigaos) in place, run this command.
It loads the kernel, bootstrap, ROM and device tree directly and attaches
the RDB disk to Q35's SATA controller. No USB stick is needed.

```text
qemu-system-x86_64 -machine q35 -cpu max -accel tcg,thread=multi -smp 4 -m 4G -vga std -nic none -device qemu-xhci,id=usb -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0 -kernel amiga.img -initrd "AROSBootstrap,kick.rom,pc.dtb" -append "enable_cache ppc_enable kickstart=kick.rom" -drive "file=disk.rdb,format=raw,if=ide,snapshot=on"
```

Expect your installed system to start. An insert-disk screen means Kickstart
ran but found no bootable system. Check the RDB and boot priority.
**Changes disappear when QEMU exits.** To save them, use a working copy of
the disk and remove `,snapshot=on` from the command.

For a custom Q35 setup, keep `qemu-xhci` on the root bus as shown above
unless you need a bridge. If you use QEMU's `pci-bridge` with hot-plug
enabled and see `PCI memory exceeds the native physical window`, replace
`-cpu max` with `-cpu max,phys-bits=38`. This keeps firmware assignments
within x86ume's address range.

If an older build stops with `Cannot bound PCI bus master window`, move
`qemu-xhci` to the root bus or add `,shpc=off` to `pci-bridge` if you
can do without PCI hot-plug. GRUB can leave USB active, so x86ume keeps
the bridge forwarding traffic while it checks the register size.

## Boot a PC from USB

Use a dedicated x86_64 test PC. The image boots **GRUB in legacy BIOS mode
from an MBR disk**. A UEFI-only machine cannot boot it. GPT support in the
SATA and Neptune storage drivers does not provide UEFI boot.

### BIOS settings

Record the current settings first. Boot mode and storage changes can prevent
an installed OS from starting. Keep any disk recovery keys available and
disconnect unrelated drives before testing.

| Setting | What to select |
| --- | --- |
| Boot | Legacy BIOS or CSM, USB boot enabled, Secure Boot off. Enable legacy USB keyboard support for GRUB. |
| Display | Legacy video option ROM with VBE support for 1024×768 at 16 bits per pixel. |
| CPU and memory | Start with four logical CPUs and 4 GiB RAM. The CPU needs AVX, XSAVE, FMA, POPCNT and NX. Enable Execute Disable / NX. |
| Interrupts and timer | Enable ACPI, I/O APIC and 64-bit HPET where configurable. Use xAPIC mode. |
| Storage | Enable xHCI for USB devices. Use AHCI for SATA disks. |

**If SysInfo works but AmigaOS cannot find the disk**, check Intel VT-d or
AMD IOMMU (AMD-Vi). The current `pcie.library` refuses direct DMA when the
firmware advertises a DMAR or IVRS table. GRUB can still read the stick and
start AROSBootstrap before AmigaOS needs its own USB or SATA driver.

On a dedicated test PC, try switching DMA remapping off for the test.
Leave Intel VT-x or AMD SVM at its usual setting if the BIOS exposes CPU
virtualization separately. Above 4G Decoding is another independent setting.
Try it off if PCI resources are out of range. Restore the original settings
after testing.

### Standalone USB stick

Select **x86ume-usb.img** and follow [Write the stick](#write-the-stick).
GRUB starts SysInfo by default after eight seconds.

### AmigaOS USB stick

1. Prepare the [AmigaOS files](#files-for-amigaos). Allow space on both your
   computer and the stick for the size of `disk.rdb` plus 129 MiB.
2. Run the command for your host in the extracted folder.

   | Host | Command |
   | --- | --- |
   | macOS or Linux | `python3 make-usb.py disk.rdb my-usb.img` |
   | Windows PowerShell | `py -3 make-usb.py disk.rdb my-usb.img` |

   The script creates a new file. It keeps GRUB and the FAT32 boot volume
   in place and appends the RDB disk as the second MBR partition, type
   **0x76**. It leaves the original files unchanged.
3. [Write the stick](#write-the-stick) using **my-usb.img**. Reinsert it.
4. Copy **kick.rom** to the top level of the **X86UME** FAT32 volume beside
   `amiga.img`. Use Finder on macOS, the file manager on Linux or File
   Explorer on Windows. Show file extensions to avoid `kick.rom.rom`.
   **Decline any prompt to format or initialize the Amiga partition.**
5. Eject the stick cleanly. Boot it and select **x86ume - AmigaOS** before
   the countdown ends. This entry appears only when GRUB finds `/kick.rom`.
   AmigaOS saves changes directly to the stick. Wait for writes to finish
   before powering down.

### Write the stick

**Flashing erases the entire selected drive.** Back it up first. In Etcher
choose **Flash from file**, select the image for your boot path, and use
**Select target** to verify the USB drive by name and capacity. Click
**Flash** and wait for verification. The image already contains GRUB and the
partition table. For AmigaOS, complete the ROM copy above before booting.

Use the PC's one-time boot menu and select the legacy USB entry. If the
stick is missing, check CSM and USB boot. If GRUB appears but the screen
goes blank, check the video mode and try standalone first.
