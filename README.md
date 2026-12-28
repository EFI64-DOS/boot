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
