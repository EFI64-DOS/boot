# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
"""Boot the installer with an OHCI keyboard and no i8042 or serial input."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


def run(args, work):
    log = work / "serial.log"
    variables = work / "vars.fd"
    shutil.copyfile(args.variables, variables)
    disk = work / "target.img"
    with disk.open("xb") as fp:
        fp.truncate(128 << 20)
    command = [
        "qemu-system-x86_64", "-machine", "pc,i8042=off", "-m", "512",
        "-display", "none", "-monitor", "stdio", "-serial", f"file:{log}",
        "-no-reboot", "-boot", "d", "-cdrom", str(args.iso),
        "-drive", f"if=pflash,format=raw,readonly=on,file={args.code}",
        "-drive", f"if=pflash,format=raw,file={variables}",
        "-drive", f"if=ide,format=raw,file={disk}",
        "-device", "pci-ohci,id=h,num-ports=4",
        "-device", "usb-mouse,bus=h.0,port=1",
        "-device", "usb-kbd,bus=h.0,port=2",
    ]
    guest = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)

    def wait(message, count=1):
        deadline = time.monotonic() + 40
        while guest.poll() is None and time.monotonic() < deadline:
            if log.exists() and log.read_text(errors="replace").count(message) >= count:
                return
            time.sleep(.1)
        trace = log.read_text(errors="replace") if log.exists() else ""
        raise RuntimeError(f"Waiting for {message!r} x{count}\n{trace}")

    def key(name):
        print(f"sendkey {name} 100", file=guest.stdin, flush=True)
        time.sleep(.3)

    try:
        wait("Number to launch")
        key("down")
        wait("> 2. Install EFI64-DOS")
        key("up")
        wait("> 1. EFI64-DOS prompt", 2)
        if args.shortcut:
            key("2")
        else:
            key("down")
            wait("> 2. Install EFI64-DOS", 2)
            key("ret")
        wait("Loading from EFS")
        wait("OHCI port 2 HID keyboard")
        wait("Installer: Text Setup")
        print("OHCI menu selection and kernel handoff passed")
    finally:
        if guest.poll() is None:
            print("quit", file=guest.stdin, flush=True)
            guest.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("code", type=Path)
    parser.add_argument("variables", type=Path)
    parser.add_argument("--shortcut", action="store_true")
    with tempfile.TemporaryDirectory() as directory:
        run(parser.parse_args(), Path(directory))
