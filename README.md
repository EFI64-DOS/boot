# EFI64-DOS UEFI loader

Reads the menu from the FAT ESP and loads the native PE32+ kernel (default `/KERNEL.EXE`) from an EFS partition on the same disk. On CD, the EFS region follows the FAT volume in the El Torito image. Only the EFI loader and menu configuration live on the ESP. The boot EFS supplies `/etc/runit`, applications and the installer manifest. The loader uses the sibling [efs](https://github.com/EFI64-DOS/efs) checkout. It passes the framebuffer and startup commands to it. Edit [blcfg.plist](blcfg.plist) to customize the boot menu and `runit/etc/runit/1` for shell startup commands. Rebuild `bootdisk` or `bootiso` after changing either file.

## Workspace build

This repository is part of the [EFI64-DOS organization](https://github.com/EFI64-DOS). Follow the [workspace clone instructions](https://github.com/EFI64-DOS/system#clone-the-workspace) and [build prerequisites](https://github.com/EFI64-DOS/system#build). Keep `boot/` alongside `system/` and run the following commands from their parent directory.

```sh
cmake -S system -B cmake-build-debug -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/system/x86_64-efi-toolchain.cmake"
cmake --build cmake-build-debug --target BOOTX64.EFI -j4
```

## License

Original EFI64-DOS contributions use [GPL-2.0-only OR GPL-3.0-or-later](LICENSE).

## OHCI keyboard input

The UEFI menu accepts firmware console input and can also poll a USB
boot-protocol keyboard on an unclaimed OHCI controller. Attach the keyboard
directly to a root port before the menu opens. The fallback handles one
keyboard, arrow keys, Enter and numeric selection. It leaves firmware-owned
controllers alone and releases its DMA buffer before kernel boot or GRUB
chainloading. Hub enumeration and hot-plug are handled by the kernel after
handoff.

From the workspace, build the ISO and run the QEMU regression with a matching
OVMF code image and variable-store template. The test disables PS/2, uses
disposable storage and checks navigation and keyboard detection after boot.

```sh
cmake --build cmake-build-debug --target installer-iso -j4
python3 boot/tests/ohci_menu.py cmake-build-debug/EFI64DOS-Installer.iso \
  /opt/homebrew/share/qemu/edk2-x86_64-code.fd \
  /opt/homebrew/share/qemu/edk2-i386-vars.fd
```

Append `--shortcut` to launch Setup with the number key instead of Enter.

## Display preferences

The loader reads `resolution=WIDTHxHEIGHT` from `/etc/preferences.conf` on
the same EFS volume as the kernel. The file is limited to 256 bytes.
UEFI selects the requested linear 32-bit GOP mode. Its fallback is the largest supported mode up to 1280×800.
Missing or malformed settings select the default. Use GUI Preferences
to choose a mode for the next boot.
