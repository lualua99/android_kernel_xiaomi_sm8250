#!/usr/bin/env python3
"""Build a minimal aarch64 initramfs from TWRP's static busybox.

usage: mkinitrd.py <twrp.cpio> <out.cpio.gz>

Layout: /init (shell script), /bin/busybox, /bin/sh -> busybox.  The script
paints a black band at the top of the bootloader splash through /dev/mem (when
that is available), logs to /dev/kmsg, waits 15s and then resets, so a boot
that reaches userspace is visible as a longer, differently timed boot.
"""

import gzip
import struct
import sys

INIT = b"""#!/bin/busybox sh
/bin/busybox mount -t proc none /proc
/bin/busybox mount -t sysfs none /sys
/bin/busybox mount -t devtmpfs none /dev 2>/dev/null
/bin/busybox mknod -m 600 /dev/mem c 1 1 2>/dev/null
# 1 MiB black band at the top of the splash region (0x9c000000), best effort
/bin/busybox dd if=/dev/zero of=/dev/mem bs=1M count=1 seek=2496 conv=notrunc 2>/dev/null \\
	&& /bin/busybox echo "alioth: splash band written" > /dev/kmsg
/bin/busybox echo "alioth: initramfs userspace up" > /dev/kmsg
/bin/busybox sleep 15
/bin/busybox echo "alioth: initramfs resetting now" > /dev/kmsg
/bin/busybox reboot -f
"""


def find_member(cpio, want):
    i = 0
    while i < len(cpio):
        if cpio[i:i + 6] not in (b'070701', b'070702'):
            break
        def f(o):
            return int(cpio[i + o:i + o + 8], 16)
        size = f(54)
        namesz = f(94)
        name = cpio[i + 110:i + 110 + namesz - 1].decode(errors='replace')
        data_off = (i + 110 + namesz + 3) // 4 * 4
        if name == want:
            return cpio[data_off:data_off + size]
        i = (data_off + size + 3) // 4 * 4
    return None


def newc_entry(name, mode, data, nlink=1):
    hdr = b'070701'
    # ino, mode, uid, gid, nlink, mtime, filesize, devmaj, devmin, rdevmaj,
    # rdevmin, namesize, check - 13 fields of 8 hex digits after the magic.
    fields = [0, mode, 0, 0, nlink, 0, len(data), 0, 0, 0, 0,
              len(name) + 1, 0]
    body = b''.join(b'%08x' % x for x in fields)
    hdr += body + name.encode() + b'\0'
    hdr = hdr.ljust((len(hdr) + 3) // 4 * 4, b'\0')
    out = hdr + data
    return out.ljust((len(out) + 3) // 4 * 4, b'\0')


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip())
        return 1
    cpio = open(sys.argv[1], 'rb').read()
    busybox = find_member(cpio, 'system/bin/busybox')
    if not busybox:
        print("busybox not found in the TWRP ramdisk")
        return 1

    out = b''
    out += newc_entry('dev', 0o040755, b'', 2)
    out += newc_entry('proc', 0o040755, b'', 2)
    out += newc_entry('sys', 0o040755, b'', 2)
    out += newc_entry('tmp', 0o041777, b'', 2)
    out += newc_entry('bin', 0o040755, b'', 2)
    out += newc_entry('bin/busybox', 0o100755, busybox)
    out += newc_entry('bin/sh', 0o120777, b'busybox')
    out += newc_entry('init', 0o100755, INIT)
    out += newc_entry('TRAILER!!!', 0, b'')

    open(sys.argv[2], 'wb').write(gzip.compress(out, 9))
    print(f"busybox {len(busybox)} bytes, cpio {len(out)} bytes, "
          f"gz {len(gzip.compress(out, 9))} bytes -> {sys.argv[2]}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
