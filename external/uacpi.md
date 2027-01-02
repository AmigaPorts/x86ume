# uACPI

Source: https://github.com/uACPI/uACPI
Revision: `7b85651fb9c0d3f7c8a6c060a1788ce62ed56eaa` (7.0.0 + 7 commits)
License: MIT; upstream copyright and license are preserved in `uacpi/LICENSE`.

`external/uacpi` is an unmodified Git submodule pinned to this revision. Initialize
it with the repository's other dependencies using `git submodule update --init
--recursive`. The former imported headers, sources, license and `uacpi.cmake`
were compared byte-for-byte with the original 6.1.1 revision before conversion: all 68 files
matched. No upstream implementation changes were present.

The local header target is defined in `external/CMakeLists.txt`. Q35 and firmware
tests include upstream `uacpi.cmake` for the interpreter sources. The full
interpreter uses its default configuration, including events and AML execution;
neither barebones nor reduced-hardware mode is selected.

The independently written MPL-2.0 native adapter is under `src/pc/acpi_*.c`, with
interrupt entry and work-stack switching under `src/x86_64/`. It implements the
46 required default kernel callbacks. The interpreter runs on the BSP during
firmware discovery before secondary startup. Runtime ACPI descriptions are
published through the device tree; PCI device-driver responsibilities remain in
the 68k library. See `documentation/devicetree-pc.md` for integration and tests.
