#!/usr/bin/env python3
"""Patch the alioth probe gate digit, pad the Image to a 2MB boundary and
repack it into an Android boot image using a stock boot image as template.

usage: pack.py <template_boot.img> <Image> <site> <out.img>

The Image is uncompressed, so the gate string lives in .rodata at a stable
offset; only the digit after it changes between runs.
"""
import struct
import sys

PAGE = 4096
PAD = 0x180000
TOKEN = b"alioth.probe="


def align(x, p=PAGE):
    return (x + p - 1) // p * p


def main():
    if len(sys.argv) != 5:
        print(__doc__.strip())
        return 1
    tpl, src, site, out = sys.argv[1:5]
    site = int(site, 0)
    if not 0 <= site <= 99:
        print("site must be 0..99")
        return 1

    img = bytearray(open(src, 'rb').read())
    if img[56:60] != b'ARMd':
        print("not an arm64 Image")
        return 1

    hits = [i for i in range(len(img)) if img.startswith(TOKEN, i)]
    if len(hits) != 1:
        print(f"expected exactly one '{TOKEN.decode()}' token, found {len(hits)}")
        return 1
    pos = hits[0] + len(TOKEN)
    old = bytes(img[pos:pos + 2]).decode(errors='replace')
    img[pos:pos + 2] = b'%02d' % site

    _, ksize, _ = struct.unpack_from('<QQQ', img, 8)
    hdr = bytearray(img[:64])
    struct.pack_into('<I', hdr, 0, 0xD503201F)                # nop
    struct.pack_into('<I', hdr, 4, 0x14000000 | (PAD >> 2))   # b +PAD
    struct.pack_into('<Q', hdr, 16, ksize + PAD)              # image_size
    kernel = bytes(hdr) + b'\0' * (PAD - 64) + bytes(img)

    t = open(tpl, 'rb').read()
    if t[:8] != b'ANDROID!':
        print("template is not an Android boot image")
        return 1
    _, rsize, _, hsize = struct.unpack_from('<IIII', t, 8)
    tpl_ksize = struct.unpack_from('<I', t, 8)[0]
    hv = struct.unpack_from('<I', t, 40)[0]
    if hv < 3:
        print(f"unsupported header version {hv}")
        return 1
    r_off = align(align(hsize) + tpl_ksize)
    ramdisk = t[r_off:r_off + rsize]

    hdr = bytearray(t[:hsize])
    struct.pack_into('<I', hdr, 8, len(kernel))
    body = bytes(hdr).ljust(align(hsize), b'\0')
    body += kernel.ljust(align(len(kernel)), b'\0')
    body += ramdisk

    open(out, 'wb').write(body)
    print(f"gate   : {old} -> {site} at image offset 0x{hits[0]:x}")
    print(f"kernel : {len(kernel)} (Image {len(img)} + pad 0x{PAD:x})")
    print(f"output : {out} {len(body)} bytes")
    return 0


if __name__ == '__main__':
    sys.exit(main())
