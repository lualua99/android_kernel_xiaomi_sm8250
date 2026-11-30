#!/usr/bin/env python3
"""Replace the DTB inside an Android vendor_boot (header v3) image.

usage: vbpack.py <template_vendor_boot.img> <dtb> <out.img>

The ramdisk is copied from the template unchanged, so this only needs the
device tree.  Layout of a v3 image is

	header (header_size, 2112 bytes) | vendor_ramdisk | dtb

with every section page aligned; dtb_size lives at offset 2100.  Rebuilding
the whole image (instead of patching in place) keeps it valid when the new
DTB has a different size.
"""
import struct
import sys

PAGE = 4096
DTB_SIZE_OFFSET = 2100


def align(x, p=PAGE):
    return (x + p - 1) // p * p


def main():
    if len(sys.argv) != 4:
        print(__doc__.strip())
        return 1
    tpl, dtb_path, out = sys.argv[1:4]

    t = open(tpl, 'rb').read()
    if t[:8] != b'VNDRBOOT':
        print('template is not a vendor_boot image')
        return 1

    version, page, _, _, ramdisk_size = struct.unpack_from('<IIIII', t, 8)
    header_size = struct.unpack_from('<I', t, 2096)[0]
    old_dtb_size = struct.unpack_from('<I', t, 2096 + 4)[0]
    if version != 3:
        print(f'unsupported vendor_boot header version {version}')
        return 1
    if page != PAGE:
        print(f'unexpected page size {page}')
        return 1

    ramdisk = t[align(header_size):align(header_size) + ramdisk_size]
    dtb = open(dtb_path, 'rb').read()
    if dtb[:4] != b'\xd0\x0d\xfe\xed':
        print('not a flattened device tree')
        return 1

    header = bytearray(t[:header_size])
    struct.pack_into('<I', header, DTB_SIZE_OFFSET, len(dtb))

    body = bytes(header).ljust(align(header_size), b'\0')
    body += ramdisk.ljust(align(len(ramdisk)), b'\0')
    body += dtb.ljust(align(len(dtb)), b'\0')

    open(out, 'wb').write(body)
    print(f'dtb {old_dtb_size} -> {len(dtb)}, ramdisk {ramdisk_size}, '
          f'total {len(body)} -> {out}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
