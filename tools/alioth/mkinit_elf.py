#!/usr/bin/env python3
"""Build the 156-byte aarch64 /init that only calls reboot(2).

It exists to talk to the kernel with no libc, no busybox and no shell: if this
reboots, EL0, the syscall path and kernel_restart() all work.  Used while
bisecting why busybox hangs at startup.

usage: mkinit_elf.py [out.cpio.gz] [spin]

With "spin" the program stops after pause(2) instead, so the kernel keeps
running and whatever the boot log painted on the panel stays there.
"""
import gzip
import importlib.util
import os
import struct
import sys


def movz(rd, imm, sh=0):
    return 0xD2800000 | (sh << 21) | (imm << 5) | rd


def movk(rd, imm, sh=0):
    return 0xF2A00000 | (sh << 21) | (imm << 5) | rd


def build_elf(spin=False):
    if spin:
        # __NR_ppoll = 73 with a NULL timeout blocks forever.  This used to be
        # __NR_pause = 34, which does not exist on arm64 (34 is mkdirat), so the
        # "spin" image was a tight syscall loop that never slept at all.
        words = [movz(8, 73), 0xD4000001, 0x17FFFFFF]
    else:
        # __NR_reboot = 142, reboot(0xfee1dead, 0x28121969, RESTART, NULL)
        words = [movz(0, 0xdead), movk(0, 0xfee1, 1 << 4),
                 movz(1, 0x1969), movk(1, 0x2812, 1 << 4),
                 movz(2, 0x4567), movk(2, 0x0123, 1 << 4),
                 movz(8, 142), 0xD4000001, 0x14000000]
    text = b''.join(struct.pack('<I', w) for w in words)

    base, ehsize, phentsize = 0x400000, 64, 56
    entry = base + ehsize + phentsize
    total = ehsize + phentsize + len(text)

    ehdr = b'\x7fELF' + bytes([2, 1, 1, 0]) + b'\x00' * 8
    ehdr += struct.pack('<HH', 2, 0xb7) + struct.pack('<I', 1)
    ehdr += struct.pack('<QQQ', entry, ehsize, 0) + struct.pack('<I', 0)
    ehdr += struct.pack('<HHHHHH', ehsize, phentsize, 1, 0, 0, 0)
    phdr = struct.pack('<IIQQQQQQ', 1, 7, 0, base, base, total, total, 0x1000)
    return ehdr + phdr + text


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else '/tmp/initrd_elf.cpio.gz'
    spin = len(sys.argv) > 2 and sys.argv[2] == 'spin'
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location(
        'mkinitrd', os.path.join(here, 'mkinitrd.py'))
    mk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mk)

    elf = build_elf(spin)
    cpio = mk.newc_entry('dev', 0o040755, b'', 2)
    cpio += mk.newc_entry('proc', 0o040755, b'', 2)
    cpio += mk.newc_entry('init', 0o100755, elf)
    cpio += mk.newc_entry('TRAILER!!!', 0, b'')
    gz = gzip.compress(cpio, 9)
    open(out, 'wb').write(gz)
    print(f"elf {len(elf)} bytes, initramfs {len(gz)} bytes -> {out}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
