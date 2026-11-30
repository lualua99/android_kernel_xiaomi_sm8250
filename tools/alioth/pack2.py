#!/usr/bin/env python3
"""Patch the probe gate, pad the Image to 2MB and repack a boot image with a
replacement ramdisk.

usage: pack2.py <template_boot.img> <Image> <ramdisk.gz|none> <site> <out.img>
                 [grep]

grep is an optional comma separated keyword list for the on-screen log mode;
it is written into the fixed width alioth.grep field, so no rebuild is needed.
"""
import struct
import sys

PAGE = 4096
PAD = 0x180000
TOKEN = b"alioth.probe="
GREP = b"alioth.grep="
GREP_LEN = 48


def align(x, p=PAGE):
    return (x + p - 1) // p * p


def main():
    if len(sys.argv) < 6:
        print(__doc__.strip())
        return 1
    tpl, src, rdisk, site, out = sys.argv[1:6]
    grep = sys.argv[6] if len(sys.argv) > 6 else ''
    site = int(site, 0)
    img = bytearray(open(src, 'rb').read())
    if img[56:60] != b'ARMd':
        print("not an arm64 Image")
        return 1

    hits = [i for i in range(len(img)) if img.startswith(TOKEN, i)]
    if len(hits) != 1:
        print(f"expected exactly one gate token, found {len(hits)}")
        return 1
    pos = hits[0] + len(TOKEN)
    old = bytes(img[pos:pos + 2]).decode(errors='replace')
    img[pos:pos + 2] = b'%02d' % site

    if len(grep.encode()) > GREP_LEN:
        print(f"grep pattern is longer than {GREP_LEN} bytes")
        return 1
    hits = [i for i in range(len(img)) if img.startswith(GREP, i)]
    if len(hits) != 1:
        print(f"expected exactly one grep field, found {len(hits)}")
        return 1
    gpos = hits[0] + len(GREP)
    old_grep = bytes(img[gpos:gpos + GREP_LEN]).decode(errors='replace').rstrip()
    img[gpos:gpos + GREP_LEN] = grep.encode().ljust(GREP_LEN, b' ')

    _, ksize, _ = struct.unpack_from('<QQQ', img, 8)
    hdr = bytearray(img[:64])
    struct.pack_into('<I', hdr, 0, 0xD503201F)
    struct.pack_into('<I', hdr, 4, 0x14000000 | (PAD >> 2))
    struct.pack_into('<Q', hdr, 16, ksize + PAD)
    kernel = bytes(hdr) + b'\0' * (PAD - 64) + bytes(img)

    t = open(tpl, 'rb').read()
    _, rsize, _, hsize = struct.unpack_from('<IIII', t, 8)
    tpl_ksize = struct.unpack_from('<I', t, 8)[0]
    r_off = align(align(hsize) + tpl_ksize)
    if rdisk != 'none':
        ramdisk = open(rdisk, 'rb').read()
    else:
        ramdisk = t[r_off:r_off + rsize]

    h = bytearray(t[:hsize])
    struct.pack_into('<I', h, 8, len(kernel))
    struct.pack_into('<I', h, 12, len(ramdisk))
    body = bytes(h).ljust(align(hsize), b'\0')
    body += kernel.ljust(align(len(kernel)), b'\0')
    body += ramdisk.ljust(align(len(ramdisk)), b'\0')

    open(out, 'wb').write(body)
    print(f"gate {old} -> {site}, grep '{old_grep}' -> '{grep}', "
          f"kernel {len(kernel)}, ramdisk {len(ramdisk)}, "
          f"total {len(body)} -> {out}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
