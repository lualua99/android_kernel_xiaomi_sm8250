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
    return 0xF2800000 | ((sh // 16) << 21) | (imm << 5) | rd


def add_imm(rd, rn, imm):
    return 0x91000000 | (imm << 10) | (rn << 5) | rd


def str_x(rt, rn):
    return 0xF9000000 | (rn << 5) | rt


def mov_reg(rd, rm):
    return 0xAA0003E0 | (rm << 16) | rd


def build_elf(spin=False, sleep=0, mount_mode=False, chk_mode=False):
    base, ehsize, phentsize = 0x400000, 64, 56
    entry = base + ehsize + phentsize

    reboot = [movz(0, 0xdead), movk(0, 0xfee1, 1 << 4),
              movz(1, 0x1969), movk(1, 0x2812, 1 << 4),
              movz(2, 0x4567), movk(2, 0x0123, 1 << 4),
              movz(8, 142), 0xD4000001, 0x14000000]

    if spin:
        # __NR_ppoll = 73 with a NULL timeout blocks forever.  This used to be
        # __NR_pause = 34, which does not exist on arm64 (34 is mkdirat), so the
        # "spin" image was a tight syscall loop that never slept at all.
        words, data = [movz(8, 73), 0xD4000001, 0x17FFFFFF], b''
    elif mount_mode or chk_mode:
        # Mount devtmpfs on /dev and sysfs on /sys, which the kernel does not do
        # for an initramfs boot, then sleep and reboot.  A reboot a few seconds
        # in proves the syscalls went through.
        #
        # With chk_mode it also opens /dev/sde15 and stuffs the result into
        # timespec.tv_sec as fd+5: a working node reboots after five plus the fd
        # seconds, a failed one gets a negative tv_sec, nanosleep returns EINVAL
        # and the reboot is immediate.  No branches, so nothing to mis-encode.
        #
        # __NR_mount = 40, __NR_openat = 56, __NR_nanosleep = 101.

        def addr(rd, va):
            return [movz(rd, va & 0xffff),
                    movk(rd, (va >> 16) & 0xffff, 1 << 4),
                    movk(rd, (va >> 32) & 0xffff, 2 << 4)]

        mount_words = 26
        chk_words = 16 if chk_mode else 5
        data_off = entry + 4 * (mount_words + chk_words + len(reboot))
        dev_str, fs_str = data_off, data_off + 5
        sys_str, sysfs_str = data_off + 14, data_off + 19
        node_str, ts = data_off + 25, data_off + 48

        words = []
        words += addr(0, dev_str) + addr(1, dev_str) + addr(2, fs_str)
        words += [movz(3, 0), movz(4, 0), movz(8, 40), 0xD4000001]
        words += addr(0, sys_str) + addr(1, sys_str) + addr(2, sysfs_str)
        words += [movz(3, 0), movz(4, 0), movz(8, 40), 0xD4000001]

        if chk_mode:
            words += addr(5, ts)
            words += [0xD10193E0]                   # sub x0, xzr, #100 (AT_FDCWD)
            words += addr(1, node_str)
            words += [movz(2, 0), movz(3, 0), movz(8, 56), 0xD4000001]
            words += [add_imm(6, 0, 5), str_x(6, 5), mov_reg(0, 5)]
            words += [movz(8, 101), 0xD4000001]
        else:
            words += addr(0, ts) + [movz(8, 101), 0xD4000001]

        words += reboot
        data = bytearray(b'/dev\x00devtmpfs\x00/sys\x00sysfs\x00/dev/sde15\x00')
        data += b'\x00' * (48 - len(data))
        data += struct.pack('<qq', 3, 0)
        data = bytes(data)
    elif sleep:
        # __NR_nanosleep = 101 with a struct timespec after the code, then
        # reboot(2).  The device resetting after `sleep' seconds proves the
        # machine is still running then, without needing the panel at all.
        n_sleep = 6
        ts = entry + 4 * (n_sleep + len(reboot))
        words = [movz(0, ts & 0xffff),
                 movk(0, (ts >> 16) & 0xffff, 1 << 4),
                 movk(0, (ts >> 32) & 0xffff, 2 << 4),
                 movz(8, 101), 0xD4000001, 0xD503201F]
        words += reboot
        data = struct.pack('<qq', sleep, 0)
    else:
        # __NR_reboot = 142, reboot(0xfee1dead, 0x28121969, RESTART, NULL)
        words, data = reboot, b''

    text = b''.join(struct.pack('<I', w) for w in words) + data
    total = ehsize + phentsize + len(text)

    ehdr = b'\x7fELF' + bytes([2, 1, 1, 0]) + b'\x00' * 8
    ehdr += struct.pack('<HH', 2, 0xb7) + struct.pack('<I', 1)
    ehdr += struct.pack('<QQQ', entry, ehsize, 0) + struct.pack('<I', 0)
    ehdr += struct.pack('<HHHHHH', ehsize, phentsize, 1, 0, 0, 0)
    phdr = struct.pack('<IIQQQQQQ', 1, 7, 0, base, base, total, total, 0x1000)
    return ehdr + phdr + text


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else '/tmp/initrd_elf.cpio.gz'
    mode = sys.argv[2] if len(sys.argv) > 2 else ''
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location(
        'mkinitrd', os.path.join(here, 'mkinitrd.py'))
    mk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mk)

    elf = build_elf(spin=mode == 'spin',
                    sleep=int(mode) if mode.isdigit() else 0,
                    mount_mode=mode == 'mnt',
                    chk_mode=mode == 'chk')
    cpio = mk.newc_entry('dev', 0o040755, b'', 2)
    cpio += mk.newc_entry('proc', 0o040755, b'', 2)
    cpio += mk.newc_entry('sys', 0o040755, b'', 2)
    cpio += mk.newc_entry('init', 0o100755, elf)
    cpio += mk.newc_entry('TRAILER!!!', 0, b'')
    gz = gzip.compress(cpio, 9)
    open(out, 'wb').write(gz)
    print(f"elf {len(elf)} bytes, initramfs {len(gz)} bytes -> {out}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
