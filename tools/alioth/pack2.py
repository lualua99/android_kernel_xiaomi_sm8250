#!/usr/bin/env python3
"""Patch the probe gate, pad the Image to 2MB and repack a boot image with a
replacement ramdisk.

usage: pack2.py <template_boot.img> <Image> <ramdisk.gz|none> <site> <out.img>
                 [grep] [opt]

grep is an optional comma separated keyword list for the on-screen log mode;
it is written into the fixed width alioth.grep field, so no rebuild is needed.

opt is an optional hexadecimal runtime option mask for the alioth.opt field
(four hex digits, default "0000"): bit0 ALIOTH_OPT_NO_KGSL, bit1
ALIOTH_OPT_NO_SPLASH, bit2 ALIOTH_OPT_KGSL_VERBOSE, bit3 ALIOTH_OPT_NO_TASKS.
The field is only searched for when opt is given, so a six argument call keeps
working against Images that predate it.

Everything is patched inside the uncompressed Image before the 0x180000
pre-pad, so one CI build answers several questions.
"""
import re
import struct
import sys

PAGE = 4096
PAD = 0x180000
TOKEN = b"alioth.probe="
GREP = b"alioth.grep="
GREP_LEN = 48
OPT = b"alioth.opt="
OPT_LEN = 4


def align(x, p=PAGE):
    return (x + p - 1) // p * p


def find_all(buf, token):
    """Offsets of every (possibly overlapping) exact token hit.

    Same set of hits as the naive per-offset scan, without walking the whole
    buffer in Python: the Image is ~40MB and this runs once per boot round.
    """
    hits = []
    pos = buf.find(token)
    while pos >= 0:
        hits.append(pos)
        pos = buf.find(token, pos + 1)
    return hits


def parse_opt(text):
    """Normalise the 7th argument to four lowercase hex digits."""
    s = text.strip()
    if s[:2].lower() == '0x':
        s = s[2:]
    if len(s) > OPT_LEN:
        return None, f"opt '{text}' is longer than {OPT_LEN} hex digits"
    if not s:
        s = '0'
    try:
        value = int(s, 16)
    except ValueError:
        return None, f"opt '{text}' is not hexadecimal"
    return b'%04x' % value, None


def main():
    argv = sys.argv[1:]
    if argv and argv[0] in ('-h', '--help'):
        print(__doc__.strip())
        return 0
    if len(argv) < 5:
        print(__doc__.strip())
        return 1
    tpl, src, rdisk, site, out = argv[:5]
    grep = argv[5] if len(argv) > 5 else ''
    opt_arg = argv[6] if len(argv) > 6 else None
    # A hand written call that forgets the empty grep placeholder passes the
    # opt mask as grep: it lands in alioth.grep and the opt field silently
    # stays 0000.  Warn instead of guessing which field was meant.
    if opt_arg is None and re.fullmatch(r'[0-9a-fA-F]{1,4}', grep):
        print(f"warning: 6th argument '{grep}' looks like an opt mask, not a "
              f"grep list; for an opt mask pass an empty grep first: "
              f"... {site} {out} '' {grep}", file=sys.stderr)
    if len(argv) > 7:
        print(__doc__.strip())
        return 1
    site = int(site, 0)
    img = bytearray(open(src, 'rb').read())
    if img[56:60] != b'ARMd':
        print("not an arm64 Image")
        return 1

    hits = find_all(img, TOKEN)
    if len(hits) != 1:
        print(f"expected exactly one gate token, found {len(hits)}")
        return 1
    pos = hits[0] + len(TOKEN)
    old = bytes(img[pos:pos + 2]).decode(errors='replace')
    img[pos:pos + 2] = b'%02d' % site

    if len(grep.encode()) > GREP_LEN:
        print(f"grep pattern is longer than {GREP_LEN} bytes")
        return 1
    hits = find_all(img, GREP)
    if len(hits) != 1:
        print(f"expected exactly one grep field, found {len(hits)}")
        return 1
    gpos = hits[0] + len(GREP)
    old_grep = bytes(img[gpos:gpos + GREP_LEN]).decode(errors='replace').rstrip()
    img[gpos:gpos + GREP_LEN] = grep.encode().ljust(GREP_LEN, b' ')

    # Third fixed width field, only touched when the 7th argument is given.
    old_opt = new_opt = None
    if opt_arg is not None:
        new_opt, err = parse_opt(opt_arg)
        if err:
            print(err)
            return 1
        hits = find_all(img, OPT)
        if len(hits) != 1:
            print(f"expected exactly one opt field, found {len(hits)}")
            return 1
        opos = hits[0] + len(OPT)
        old_opt = bytes(img[opos:opos + OPT_LEN]).decode(errors='replace')
        img[opos:opos + OPT_LEN] = new_opt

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
    if opt_arg is None:
        # Six argument call: byte for byte the historical output.
        print(f"gate {old} -> {site}, grep '{old_grep}' -> '{grep}', "
              f"kernel {len(kernel)}, ramdisk {len(ramdisk)}, "
              f"total {len(body)} -> {out}")
    else:
        print(f"gate {old} -> {site}, grep '{old_grep}' -> '{grep}', "
              f"opt {old_opt} -> {new_opt.decode()}, "
              f"kernel {len(kernel)}, ramdisk {len(ramdisk)}, "
              f"total {len(body)} -> {out}")
        k_off = align(hsize)
        r_img_off = k_off + align(len(kernel))
        print(f"layout: hdr 0x0+0x{align(hsize):x} (raw 0x{len(h):x}), "
              f"pad 0x{PAD:x}, "
              f"kernel 0x{k_off:x}+0x{len(kernel):x}, "
              f"ramdisk 0x{r_img_off:x}+0x{len(ramdisk):x}, "
              f"total 0x{len(body):x} ({len(body) / 1048576:.1f} MiB)")
    return 0


if __name__ == '__main__':
    sys.exit(main())
