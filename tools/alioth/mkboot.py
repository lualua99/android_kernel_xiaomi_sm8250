#!/usr/bin/env python3
"""Repack an Android boot image (header v3/v4) with a new kernel, keeping the
template's ramdisk/cmdline.  Used to `fastboot boot` an experimental kernel
without touching any partition."""
import struct
import sys

PAGE = 4096


def align(x, p=PAGE):
    return (x + p - 1) // p * p


def main():
    if len(sys.argv) != 4:
        print("usage: mkboot.py <template_boot.img> <new_kernel> <out.img>")
        return 1
    tpl, kern, out = sys.argv[1:4]

    t = open(tpl, 'rb').read()
    if t[:8] != b'ANDROID!':
        print("template is not an Android boot image")
        return 1

    ksize, rsize, osver, hsize = struct.unpack_from('<IIII', t, 8)
    hv = struct.unpack_from('<I', t, 40)[0]
    if hv < 3:
        print(f"unsupported header version {hv}")
        return 1

    r_off = align(align(hsize) + ksize)
    ramdisk = t[r_off:r_off + rsize]

    kernel = open(kern, 'rb').read()

    hdr = bytearray(t[:hsize])
    struct.pack_into('<I', hdr, 8, len(kernel))
    # ramdisk_size unchanged

    body = bytes(hdr).ljust(align(hsize), b'\0')
    body += kernel.ljust(align(len(kernel)), b'\0')
    body += ramdisk

    open(out, 'wb').write(body)
    print(f"template : kernel={ksize} ramdisk={rsize} hdr_ver={hv} hdr_size={hsize}")
    print(f"new      : kernel={len(kernel)} ramdisk={len(ramdisk)} "
          f"total={len(body)}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
