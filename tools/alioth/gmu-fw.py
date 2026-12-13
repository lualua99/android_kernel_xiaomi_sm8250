#!/usr/bin/env python3
"""Parse an a6xx/a650 GMU firmware image and disassemble its ITCM entry.

The GMU firmware is not an ELF: it is a flat list of blocks

    struct gmu_block_header { u32 addr; u32 size; }

where addr is the GMU address of the destination (ITCM 0x0, DTCM 0x10000000,
or a DDR offset inside the GMU's VMA space) and the payload follows the
header.  The vendor driver walks exactly that layout in load_gmu_fw().

Usage:
    gmu-fw.py <a650_gmu.bin> [--dump-block N] [--disasm WORDS] [--map]

--map        one line per block (address, size, which memory it lands in)
--dump-block N   hexdump block N
--disasm WORDS   disassemble the first WORDS halfwords of the ITCM block as
                 thumbv7m (needs llvm-mc on PATH; use the CI clang 16 dir)

The CM3 boots from ITCM at address 0 on a TCM boot (CM3_BOOT_CONFIG = 2), so
the first two words are the initial SP and the reset vector, and the
instructions after that are the first thing the core ever executes.  That is
what tells us which register or memory the firmware absolutely requires
before it will write CM3_FW_INIT_RESULT.
"""
import struct
import subprocess
import sys

GMU_ITCM = 0x0
GMU_DTCM = 0x10000000


def which_mem(addr):
    if addr < 0x80000:            # 512 KiB of ITCM address space
        return "ITCM"
    if GMU_DTCM <= addr < GMU_DTCM + 0x80000:
        return "DTCM"
    return "DDR/GMU-VMA"


def blocks(data):
    out = []
    off = 0
    while off + 8 <= len(data):
        addr, size = struct.unpack_from("<II", data, off)
        off += 8
        if size == 0:
            continue
        if off + size > len(data):
            print(f"  ! block at 0x{addr:08x} claims {size} bytes, "
                  f"only {len(data) - off} left -- truncating", file=sys.stderr)
            size = len(data) - off
        out.append((addr, data[off:off + size]))
        off += size
    return out


def disasm(code, count):
    """Disassemble `count` halfwords of thumb code with llvm-mc."""
    words = code[:count * 2]
    hexbytes = " ".join(f"0x{b:02x}" for b in words)
    try:
        res = subprocess.run(
            ["llvm-mc", "--disassemble", "--triple=thumbv7m"],
            input=hexbytes, capture_output=True, text=True, check=True)
    except FileNotFoundError:
        print("llvm-mc not found; add the CI clang 16 bin dir to PATH")
        return
    except subprocess.CalledProcessError as exc:
        print("llvm-mc failed:", exc.stderr)
        return
    for line in res.stdout.splitlines():
        print("   ", line.strip())


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    data = open(path, "rb").read()
    blks = blocks(data)
    print(f"{path}: {len(data)} bytes, {len(blks)} blocks")
    for i, (addr, payload) in enumerate(blks):
        print(f"  [{i}] 0x{addr:08x}  {len(payload):7d} bytes  {which_mem(addr)}")

    want_dump = None
    want_dis = 0
    args = sys.argv[2:]
    i = 0
    while i < len(args):
        if args[i] == "--dump-block":
            want_dump = int(args[i + 1], 0)
            i += 2
        elif args[i] == "--disasm":
            want_dis = int(args[i + 1], 0)
            i += 2
        else:
            i += 1

    if want_dump is not None:
        addr, payload = blks[want_dump]
        print(f"\nblock {want_dump} @ 0x{addr:08x}:")
        for off in range(0, min(len(payload), 256), 16):
            chunk = payload[off:off + 16]
            print(f"  {off:04x}  {chunk.hex(' ')}")

    itcm = [p for a, p in blks if a < 0x80000]
    if itcm and want_dis:
        code = itcm[0]
        sp, entry = struct.unpack_from("<II", code, 0)
        print(f"\nITCM entry: SP=0x{sp:08x} reset_vector=0x{entry:08x} "
              f"(thumb, entry address 0x{entry & ~1:x})")
        ent_off = entry & ~1
        if ent_off + want_dis * 2 > len(code):
            print(f"  entry 0x{ent_off:x} is outside the ITCM block")
            ent_off = 8
        print(f"  first {want_dis} halfwords at 0x{ent_off:x}:")
        disasm(code[ent_off:ent_off + want_dis * 2 + 32], want_dis)
    return 0


if __name__ == "__main__":
    sys.exit(main())
