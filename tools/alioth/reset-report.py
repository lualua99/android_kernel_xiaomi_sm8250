#!/usr/bin/env python3
"""Read one dump through the reboot-investigation decision tree.

usage: reset-report.py <dump.bin> [--lines N]

verdict.py answers "did this round pass?"; this answers "why did the machine
stop, and what does the instrumented boot say about it?"  It is the script form
of notes/reboot-investigation.md 3.7, so a round can be read with one command
instead of seven greps.

It only reads what the kernel printed, so on an old dump (before the
instrumentation existed) every section simply reports "missing" -- that is
information too: it says which build produced the dump.

Layout of a complete dump (4 KiB blocks, 5200 blocks = 20.3125 MiB):

  [0, 512)      live kmsg snapshot            2 MiB
  [512, 5120)   9 late kmsg slots, 2 MiB each 18 MiB
  [5120, 5184)  64 write-ladder records       256 KiB (64 x 4 KiB records)
  [5184, 5192)  8 text-tail slots             32 KiB
  [5192, 5200)  8 hang-sample slots           32 KiB

A dump shorter than 5200 blocks is explicitly reported as TRUNCATED; the
regions that are present are still parsed.  Use `dd count=5200` to pull the
whole layout (the old `count=5136` / `count=5192` instructions stopped before
the tail and hang areas).

Sections, in the order the notes say to read them:

   layout        region presence + per-snapshot CRC seal
   0b            pmic sdam -- the only black box that survives the reset
   0c            text tail -- the last 8 KiB of printk, four times a second
   1             bb boot=N -- does DDR survive the reset?
   2             previous power-off (pureason / PMIC POFF_REASON1)
   3             APSS watchdog (needs alioth.opt=0080)
   3b            TZ diagnostic area
   3c            hang samples (v2 CRC-checked, v1 legacy best-effort)
   4             bbl -- which step of the previous dump died
   4b            write ladder (v2 CRC-checked; v1 never drives the verdict)
   5             hang cpu=N -- per-CPU lines from a valid hang record
   6             mark -- which SMC was in flight
   7             pstore -- last printk without any thread
   version / tail / summary
"""

import re
import struct
import sys
import zlib

# Text-tail lines are console-formatted and have no "<level>" prefix.
TS = re.compile(r"^(?:<[0-9]>)?\[\s*([0-9]+\.[0-9]{6})\]")

# enum alioth_bbl_tag, drivers/soc/qcom/alioth_bootlog.c
BBL_TAGS = {
    1: "round-header",
    2: "collect-done",
    3: "WRITE-IN",
    4: "write-out",
    5: "late-header",
    6: "late-collect",
    7: "late-WRITE-IN",
    8: "late-write-out",
    9: "bb-store",
    10: "bb-tick",
    16: "TA-ENTER",    # qseecom: arg = (img_len << 32) | fnv1a(name)
    17: "TA-EXIT",     # qseecom: arg = return code
    20: "HB-IN",       # reached the beat; arg = (jiffies << 8) | tick mask
    21: "HB-OUT",      # whole beat completed (print/SDAM/tail/TZ); arg = beat
    22: "NO-PAYLOAD",  # opt NO_PAYLOAD: snapshot write skipped; arg = its length
    23: "PAYLOAD-FAIL",  # gave up at block (arg >> 32), errno (low 32 bits)
    24: "PS_HOLD (legacy)",  # old builds only; no longer emitted by msm-poweroff
    25: "HB-PRINTK",   # pr_info() returned; arg = beat
    26: "HB-SDAM",     # SDAM resolve/report done; arg = beat
    27: "HB-TAIL",     # text-tail flush submitted; arg = beat
    28: "HB-TZ",       # TZ log capture done; arg = beat
}

# enum alioth_mark_tag, include/linux/alioth_probe.h
MARK_TAGS = {1: "SMC_ENTER", 2: "SMC_EXIT", 3: "TA_ENTER", 4: "TA_EXIT"}

# qpnp_poff_reason[], vendor drivers/input/misc/qpnp-power-on.c
POFF = {
    0: "SOFT (software)", 1: "PS_HOLD (MSM controlled shutdown)",
    2: "PMIC_WD (PMIC watchdog)", 3: "GP1 (keypad reset 1)",
    4: "GP2 (keypad reset 2)", 5: "KPDPWR_AND_RESIN", 6: "RESIN_N",
    7: "KPDPWR_N (long press)", 8: "N/A", 9: "N/A", 10: "N/A",
    11: "CHARGER", 12: "TFT (thermal)", 13: "UVLO (undervoltage)",
    14: "OTST3 (overtemp)", 15: "STAGE3",
}

# Vendor qpnp-power-on.c:251-311: PON_REASON1 bits, and the gen2 FAULT
# table (POFF_REASON index 16 + FAULT_REASON1 bit, 24 + FAULT_REASON2 bit).
PON_REASON = {0: "Hard Reset", 1: "SMPL", 2: "RTC", 3: "DC", 4: "USB",
              5: "PON1", 6: "CBL", 7: "KPD"}
POFF_EXT = {
    16: "GP_FAULT0", 17: "GP_FAULT1", 18: "GP_FAULT2", 19: "GP_FAULT3",
    20: "MBG_FAULT", 21: "OVLO", 22: "UVLO", 23: "AVDD_RB",
    24: "N/A", 25: "N/A", 26: "N/A", 27: "FAULT_FAULT_N",
    28: "FAULT_PBS_WATCHDOG_TO", 29: "FAULT_PBS_NACK",
    30: "FAULT_RESTART_PON", 31: "OTST3",
}


def bits_text(val, base, table):
    """Decode a latch bitmap by bit position, not by raw value."""
    names = []
    for b in range(8):
        if val & (1 << b):
            names.append(table.get(base + b, "bit%d" % b))
    return "|".join(names) if names else "none"

# RESTART_EVENT_*, vendor arch/arm64/include/asm/bootinfo.h
RESTART = {0x10000: "WDOG", 0x20000: "KPANIC", 0x40000: "NORMAL", 0x80000: "OTHER"}
POWERUP = {0: "HWRST", 1: "SMPL", 2: "RTC", 3: "DC_CHG", 4: "USB_CHG",
           5: "PON1", 6: "CABLE", 7: "KPD", 8: "WARMRST", 9: "LPK"}

# enum system_states, include/linux/kernel.h
SHUTDOWN_STATE = {0: "BOOTING", 1: "SCHEDULING", 2: "FREEING_INITMEM",
                  3: "RUNNING", 4: "HALT", 5: "POWER_OFF", 6: "RESTART",
                  7: "SUSPEND"}

# alioth_sdam_put_panic() kind byte: the message printed just before
# nmi_panic() -> panic(), which the caller address alone cannot distinguish.
PANIC_KIND = {0: "unknown", 1: "SError Interrupt",
              2: "kernel stack overflow", 3: "Hard LOCKUP"}

# ---------------------------------------------------------------------------
# Layout constants.  Derived from the kernel's ALIOTH_* definitions; keep the
# numbers here in sync with drivers/soc/qcom/alioth_bootlog.c.
# ---------------------------------------------------------------------------
BLOCK = 4096
LIVE_BYTES = 2 * 1024 * 1024
LATE_SLOTS = 9
LATE_STRIDE = 2 * 1024 * 1024
DUMP_WINDOW = LIVE_BYTES + LATE_SLOTS * LATE_STRIDE       # 20 MiB / 5120 blocks
LADDER_OFF = DUMP_WINDOW
LADDER_SLOTS = 64
LADDER_BYTES = LADDER_SLOTS * BLOCK                       # 256 KiB / 64 blocks
TAIL_OFF = LADDER_OFF + LADDER_BYTES
TAIL_SLOTS = 8
TAIL_BYTES = TAIL_SLOTS * BLOCK                           # 32 KiB / 8 blocks
HANG_OFF = TAIL_OFF + TAIL_BYTES
HANG_SLOTS = 8
HANG_BYTES = HANG_SLOTS * BLOCK                           # 32 KiB / 8 blocks
DATA_BYTES = DUMP_WINDOW + LADDER_BYTES                   # 5184 blocks (20.25 MiB)
LAYOUT_BYTES = DUMP_WINDOW + LADDER_BYTES + TAIL_BYTES + HANG_BYTES  # 5200 blocks
SNAP_SEAL_BYTES = 64

# Ladder v2 ("ALD2") and the legacy v1 ("DADL") magic.
V2_MAGIC = 0x32444C41
V1_MAGIC = 0x4C444144
# struct alioth_ladder_rec on arm64: magic(4) ver(2) hdr_len(2) gen(4)
# seq(4) tag(4) <4-byte alignment hole> t_ms(8) arg(8) inflight(4) crc(4)
# hdr_len = offsetof(pad) = 48; CRC covers bytes [0, 44); crc sits at 44.
V2_HDR_LEN = 48
V2_CRC_END = 44
V2_PACKED_HDR_LEN = 44  # first-draft packed layout, never shipped

SNAP_RE = re.compile(
    rb"==== snap len=(\d{10}) crc=([0-9a-f]{8}) "
    rb"(?:gen=([0-9a-f]{8}) )?====\n")
TAIL_HDR_RE = re.compile(rb"^==== tail t=(\d+)ms ([^\n]*?) ====\r?\n")
HANG_V2_RE = re.compile(
    rb"^==== hang v2 t=(\d+)ms seq=(\d+) (?:boot=([0-9a-f]{8}) )?"
    rb"miss=0x([0-9a-f]+) cpus=(\d+) len=(\d+) crc=([0-9a-f]{8}) ====\r?\n")
HANG_V1_RE = re.compile(
    rb"^==== hang t=(\d+)ms seq=(\d+) miss=0x([0-9a-f]+) cpus=(\d+) ====\r?\n")


def _u16(blob, off):
    return int.from_bytes(blob[off:off + 2], "little")


def _u32(blob, off):
    return int.from_bytes(blob[off:off + 4], "little")


def _u64(blob, off):
    return int.from_bytes(blob[off:off + 8], "little")


# ---------------------------------------------------------------------------
# Pure parsers.  All take raw bytes and return plain data, so the host tests
# can exercise them without a dump file or command-line arguments.
# ---------------------------------------------------------------------------

def region_map(data_len):
    """State of every region in a dump of data_len bytes."""
    def span(off, size):
        if data_len >= off + size:
            return "present"
        if data_len > off:
            return "partial"
        return "missing"

    late = [span(LIVE_BYTES + (i - 1) * LATE_STRIDE, LATE_STRIDE)
            for i in range(1, LATE_SLOTS + 1)]
    return {
        "data_len": data_len,
        "blocks": data_len // BLOCK,
        "live": span(0, LIVE_BYTES),
        "late": late,
        "ladder": span(LADDER_OFF, LADDER_BYTES),
        "tail": span(TAIL_OFF, TAIL_BYTES),
        "hang": span(HANG_OFF, HANG_BYTES),
        "truncated": data_len < LAYOUT_BYTES,
    }


def parse_snap_seal(blob):
    """Validate the ==== snap len=... crc=... ==== trailer of one slot.

    The trailer is appended right after the collected text, so a well-formed
    seal has len == trailer offset and crc == zlib.crc32(blob[:len]).
    A slot without a trailer is reported as legacy (pre-seal build).

    A slot can hold several trailers from successive writes.  A longer older
    snapshot leaves its trailer behind when a shorter new snapshot overwrites
    the beginning of the slot: that old trailer is still self-consistent in
    length but its CRC no longer covers the new bytes.  Therefore every
    candidate must pass BOTH checks before it may be selected.
    """
    matches = list(SNAP_RE.finditer(blob))
    if not matches:
        return dict(present=False, ok=False, declared_len=None, crc=None,
                    computed=None, reason="legacy/no seal")

    def check(m):
        declared = int(m.group(1))
        crc = int(m.group(2), 16)
        gen = int(m.group(3), 16) if m.group(3) else None
        computed = zlib.crc32(blob[:declared])
        if gen is not None:
            computed = zlib.crc32(struct.pack("<I", gen), computed)
        reasons = []
        if declared != m.start():
            reasons.append("len=%d != trailer offset %d" %
                           (declared, m.start()))
        if computed != crc:
            reasons.append("crc=%08x != computed %08x" % (crc, computed))
        return dict(present=True, ok=not reasons, declared_len=declared,
                    crc=crc, computed=computed,
                    boot_gen=gen, reason="; ".join(reasons) or "ok",
                    offset=m.start())

    checked = [check(m) for m in matches]
    valid = [c for c in checked if c["ok"]]
    if valid:
        # Only fully valid trailers may represent the snapshot.  Among them
        # the largest offset covers the newest complete write.
        chosen = max(valid, key=lambda c: c["offset"])
    else:
        # Still report the newest broken candidate so MISMATCH is visible.
        chosen = max(checked, key=lambda c: c["offset"])
    chosen.pop("offset")
    return chosen


def parse_ladder_blob(blob):
    """Parse the 64 ladder slots.

    v2 ("ALD2", ver=2) records are fully CRC-checked over the 40-byte header
    (bytes 0..39, including boot generation).  Only CRC-correct current-layout
    v2 records are valid evidence.  v1
    ("DADL") records are returned as legacy best-effort and must never drive
    the storage verdict.  Records are de-duplicated by seq (valid beats torn,
    then the higher slot wins) and sorted by seq.
    """
    out = []
    for i in range(LADDER_SLOTS):
        rec = blob[i * BLOCK:(i + 1) * BLOCK]
        if len(rec) < V2_HDR_LEN:
            continue
        magic = _u32(rec, 0)
        if magic == V2_MAGIC:
            ver, hdr = _u16(rec, 4), _u16(rec, 6)
            if hdr == V2_HDR_LEN:
                # Current on-disk layout (C struct with the arm64 alignment
                # hole after `tag`): generation lives at offset 8, inside CRC.
                gen = _u32(rec, 8)
                seq, tag = _u32(rec, 12), _u32(rec, 16)
                t_ms, arg = _u64(rec, 24), _u64(rec, 32)
                infl, crc = _u32(rec, 40), _u32(rec, 44)
                crc_end = V2_CRC_END
                legacy = False
            elif hdr == V2_PACKED_HDR_LEN:
                # Packed layout assumed by the first draft; never shipped in
                # an image, so it is displayable only.
                gen = _u32(rec, 8)
                seq, tag = _u32(rec, 12), _u32(rec, 16)
                t_ms, arg = _u64(rec, 20), _u64(rec, 28)
                infl, crc = _u32(rec, 36), _u32(rec, 40)
                crc_end = 40
                legacy = True
            elif hdr == 40:
                # Old v2 layout (generation at 40, CRC over 0..35): keep it
                # displayable but never let it drive a storage verdict.
                gen = None
                seq, tag = _u32(rec, 8), _u32(rec, 12)
                t_ms, arg = _u64(rec, 16), _u64(rec, 24)
                infl, crc = _u32(rec, 32), _u32(rec, 36)
                crc_end = 36
                legacy = True
            else:
                continue
            ok = (ver == 2 and zlib.crc32(rec[:crc_end]) == crc)
            out.append(dict(slot=i, ver=ver, hdr=hdr, seq=seq, tag=tag,
                            t_ms=t_ms, arg=arg, inflight=infl, crc=crc,
                            boot_gen=gen, valid=ok and not legacy,
                            torn=not ok, legacy=legacy))
        elif magic == V1_MAGIC and len(rec) >= 40:
            seq, tag, chk = _u32(rec, 4), _u32(rec, 8), _u32(rec, 12)
            t_ms, arg = _u64(rec, 16), _u64(rec, 24)
            infl = _u32(rec, 32)
            want = (~((seq ^ tag ^ (arg & 0xFFFFFFFF) ^
                       ((arg >> 32) & 0xFFFFFFFF)) & 0xFFFFFFFF)) & 0xFFFFFFFF
            out.append(dict(slot=i, ver=1, hdr=40, seq=seq, tag=tag,
                            t_ms=t_ms, arg=arg, inflight=infl, crc=chk,
                            boot_gen=None,
                            valid=False, torn=(chk != want), legacy=True))

    by_seq = {}
    for r in out:
        prev = by_seq.get(r["seq"])
        if prev is None or (r["valid"], r["slot"]) > (prev["valid"], prev["slot"]):
            by_seq[r["seq"]] = r
    return sorted(by_seq.values(), key=lambda r: (r["seq"], r["slot"]))


def storage_verdict(records):
    """Storage judgement from CRC-correct v2 ladder records only.

    Need >= 3 valid points spanning >= 1000 ms.  STALLED requires a
    monotonic non-decreasing `inflight`, at least two separate increases,
    and a net growth >= 2.  A single late spike or a series that falls back
    to zero is only UNKNOWN (outstanding seen, stall unproven).  No growth
    is NO STALL SEEN (never "normal").  Too few points is UNKNOWN.

    Ordering is by `t_ms`, not by `seq`: several producers allocate seq
    concurrently, so seq order is not event order.  Records sharing a
    timestamp are collapsed (lowest seq wins) instead of inventing an order.
    """
    valid = sorted([r for r in records if r["valid"] and not r["legacy"]],
                   key=lambda r: r["seq"])
    by_t = {}
    for r in valid:
        by_t.setdefault(r["t_ms"], []).append(r)
    if len(by_t) < 3:
        return ("UNKNOWN",
                "only %d distinct timestamps among %d CRC-valid v2 records "
                "(need >= 3)" % (len(by_t), len(valid)))
    ordered = [sorted(v, key=lambda r: r["seq"])[0]
               for _, v in sorted(by_t.items())]
    span = ordered[-1]["t_ms"] - ordered[0]["t_ms"]
    if span < 1000:
        return ("UNKNOWN",
                "time span %d ms < 1000 ms across %d points" %
                (span, len(ordered)))
    infl = [r["inflight"] for r in ordered]
    # A spike in the last sample can be requests that were just submitted.
    # Require growth across at least two intervals before claiming STALLED.
    diff = infl[-1] - infl[0]
    increases = sum(1 for a, b in zip(infl, infl[1:]) if b > a)
    detail = ("inflight %d->%d (max %d) over %d points / %d ms" %
              (infl[0], infl[-1], max(infl), len(ordered), span))
    nondecreasing = all(a <= b for a, b in zip(infl, infl[1:]))
    if diff >= 2 and increases >= 2 and nondecreasing:
        return ("STALLED", detail)
    if not nondecreasing and (diff > 0 or increases):
        return ("UNKNOWN", detail + "; trend is not monotonic")
    if diff > 0 or increases:
        return ("UNKNOWN",
                detail + "; outstanding observed but growth not sustained")
    return ("NO STALL SEEN", detail + "; no growth evidence")


def current_session(records, expected_gen=None):
    """Split records into (current generation, stale generations).

    Ladder/hang seq numbers restart on every boot.  A partition can therefore
    hold CRC-correct records from an older boot.  The kernel generation is a
    32-bit hash, NOT monotonic, so max(gen) is wrong when an old value is
    numerically larger.  The only reliable source is the generation in this
    boot's live snapshot seal; without it we refuse to guess and return no
    current records (the caller reports UNKNOWN).  A 32-bit generation can
    collide across boots; if that happens the records are indistinguishable
    by generation alone, which is an accepted residual of this format.
    """
    if expected_gen is None:
        return [], list(records)
    current = [r for r in records
               if not r["legacy"] and r["boot_gen"] == expected_gen]
    stale = [r for r in records if r not in current]
    return current, stale


def parse_hang_blob(blob):
    """Parse the 8 hang slots.

    v2 records carry a body length and CRC; a bad/torn CRC suppresses the body.
    v1 records are legacy best-effort (no CRC).  Duplicate seq values keep the
    newest, so a stale slot is never printed.
    """
    out = []
    for i in range(HANG_SLOTS):
        rec = blob[i * BLOCK:(i + 1) * BLOCK]
        if not rec or rec[:1] == b"\x00":
            continue
        m = HANG_V2_RE.match(rec)
        if m:
            t_ms, seq = int(m.group(1)), int(m.group(2))
            gen = int(m.group(3), 16) if m.group(3) else None
            miss, cpus = int(m.group(4), 16), int(m.group(5))
            declared, crc = int(m.group(6)), int(m.group(7), 16)
            body = rec[m.end():m.end() + declared]
            if gen is not None:
                crc_input = struct.pack("<IIQIII", gen, seq, t_ms, miss,
                                        cpus, declared) + body
            else:
                crc_input = body
            ok = (len(body) == declared and
                  zlib.crc32(crc_input) == crc)
            out.append(dict(slot=i, ver=2, t_ms=t_ms, seq=seq, miss=miss,
                            cpus=cpus, declared=declared, crc=crc,
                            boot_gen=gen, valid=ok,
                            torn=not ok, legacy=False,
                            body=body if ok else b""))
            continue
        m = HANG_V1_RE.match(rec)
        if m:
            t_ms, seq = int(m.group(1)), int(m.group(2))
            miss, cpus = int(m.group(3), 16), int(m.group(4))
            body = rec[m.end():].split(b"\x00", 1)[0]
            out.append(dict(slot=i, ver=1, t_ms=t_ms, seq=seq, miss=miss,
                            cpus=cpus, declared=None, crc=None,
                            boot_gen=None, valid=False,
                            torn=False, legacy=True, body=body))
    by_seq = {}
    for r in out:
        prev = by_seq.get(r["seq"])
        rank = (r["ver"], r["valid"], r["slot"])
        if prev is None or rank > (prev["ver"], prev["valid"], prev["slot"]):
            by_seq[r["seq"]] = r
    return sorted(by_seq.values(), key=lambda r: (r["seq"], r["slot"]))


def parse_tail_blob(blob):
    """Newest valid ==== tail t=... ==== slot; body stops at the first NUL."""
    best = None
    for i in range(TAIL_SLOTS):
        rec = blob[i * BLOCK:(i + 1) * BLOCK]
        if not rec or rec[:1] == b"\x00":
            continue
        m = TAIL_HDR_RE.match(rec)
        if not m:
            continue
        t_ms = int(m.group(1))
        why = m.group(2).decode("utf-8", "replace").strip()
        if best is None or t_ms > best["t_ms"]:
            body = rec[m.end():].split(b"\x00", 1)[0].decode("utf-8", "replace")
            best = dict(slot=i, t_ms=t_ms, why=why, body=body)
    return best


# ---------------------------------------------------------------------------
# Text helpers (unchanged behaviour).
# ---------------------------------------------------------------------------

def lines_of(path, limit=None):
    with open(path, "rb") as f:
        blob = f.read() if limit is None else f.read(limit)
    text = blob.decode("utf-8", errors="replace")
    return [ln for ln in text.split("\n") if ln.strip()]


def dedupe(lines):
    seen, out = set(), []
    for ln in lines:
        if ln in seen:
            continue
        seen.add(ln)
        out.append(ln)
    return out


def grep(lines, pattern, limit=40):
    rx = re.compile(pattern)
    hits = [ln for ln in lines if rx.search(ln)]
    return hits[:limit]


def last_ts(lines):
    best = 0.0
    for ln in lines:
        m = TS.match(ln)
        if m:
            best = max(best, float(m.group(1)))
    return best


def decode_pureason(hexval):
    try:
        v = int(hexval, 16)
    except ValueError:
        return None, []
    restart = RESTART.get(v & 0xFFFF0000, "?")
    bits = [name for bit, name in POWERUP.items() if v & (1 << bit)]
    return restart, bits


def section(title):
    print("\n== %s ==" % title)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    nlines = 8
    if "--lines" in sys.argv:
        nlines = int(sys.argv[sys.argv.index("--lines") + 1])

    with open(path, "rb") as f:
        blob = f.read()
    data_len = len(blob)
    raw = [ln for ln in blob.decode("utf-8", "replace").split("\n") if ln.strip()]
    lines = dedupe(raw)
    print("file %s: %d bytes (%d blocks), %d non-empty lines, %d after dedupe" %
          (path, data_len, data_len // BLOCK, len(raw), len(lines)))
    print("last kernel timestamp: %.6fs" % last_ts(raw))

    verdicts = []
    rmap = region_map(data_len)
    live_gen = None
    current_text = ""

    section("layout -- region presence and snapshot seals")
    print("  full layout: %d blocks (%g MiB); data window: %d blocks (%g MiB)" %
          (LAYOUT_BYTES // BLOCK, LAYOUT_BYTES / (1024 * 1024),
           DATA_BYTES // BLOCK, DATA_BYTES / (1024 * 1024)))
    if rmap["truncated"]:
        print("  TRUNCATED dump: %d bytes, need %d bytes (dd if=... of=... "
              "count=%d bs=4096)" % (data_len, LAYOUT_BYTES,
                                    LAYOUT_BYTES // BLOCK))
    else:
        print("  complete layout: all regions pulled")
    print("  live   : %s" % rmap["live"])
    print("  late   : %s" % ", ".join(rmap["late"]))
    print("  ladder : %s" % rmap["ladder"])
    print("  tail   : %s" % rmap["tail"])
    print("  hang   : %s" % rmap["hang"])
    if rmap["live"] == "present":
        seal = parse_snap_seal(blob[:LIVE_BYTES])
        # A legacy seal without gen= is valid for its own text, but it cannot
        # identify the current boot: do not use it for PS_HOLD evidence.
        if seal["ok"] and seal.get("boot_gen") is not None:
            live_gen = seal.get("boot_gen")
            current_text = blob[:LIVE_BYTES].split(b"\x00", 1)[0].decode(
                "utf-8", "replace")
        else:
            # A broken seal must not supply either the generation used to
            # filter records or the text used for PS_HOLD evidence.
            live_gen, current_text = None, ""
        print("  live seal   : %s" % seal_text(seal))
        print("  live boot_gen: %s" %
              ("%08x" % live_gen if live_gen is not None else
               ("present %08x but seal invalid" % seal.get("boot_gen")
                if seal.get("boot_gen") is not None else "absent")))
        if live_gen is None:
            if not seal["present"]:
                reason = ("no seal in live slot; stale records cannot "
                          "be excluded")
            elif seal["ok"]:
                reason = ("live seal is valid but has no generation; "
                          "stale records cannot be excluded")
            else:
                reason = ("live seal invalid (length/CRC mismatch); "
                          "stale records cannot be excluded")
            verdicts.append(("boot generation", "UNKNOWN",
                             reason))
        else:
            verdicts.append(("boot generation", "OK",
                             "generation %08x from live snapshot" % live_gen))
    for i in range(1, LATE_SLOTS + 1):
        off = LIVE_BYTES + (i - 1) * LATE_STRIDE
        if data_len <= off:
            break
        seal = parse_snap_seal(blob[off:off + LATE_STRIDE])
        print("  late[%d] seal: %s" % (i, seal_text(seal)))
        # Only snapshots from this boot's generation may supply printk
        # evidence; an older late slot can still contain a PS_HOLD line.
        if (seal["ok"] and live_gen is not None and
                seal.get("boot_gen") == live_gen):
            current_text += "\n" + blob[off:off + LATE_STRIDE].split(
                b"\x00", 1)[0].decode("utf-8", "replace")

    # The live seal is the authority for "this boot", but it is invalid in a
    # large share of real dumps: the live text is still being appended to when
    # the seal is written, so its length/CRC do not match (observed 12-26:
    # live seal MISMATCH on every A6C02580 round while the hang records were
    # CRC-clean).  That used to fail every ladder/hang record closed even
    # though the records are CRC-checked and name their generation in the
    # header.  Every 6.1 probe build prints its own "alioth: boot_gen=%08x"
    # in init, and the live slot text is written by this boot, so a single
    # unambiguous value there can pin record attribution.  It is used for
    # filtering only: the printk text evidence (PS_HOLD) still requires a
    # valid live seal (current_text stays empty), and a conflicting or absent
    # value keeps the old fail-closed behaviour.
    gen_note = ""
    if live_gen is None:
        live_txt = blob[:LIVE_BYTES].decode("utf-8", "replace")
        cand = set(int(m, 16) for m in
                   re.findall(r"alioth: boot_gen=([0-9a-f]{8})", live_txt))
        if len(cand) == 1:
            live_gen = cand.pop()
            gen_note = " (recovered from boot_gen printk)"
            print("  record generation: %08x from the boot_gen printk in the "
                  "live slot; live text attribution stays fail-closed" %
                  live_gen)
        elif cand:
            print("  record generation: ambiguous (%s); ladder/hang stay "
                  "fail-closed" %
                  ", ".join("%08x" % x for x in sorted(cand)))
        else:
            print("  record generation: unknown (no usable live seal and no "
                  "boot_gen printk); ladder/hang stay fail-closed")

    section("0b sdam -- the only black box that survives the reset")
    # v1 (current) records: "sdam v1 seq=... t=...ms ... (slot A/B)".
    # The old "pmic sdam last beat=..." format is still accepted so dumps
    # from earlier builds remain readable.
    hits = grep(lines, r"alioth: (?:pmic sdam|sdam v1|sdam hang|sdam merged|sdiag|slive|sdown|spanic|hits) (.*)")
    if not hits:
        print("  missing: this dump predates 720c0d22f (SDAM black box)")
    else:
        for h in hits[-8:]:
            m = re.search(r"alioth: (?:pmic sdam|sdam v1|sdam hang|sdam merged|sdiag|slive|sdown|spanic|hits) (.*)", h)
            rest = m.group(1)
            print("  " + rest)
            if rest.startswith("hits "):
                hm = re.search(r"mask=(\S+) last=(\d+)(?: t=(\d+)ms)?", rest)
                if hm:
                    mask = int(hm.group(1), 0x10 if "x" in hm.group(1).lower() else 10)
                    names = []
                    for bit, name in ((0, "reg_work"), (1, "bufio_work"),
                                      (2, "reg_disable"),
                                      (3, "reg_logonly"), (4, "reg_disabled")):
                        if mask & (1 << bit):
                            names.append(name)
                    print("  -> 31.6s work hits: %s (mask=%#x, last=%s%s)" %
                          (", ".join(names) if names else "none", mask,
                           hm.group(2),
                           " t=%sms" % hm.group(3) if hm.group(3) else ""))
                    verdicts.append(("31.6s work hits", "MEASURED",
                                     ",".join(names) if names else "none"))
                continue
            hang = re.search(r"seq=(\d+) t=(\d+)ms hseq=(\d+) "
                             r"miss=([0-9a-fx]+) ncpu=(\d+) "
                             r"miss_total=(\d+)", rest)
            if hang:
                seq, t_ms, hseq = (int(hang.group(1)), int(hang.group(2)),
                                   int(hang.group(3)))
                print("  -> hang thread's last SDAM tick: hseq=%d t=%dms "
                      "miss=%s cpus=%d miss_total=%d" %
                      (hseq, t_ms, hang.group(4), int(hang.group(5)),
                       int(hang.group(6))))
                verdicts.append(("SDAM hang tick", "MEASURED",
                                 "hseq=%d t=%dms miss=%s" %
                                 (hseq, t_ms, hang.group(4))))
                continue
            sdiag = re.search(r"seq=(\d+) t=(\d+)ms hseq=(\d+) "
                              r"inflight=(-?\d+) enter=(\d+) exec=(\d+) "
                              r"miss=([0-9a-fx]+) ncpu=(\d+) "
                              r"miss_total=(\d+)", rest)
            if sdiag:
                seq, t_ms, hseq, inflight = (int(sdiag.group(1)),
                    int(sdiag.group(2)), int(sdiag.group(3)),
                    int(sdiag.group(4)))
                print("  -> sdam diag (slot D): seq=%d t=%dms hseq=%d "
                      "smc_inflight=%d enter=%d exec=%d miss=%s ncpu=%d" %
                      (seq, t_ms, hseq, inflight, int(sdiag.group(5)),
                       int(sdiag.group(6)), sdiag.group(7),
                       int(sdiag.group(8))))
                verdicts.append(("SMC in-flight",
                                 "YES" if inflight > 0 else "NO",
                                 "enter-exit=%d hseq=%d" % (inflight, hseq)))
                verdicts.append(("SDAM diag record", "MEASURED",
                                 "hseq=%d exec=%d" %
                                 (hseq, int(sdiag.group(6)))))
                continue
            merged = re.search(r"seq=(\d+) t=(\d+)ms hseq=(\d+) "
                               r"miss=([0-9a-fx]+) tick=([0-9a-fx]+) "
                               r"inflight=(-?\d+) exec=(\d+) rt_sts=([0-9a-fx]+) "
                               r"\(slot (\d)\)",
                               rest)
            if merged:
                seq, t_ms, hseq = (int(merged.group(1)),
                    int(merged.group(2)), int(merged.group(3)))
                inflight = int(merged.group(6))
                rt = int(merged.group(8), 16)
                print("  -> sdam merged (slot %s): seq=%d t=%dms hseq=%d "
                      "miss=%s tick=%s smc_inflight=%d exec=%d rt_sts=%#x" %
                      (merged.group(9), seq, t_ms, hseq, merged.group(4),
                       merged.group(5), inflight,
                       int(merged.group(7)), rt))
                verdicts.append(("SMC in-flight",
                                 "YES" if inflight > 0 else "NO",
                                 "enter-exit=%d hseq=%d" % (inflight, hseq)))
                verdicts.append(("SDAM merged record", "MEASURED",
                                 "hseq=%d exec=%d t=%dms" %
                                 (hseq, int(merged.group(7)), t_ms)))
                if rt == 0xff:
                    verdicts.append(("PON reset source", "UNKNOWN",
                                     "RT_STS read failed (0xff sentinel)"))
                elif rt & 0x1:
                    print("     -> rt_sts KPDPWR_N_SET: the PMIC was being "
                          "asked to reset through KPDPWR")
                    verdicts.append(("PON reset source", "KPDPWR",
                                     "RT_STS=%#x in the merged record" % rt))
                else:
                    verdicts.append(("PON reset source", "none",
                                     "RT_STS=%#x in the merged record" % rt))
                continue
            merged_none = re.search(r"^no valid record \(slots "
                                    r"(0x[0-9a-f]+)/(0x[0-9a-f]+)\)", rest)
            if merged_none:
                print("  -> sdam merged: no valid record (slots %s/%s)" %
                      (merged_none.group(1), merged_none.group(2)))
                verdicts.append(("SDAM merged record", "MISSING",
                                 "slots %s/%s" %
                                 (merged_none.group(1), merged_none.group(2))))
                continue
            spanic = re.search(r"seq=(\d+) t=(\d+)ms reason=(\d+) state=(\d+) "
                               r"caller=(\S+)(?: kind=(\d+))?", rest)
            spanic_serror = re.search(r"seq=(\d+) t=(\d+)ms reason=(\d+) "
                                      r"state=(\d+) esr=(\S+) kind=(\d+) "
                                      r"(?:pc|far)=(\S+)", rest)
            if spanic_serror:
                seq, t_ms, reason, state = (int(spanic_serror.group(1)),
                    int(spanic_serror.group(2)), int(spanic_serror.group(3)),
                    int(spanic_serror.group(4)))
                esr = int(spanic_serror.group(5), 0)
                kind = int(spanic_serror.group(6))
                pc = far = int(spanic_serror.group(7), 0)
                kind_name = PANIC_KIND.get(kind, "kind %d" % kind)
                ec = (esr >> 26) & 0x3f
                print("  -> sdam panic (slot F, SError): seq=%d t=%dms "
                      "reason=%d state=%d kind=%s ESR=%#x (EC=%#x) PC=%#x" %
                      (seq, t_ms, reason, state, kind_name, esr, ec, pc))
                print("     -> the KERNEL panicked at t=%dms on an "
                      "asynchronous SError; ESR class %s, EC=%#x, PC=%#x" %
                      (t_ms, kind_name, ec, pc))
                verdicts.append(("kernel panic path", "YES",
                                 "SError t=%dms ESR=%#x EC=%#x PC=%#x" %
                                 (t_ms, esr, ec, pc)))
                continue
            if spanic:
                seq, t_ms, reason, state = (int(spanic.group(1)),
                    int(spanic.group(2)), int(spanic.group(3)),
                    int(spanic.group(4)))
                caller = int(spanic.group(5), 0)
                kind = int(spanic.group(6)) if spanic.group(6) else None
                kind_name = PANIC_KIND.get(kind, "kind %s" % kind) \
                    if kind is not None else "unknown"
                print("  -> sdam panic (slot F): seq=%d t=%dms "
                      "reason=%d state=%d caller=%#x kind=%s" %
                      (seq, t_ms, reason, state, caller, kind_name))
                print("     -> the KERNEL panicked (kmsg_dump PANIC) at t=%dms; "
                      "caller of panic() = %#x; %s" %
                      (t_ms, caller, kind_name))
                verdicts.append(("kernel panic path", "YES",
                                 "state=%s t=%dms caller=%#x kind=%s" %
                                 (SHUTDOWN_STATE.get(state, "state %d" % state),
                                  t_ms, caller, kind_name)))
                continue
            sdown = re.search(r"seq=(\d+) t=(\d+)ms reason=(\d+) state=(\d+)",
                              rest)
            if sdown:
                seq, t_ms, reason, state = (int(sdown.group(1)),
                    int(sdown.group(2)), int(sdown.group(3)),
                    int(sdown.group(4)))
                print("  -> sdam shutdown (slot F): seq=%d t=%dms "
                      "reason=%d state=%d" % (seq, t_ms, reason, state))
                print("     -> the KERNEL initiated the shutdown "
                      "(%s)" % SHUTDOWN_STATE.get(state, "state %d" % state))
                verdicts.append(("kernel shutdown path", "YES",
                                 "state=%s t=%dms" %
                                 (SHUTDOWN_STATE.get(state, "state %d" % state),
                                  t_ms)))
                continue
            sdown_none = re.search(r"^none \(magic=(0x[0-9a-f]+) "
                                   r"ver=(\d+) crc=(0x[0-9a-f]+)\)", rest)
            if sdown_none:
                print("  -> sdam shutdown (slot F): no valid record "
                      "(magic=%s ver=%s crc=%s)" %
                      (sdown_none.group(1), sdown_none.group(2),
                       sdown_none.group(3)))
                print("     -> no panic and no kernel-initiated shutdown "
                      "record in slot F (max_reason = KMSG_DUMP_SHUTDOWN)")
                verdicts.append(("kernel panic/shutdown path", "NO",
                                 "slot F empty or invalid"))
                continue
            slive = re.search(r"seq=(\d+) t=(\d+)ms tick=([0-9a-fx]+) "
                              r"inflight=(-?\d+) exec=(\d+) hseq=(\d+) "
                              r"hmiss=([0-9a-fx]+) ncpu=(\d+)", rest)
            if slive:
                seq, t_ms = int(slive.group(1)), int(slive.group(2))
                print("  -> sdam live (slot E): seq=%d t=%dms tick=%s "
                      "smc_inflight=%d exec=%d hseq=%d hmiss=%s ncpu=%d" %
                      (seq, t_ms, slive.group(3), int(slive.group(4)),
                       int(slive.group(5)), int(slive.group(6)),
                       slive.group(7), int(slive.group(8))))
                verdicts.append(("SDAM live record", "MEASURED",
                                 "t=%dms tick=%s hseq=%d" %
                                 (t_ms, slive.group(3), int(slive.group(6)))))
                continue
            slive2 = re.search(r"^t=(\d+)ms tick=([0-9a-fx]+)$", rest)
            if slive2:
                t_ms = int(slive2.group(1))
                print("  -> sdam live (compact record): t=%dms tick=%s" %
                      (t_ms, slive2.group(2)))
                verdicts.append(("SDAM live record", "MEASURED",
                                 "t=%dms tick=%s" % (t_ms, slive2.group(2))))
                continue
            slive3 = re.search(r"^t=(\d+)ms rt_sts=([0-9a-fx]+)(.*)$", rest)
            if slive3:
                t_ms = int(slive3.group(1))
                rt = int(slive3.group(2), 16)
                extra = slive3.group(3).strip()
                print("  -> sdam live (PMIC sample): t=%dms rt_sts=%#x%s" %
                      (t_ms, rt, (" " + extra) if extra else ""))
                if rt == 0xff:
                    # The kernel uses 0xff as its "the probe could not
                    # read the register" sentinel.  It is not a status.
                    print("     -> the RT_STS read FAILED (0xff is the "
                          "probe's sentinel, not a status)")
                    verdicts.append(("PON reset source", "UNKNOWN",
                                     "RT_STS read failed (0xff sentinel)"))
                elif rt & 0x1:
                    print("     -> KPDPWR_N_SET: the PMIC was being asked "
                          "to reset through KPDPWR when the machine died")
                    verdicts.append(("PON reset source", "KPDPWR",
                                     "RT_STS=%#x at t=%dms" % (rt, t_ms)))
                elif rt & 0x20:
                    print("     -> KPDPWR_RESIN_BARK_N_SET")
                    verdicts.append(("PON reset source", "KPDPWR_RESIN_BARK",
                                     "RT_STS=%#x at t=%dms" % (rt, t_ms)))
                else:
                    print("     -> no KPDPWR/RESIN trigger latched at the "
                          "last sample")
                    verdicts.append(("PON reset source", "none",
                                     "RT_STS=%#x at t=%dms" % (rt, t_ms)))
                continue
            v1 = re.search(r"seq=(\d+) t=(\d+)ms.*\(slot ([AB])\)", rest)
            if v1:
                seq, t_ms, slot = (int(v1.group(1)), int(v1.group(2)),
                                   v1.group(3))
                print("  -> previous boot's SDAM v1: seq=%d t=%dms slot=%s"
                      % (seq, t_ms, slot))
                verdicts.append(("SDAM v1 record", "MEASURED",
                                 "seq=%d t=%dms slot=%s" %
                                 (seq, t_ms, slot)))
                continue
            beat = re.search(r"last beat=(\d+) jiffies=(\d+) mask=([0-9a-f]+)",
                             rest)
            if beat:
                b, j, mask = (int(beat.group(1)), int(beat.group(2)),
                              beat.group(3))
                print("  -> the previous boot's heartbeat stopped after %d beats"
                      " (%d ms), jiffies=%d, live CPUs=0x%s" %
                      (b, b * 250, j, mask))
                if int(mask, 16) != 0xff:
                    print("     (a CPU was already missing from the tick mask)")
                verdicts.append(("last heartbeat", "MEASURED",
                                 "%d beats ~ %d ms, mask=0x%s" % (b, b * 250, mask)))

    section("0b3 SError fault context -- apps-SMMU latch / PC")
    latch = grep(lines, r"alioth: smmu latch t=(\d+)ms gfsr=(\S+) "
                        r"gfsynr1=(\S+) cb=(-?\d+) fsr=(\S+) far=(\S+) "
                        r"fsynr0=(\S+) sid=(\S+)", limit=400)
    sctx = grep(lines, r"alioth: serror ctx(?: torn crc=\S+ \(calc=\S+\))? "
                       r"cpu=(\d+) kind=(\d+) smmu cb=(\d+) sid=(\S+) "
                       r"far=(\S+) fsr=(\S+) fsynr0=(\S+) gfsr=(\S+)", limit=4)
    sctx_none = grep(lines, r"alioth: serror ctx cpu=(\d+) kind=(\d+) "
                            r"smmu=none gfsr=(\S+)", limit=4)
    sctx_pc = grep(lines, r"alioth: serror ctx(?: torn crc=\S+ \(calc=\S+\))? "
                          r"cpu=(\d+) kind=(\d+) pc=(\S+) esr=(\S+)", limit=4)
    faulted = None
    if sctx:
        for h in sctx[-2:]:
            m = re.search(r"cpu=(\d+) kind=(\d+) smmu cb=(\d+) sid=(\S+) "
                          r"far=(\S+) fsr=(\S+) fsynr0=(\S+) gfsr=(\S+)", h)
            cpu, kind = int(m.group(1)), int(m.group(2))
            cb = int(m.group(3))
            if cb == 0xffff:
                # 0xffff is the kernel's "no context fault latched" sentinel,
                # and it is also what a build with an unresolved apps-SMMU
                # geometry reports.  Neither names a CB.
                print("  -> SError on CPU%d: %s%s: cb=0xffff (no latch%s)" %
                      (cpu, PANIC_KIND.get(kind, "kind %d" % kind),
                       " (record torn, verify)" if "torn" in h else "",
                       "; probe geometry unresolved" if "torn" in h else ""))
                verdicts.append(("apps-SMMU fault latch", "NONE",
                                 "cb=0xffff (no latch latched)"))
                continue
            sid, far = int(m.group(4), 0), int(m.group(5), 0)
            fsr, fsynr0 = int(m.group(6), 0), int(m.group(7), 0)
            gfsr = int(m.group(8), 0)
            torn = "torn" in h
            kind_name = PANIC_KIND.get(kind, "kind %d" % kind)
            print("  -> SError on CPU%d: %s%s" %
                  (cpu, kind_name,
                   " (record torn, verify)" if torn else ""))
            print("     -> apps-SMMU context fault latched in CB%d: "
                  "SID=0x%x IOVA(CB_FAR)=0x%x FSR=0x%x FSYNR0=0x%x "
                  "sGFSR=0x%x" % (cb, sid, far, fsr, fsynr0, gfsr))
            hint = ""
            if cb == 4 or sid == 0x820:
                hint = (" (CB4/SID 0x820 is the display's firmware mapping, "
                        "kona-sde.dtsi)")
            print("     -> the firmware-owned stream table translated that "
                  "access; CB%d SID=0x%x names the external master%s" %
                  (cb, sid, hint))
            verdicts.append(("apps-SMMU fault latch", "FAULT",
                             "CB%d SID=0x%x IOVA=0x%x FSR=0x%x" %
                             (cb, sid, far, fsr)))
            faulted = (cb, sid)
    elif sctx_none:
        for h in sctx_none[-2:]:
            m = re.search(r"cpu=(\d+) kind=(\d+) smmu=none gfsr=(\S+)", h)
            print("  -> SError on CPU%d (%s): no apps-SMMU context fault "
                  "latched, sGFSR=0x%x" %
                  (int(m.group(1)), PANIC_KIND.get(int(m.group(2)),
                                                   "kind %s" % m.group(2)),
                   int(m.group(3), 0)))
            print("     -> the abort did not come through the firmware's "
                  "stream table (or was never translated)")
            verdicts.append(("apps-SMMU fault latch", "NONE",
                             "sGFSR=0x%x" % int(m.group(3), 0)))
    elif sctx_pc:
        for h in sctx_pc[-2:]:
            m = re.search(r"cpu=(\d+) kind=(\d+) pc=(\S+) esr=(\S+)", h)
            print("  -> SError on CPU%s: %s at PC=%#x ESR=%#x (ver=16 "
                  "record, no SMMU latch)" %
                  (m.group(1),
                   PANIC_KIND.get(int(m.group(2)), "kind %s" % m.group(2)),
                   int(m.group(3), 0), int(m.group(4), 0)))
            print("     -> resolve PC in System.map to name the faulting "
                  "function")
            verdicts.append(("SError fault PC", "MEASURED",
                             "CPU%s pc=%s esr=%s" %
                             (m.group(1), m.group(3), m.group(4))))
    else:
        print("  no SError context record (ver=17/16)")
    if latch and faulted is None:
        print("  last heartbeat latch sample(s) (no panic record):")
        for h in latch[-2:]:
            m = re.search(r"t=(\d+)ms gfsr=(\S+) gfsynr1=(\S+) cb=(-?\d+) "
                          r"fsr=(\S+) far=(\S+) fsynr0=(\S+) sid=(\S+)", h)
            print("    t=%sms gfsr=%s cb=%s fsr=%s far=%s sid=%s" %
                  (m.group(1), m.group(2), m.group(4), m.group(5),
                   m.group(6), m.group(8)))

    section("0b4 reset path -- who dropped PS_HOLD")
    sreset = grep(lines, r"alioth: sreset(?: torn crc=\S+ \(calc=\S+\))? "
                        r"code=(\d+) cpu=(\d+)(?: t=(\d+)ms)?", limit=8)
    if sreset:
        note_names = {1: "panic", 2: "machine_restart",
                      3: "deassert_pshold, before the write",
                      4: "deassert_pshold, write returned",
                      5: "PS_HOLD write skipped (NO_PSHOLD)",
                      9: "boot self-test (not a reset)",
                      20: "kgsl open-stage enter",
                      21: "kgsl open-stage private-create",
                      22: "kgsl open-stage device-open",
                      23: "kgsl open-stage process-private",
                      24: "kgsl open-stage ftbl-init",
                      25: "kgsl open-stage ftbl-start",
                      26: "kgsl open-stage adreno-start",
                      27: "kgsl open-stage pwr-aware",
                      28: "kgsl open-stage gbif-halt",
                      29: "kgsl open-stage gpu-fault",
                      30: "kgsl open-stage rb-global",
                      31: "kgsl open-stage mmu-start",
                      32: "kgsl open-stage oob-set",
                      33: "kgsl open-stage hfi-start",
                      34: "kgsl open-stage state-active",
                      35: "kgsl open-stage active-count-put",
                      36: "kgsl open-stage device-open-done",
                      37: "kgsl open success",
                      38: "kgsl close",
                      39: "a6xx_rb_start before send_cp_init",
                      40: "a6xx_send_cp_init ok (CP_ME_INIT passed)",
                      41: "kgsl snapshot (gpu fault)",
                      42: "gpu fault bit set",
                      43: "kgsl state INIT", 44: "kgsl state AWARE",
                      45: "kgsl state ACTIVE", 46: "kgsl state NAP",
                      47: "kgsl state SLUMBER",
                      48: "kgsl state SUSPEND", 49: "kgsl state RESET",
                      50: "_slumber after enable",
                      51: "_slumber after idle wait",
                      52: "_slumber after adreno_stop",
                      53: "_slumber after disable",
                      54: "kgsl_adreno_idle entry",
                      55: "adreno_spin_idle entry",
                      56: "adreno_spin_idle -> idle",
                      57: "adreno_spin_idle TIMEOUT",
                      58: "adreno_spin_idle -> gpu fault",
                      59: "HFI timeout",
                      60: "adreno_stop entry",
                      61: "adreno_stop after oob_set",
                      62: "adreno_stop after perfcounter_save",
                      63: "adreno_stop after oob_clear",
                      64: "adreno_stop before wait_for_lowest_idle",
                      65: "adreno_stop after wait_for_lowest_idle",
                      66: "adreno_stop after clear_pending_transactions",
                      67: "adreno_stop after dispatcher_stop",
                      68: "adreno_stop after ringbuffer_stop",
                      69: "adreno_stop after mmu_stop",
                      70: "adreno_stop done",
                      71: "gmu_stop entry",
                      72: "gmu_stop after lowest_idle",
                      73: "gmu_stop after rpmh SLUMBER",
                      74: "gmu_stop after wait_for_gmu_idle",
                      75: "gmu_stop after hfi_stop",
                      76: "gmu_stop after clks/gdsc off",
                      77: "gmu_stop FAILED (error path)",
                      78: "hfi_queue_write entry",
                      79: "hfi_queue_write before GMU intr write",
                      80: "hfi_queue_write after GMU intr write",
                      81: "hfi_send_cmd before poll",
                      82: "hfi poll first GMU reg read returned",
                      83: "hfi_send_cmd got ack",
                      84: "hfi_send_cmd returned",
                      85: "a6xx_post_start entry",
                      86: "a6xx_rb_start done (return 0)",
                      87: "a6xx_rb_start failed (send_cp_init/zap/unsecure/post_start)",
                      88: "adreno_start hfi_start_msg done",
                      89: "adreno_start after _set_secvid",
                      90: "adreno_start after enable_64bit",
                      91: "adreno_start after bus/perfcounter block",
                      92: "adreno_start after perfcounter_restore",
                      93: "adreno_start after gpudev->start (a6xx_start)",
                      94: "adreno_start after llc/coresight/irq/perfcounter",
                      95: "adreno_start after mmu_clear_fsr",
                      96: "adreno_start after ringbuffer_start",
                      97: "adreno_start after dispatcher_start",
                      98: "adreno_start done (return 0)",
                      99: "adreno_start error path",
                      200: "a6xx_start after hwcg_set",
                      201: "a6xx_start after vbif reglist",
                      202: "a6xx_start after RBBM_PERFCTR_CNTL",
                      203: "a6xx_start after RBBM_INTERFACE_HANG_INT_CNTL"}
        codes = []
        for h in sreset[-4:]:
            m = re.search(r"code=(\d+) cpu=(\d+)(?: t=(\d+)ms)?", h)
            code, cpu = int(m.group(1)), int(m.group(2))
            t = m.group(3)
            # 9 is the boot-time self-test, not a reset; a torn record is
            # also not evidence (it was already flagged as torn above).
            if code != 9 and "torn" not in h:
                codes.append(code)
            if code in note_names:
                name = note_names[code]
            elif 100 <= code <= 255:
                # 100+errno, capped at 155 (max that fits the byte).  The
                # six markers stay above; an errno of 100..103 would collide
                # with them (decoded as the marker instead), the rest is
                # unambiguous: e.g. 210 = -ETIMEDOUT (110).
                name = "kgsl open FAILED errno=%d" % (code - 100)
            else:
                name = "code %d" % code
            print("  -> note code=%d (%s) cpu=%d%s%s%s" %
                  (code, name, cpu,
                   " t=%sms" % t if t else "",
                   "  [record torn, verify]" if "torn" in h else "",
                   # Since 12-26 the kernel retries the 0x5d copy with the
                   # magic put back: a foreign writer replaces byte 0 while
                   # bytes 1..7 and the CRC stay intact.
                   "  [magic byte 0x5d clobbered; crc over 0xa5 matched]"
                   if " b0=" in h and "torn" not in h else ""))
        # ver=23 progress-code trace at SDAM 0xb4: the union of every code
        # alioth_reset_note() saw this boot (bit i = code 20+i for 20..99,
        # bits 80..83 = codes 200..203).  This is where progress codes are
        # recorded now (the 8 B note at 0x55/0x5d is reset-path codes only,
        # so a kgsl marker can no longer overwrite the reset path).
        tre = grep(lines, r"alioth: trace bits=([0-9a-f]+)", limit=4)
        if tre:
            hx = re.search(r"bits=([0-9a-f]+)", tre[-1]).group(1)
            try:
                bt = bytes.fromhex(hx)
            except ValueError:
                bt = b""
            if len(bt) >= 11:
                got = []
                for i in range(84):
                    if bt[i >> 3] & (1 << (i & 7)):
                        got.append(20 + i if i < 80 else 200 + i - 80)
                print("  -> code trace: %s" %
                      (", ".join("%d %s" % (c, note_names.get(c, ""))
                                 for c in got) if got else "EMPTY"))
                verdicts.append(("code trace", "MEASURED",
                                 "codes %s" %
                                 (",".join(str(c) for c in got) or "none")))
            else:
                print("  -> code trace: bad hex (%s)" % hx)
        if 5 in codes:
            print("     -> the handler ran but the PS_HOLD write was "/
                  "skipped (NO_PSHOLD): this build's restart path cannot "
                  "be the writer")
            verdicts.append(("PS_HOLD writer", "SKIPPED",
                             "notes %s" % ",".join(str(c) for c in codes)))
        elif 3 in codes or 4 in codes:
            print("     -> the KERNEL dropped PS_HOLD: our restart handler ran")
            if 4 in codes:
                print("        (note 4 = the write returned, so the PMIC did "
                      "not power down from it)")
            verdicts.append(("PS_HOLD writer", "KERNEL",
                             "notes %s" % ",".join(str(c) for c in codes)))
        elif 1 in codes:
            print("     -> a panic happened, but the restart handler was never "
                  "reached")
            verdicts.append(("PS_HOLD writer", "PANIC-NO-PSHOLD",
                             "notes %s" % ",".join(str(c) for c in codes)))
        elif 2 in codes:
            print("     -> machine_restart() was entered, but no PS_HOLD drop "
                  "was recorded")
            verdicts.append(("PS_HOLD writer", "RESTART-NO-PSHOLD",
                             "notes %s" % ",".join(str(c) for c in codes)))
        else:
            # Only progress/self-test codes: the slot holds no reset path.
            # Before the 12-27 split this was the normal state of every
            # dump -- the last kgsl marker (e.g. 37 = open success) had
            # overwritten the note (pitfall 7.54).
            print("     -> the note holds no reset-path code (only %s); it "
                  "cannot name the PS_HOLD writer" %
                  (",".join(str(c) for c in codes) or "none"))
            verdicts.append(("PS_HOLD writer", "UNKNOWN",
                             "note has no reset-path code (codes %s)" %
                             (",".join(str(c) for c in codes) or "none")))
    else:
        print("  no reset-path note: cannot name the PS_HOLD writer")
        print("     -> either Linux did not enter the restart path, the note "
              "was lost/never written, or this build predates ver=18")
        verdicts.append(("PS_HOLD writer", "UNKNOWN",
                         "no note: external writer or a dump without ver=18"))

    section("0b5 kgsl spin-idle register snapshot (SDAM pdiag)")
    pd = {}
    pd_torn = []
    for h in grep(lines, r"alioth: pdiag \w+(?:=| torn )", limit=16):
        m = re.search(r"alioth: pdiag (\w+)=0x([0-9a-f]+)", h)
        if m:
            pd[m.group(1)] = int(m.group(2), 16)
        else:
            pd_torn.append(h)
    if pd or pd_torn:
        for k in ("sGFSR", "CP_INT", "RBBM_STATUS", "CP_HW_FAULT",
                  "RBBM_INT0", "CP_RPTR", "SPTPRAC_PWR"):
            if k in pd:
                print("  %-12s = 0x%08x" % (k, pd[k]))
        for h in pd_torn:
            print("  torn: " + h.strip())
        if "sGFSR" in pd:
            g = pd["sGFSR"]
            if g & 0x2:
                print("  -> sGFSR.USF set: the GPU SMMU aborted an "
                      "unmatched stream")
                verdicts.append(("GPU SMMU fault", "USF", "sGFSR=%#x" % g))
            else:
                print("  -> sGFSR.USF clear: no unmatched-stream fault "
                      "latched at the timeout")
                verdicts.append(("GPU SMMU fault", "NONE",
                                 "sGFSR=%#x" % g))
        if "CP_INT" in pd:
            ci = pd["CP_INT"]
            cp_bits = ((0, "CP_OPCODE_ERROR"), (1, "CP_UCODE_ERROR"),
                       (2, "CP_HW_FAULT_ERROR"),
                       (4, "CP_REGISTER_PROTECTION_ERROR"),
                       (5, "CP_AHB_ERROR"), (6, "CP_VSD_PARITY_ERROR"),
                       (7, "CP_ILLEGAL_INSTR_ERROR"))
            names = [n for b, n in cp_bits if ci & (1 << b)]
            if ci:
                print("  -> CP_INTERRUPT_STATUS=0x%x: %s" %
                      (ci, ",".join(names) if names else "unknown bits"))
                if ci & (1 << 5):
                    verdicts.append(("CP bus error", "CP_AHB_ERROR",
                                     "CP_INT=%#x" % ci))
            else:
                print("  -> CP_INTERRUPT_STATUS=0x0")
        if "SPTPRAC_PWR" in pd:
            pwr = pd["SPTPRAC_PWR"]
            print("  -> gx_on=%d (SPTPRAC_PWR_CLK_STATUS bits 6:7 = 0x%x)" %
                  (0 if (pwr & 0xC0) else 1, pwr & 0xC0))
        if "CP_RPTR" in pd and "CP_HW_FAULT" in pd:
            verdicts.append(("spin-idle snapshot", "MEASURED",
                             "rptr=%d hwfault=%#x" %
                             (pd["CP_RPTR"], pd["CP_HW_FAULT"])))
    else:
        print("  missing: no pdiag records (no spin timeout, or a build "
              "without the timeout snapshot)")

    section("0b2 imem panic log -- panic text saved across the reset")
    imem_hdr = grep(lines, r"alioth: imem panic log (.*)", limit=4)
    imem_body = grep(lines, r"alioth: imem\| (.*)", limit=200)
    if not imem_hdr and not imem_body:
        print("  no IMEM panic log")
    else:
        for h in imem_hdr[-2:]:
            print("  " + h)
        for line in imem_body[-80:]:
            print("  " + line)
        verdicts.append(("IMEM panic log", "MEASURED",
                         "%d line(s)" % len(imem_body)))

    section("0c text tail -- the last 8 KiB of printk, four times a second")
    tail = parse_tail_blob(blob[TAIL_OFF:TAIL_OFF + TAIL_BYTES])
    if tail is None:
        print("  missing: this dump predates the text black box")
    else:
        print("  newest record: ==== tail t=%dms %s ====" %
              (tail["t_ms"], tail["why"]))
        # Do not clobber `lines`: every section from 1 onward greps the whole
        # deduped dump (pureason / poff / wdt regs / bbl / mark), while the tail
        # body is only the last 8 KiB of printk.
        tail_lines = [l for l in tail["body"].splitlines() if l.strip()]
        for line in tail_lines[-18:]:
            print("    " + line)
        tail_ts = last_ts(tail_lines)
        print("  tail header t=%d ms, body max=%.6fs (console-filtered)" %
              (tail["t_ms"], tail_ts))
        verdicts.append(("last tail flush", "MEASURED",
                         "header t=%d ms, body max %.6fs" %
                         (tail["t_ms"], tail_ts)))
        verdicts.append(("last captured printk", "MEASURED",
                         "max %.6fs across snapshots/tail" % last_ts(raw)))

    section("1  bb boot=N -- does DDR survive the reset?")
    hits = grep(lines, r"alioth: bb boot=(\d+)")
    if not hits:
        print("  missing: this dump predates a2a4d01fa (boot counter)")
        verdicts.append(("DDR survives", "UNKNOWN", "no boot counter in this build"))
    else:
        boots = max(int(re.search(r"boot=(\d+)", h).group(1)) for h in hits)
        print("  " + hits[0].strip())
        if boots > 1:
            verdicts.append(("DDR survives", "YES",
                             "boot counter reached %d" % boots))
        else:
            verdicts.append(("DDR survives", "NO", "counter is 1 on every boot"))

    section("2  previous power-off (pureason / PMIC POFF_REASON1)")
    hits = grep(lines, r"alioth: pureason=([0-9a-fx]+)")
    if hits:
        val = re.search(r"pureason=([0-9a-fx]+)", hits[0]).group(1)
        restart, bits = decode_pureason(val)
        print("  pureason=%s -> restart=%s, powerup bits=%s" %
              (val, restart, bits or "none"))
        print("  (sticky history: not evidence of who reset *this* time)")
    else:
        print("  missing")
    hits = grep(lines, r"alioth: pon poff1=0x([0-9a-f]+)")
    if hits:
        for h in hits[:4]:
            m = re.search(r"poff1=0x([0-9a-f]+)", h)
            # POFF_REASON1 is a bitmap, not an index: vendor
            # qpnp-power-on.c:2229 does ffs(poff_sts) - 1.
            poff_raw = int(m.group(1), 16)
            idx = poff_raw.bit_length() - 1 if poff_raw else 0
            print("  " + h.strip())
            print("     -> POFF_REASON1 bit%d (raw 0x%x): %s" %
                  (idx, poff_raw, POFF.get(idx, "unknown")))
            if poff_raw:
                verdicts.append(("last power-off", "INFO",
                                 POFF.get(idx, "index %d" % idx)))
    else:
        print("  missing: no qpnp-power-on / alioth_pon_reason in this build")

    section("2b PON reset register bank (soft/warm/fault/S3 latches)")
    hits = grep(lines, r"alioth: pon bank (.*)")
    if not hits:
        print("  missing: this build predates the full PON bank read")
    else:
        for h in hits[:8]:
            rest = re.search(r"alioth: pon bank (.*)", h).group(1)
            print("  " + rest)
            for label in ("pon1", "warm1", "soft1", "fault1", "fault2", "s3"):
                m = re.search(label + r"=0x([0-9a-f]+)", rest)
                if not m:
                    continue
                val = int(m.group(1), 16)
                if val and val != 0xff:
                    if label == "pon1":
                        decoded = bits_text(val, 0, PON_REASON)
                    elif label == "fault1":
                        decoded = bits_text(val, 16, POFF_EXT)
                    elif label == "fault2":
                        decoded = bits_text(val, 24, POFF_EXT)
                    else:
                        decoded = "bits=" + ",".join(
                            str(b) for b in range(8) if val & (1 << b))
                    print("     -> %s bits: %s" % (label, decoded))
                    verdicts.append(("PON " + label.upper(), "MEASURED",
                                     "raw 0x%x %s" % (val, decoded)))

    # The reset path itself: which PON source asked for the reset, and how
    # the PMIC was configured to act on it.
    hits = grep(lines, r"alioth: pon reset (.*)")
    if not hits:
        print("  missing: this build predates the PON reset-path read")
    else:
        for h in hits[:8]:
            rest = re.search(r"alioth: pon reset (.*)", h).group(1)
            print("  " + rest)
            m = re.search(r"rt_sts=0x([0-9a-f]+)", rest)
            if m:
                rt = int(m.group(1), 16)
                if rt & 0x1:
                    print("     -> RT_STS: KPDPWR_N_SET -- the PMIC was "
                          "asked to reset through KPDPWR")
                    verdicts.append(("PON reset source", "KPDPWR",
                                     "RT_STS=0x%x KPDPWR_N_SET" % rt))
                elif rt & 0x20:
                    print("     -> RT_STS: RESIN_BARK_N_SET")
                    verdicts.append(("PON reset source", "RESIN",
                                     "RT_STS=0x%x" % rt))
                else:
                    print("     -> RT_STS: no KPDPWR/RESIN trigger latched")
                    verdicts.append(("PON reset source", "none",
                                     "RT_STS=0x%x" % rt))
            for label in ("kpdpwr", "wdctl", "ps_hold_ctl", "trig_en"):
                m = re.search(label + r"=0x([0-9a-f]+)", rest)
                if m:
                    val = int(m.group(1), 16)
                    if val != 0xff:
                        print("     -> %s = 0x%02x (bits %s)" %
                              (label, val,
                               ",".join(str(b) for b in range(8)
                                        if val & (1 << b)) or "none"))
            m = re.search(r"kpdpwr s1=0x([0-9a-f]+) s2=0x([0-9a-f]+)", rest)
            if m:
                print("     -> KPDPWR timers: s1=0x%s s2=0x%s "
                      "(vendor DT asks for 4480/2000)" %
                      (m.group(1), m.group(2)))

    section("3  APSS watchdog (needs alioth.opt=0080)")
    hits = grep(lines, r"alioth: wdt regs")
    if hits:
        print("  " + hits[-1].strip())
        m = re.search(r"en=([0-9a-f]+).*sts=([0-9a-f]+)", hits[-1])
        if m:
            en, sts = int(m.group(1), 16), int(m.group(2), 16)
            if sts & 1:
                verdicts.append(("APSS watchdog bite", "YES",
                                 "WDT0_STS.bit0 latched"))
            else:
                verdicts.append(("APSS watchdog bite", "NO", "STS=%#x" % sts))
            print("  armed=%d bite_latched=%d" % (en & 1, sts & 1))
    else:
        print("  missing: opt 0080 off, or this dump predates f99ac60e3")

    section("3b TZ diagnostic area (the secure side's own log)")
    hits = grep(lines, r"alioth: tzlog: diag magic")
    if not hits:
        print("  missing: this build has no CONFIG_ALIOTH_TZ_LOG "
              "(or the node did not probe)")
    else:
        print("  " + hits[0].strip())
        for h in grep(lines, r"alioth: tzlog: offsets")[:1]:
            print("  " + h.strip())
        rst = grep(lines, r"alioth: tzlog: reset cpu=")
        for h in rst:
            print("  " + h.strip())
        if rst:
            types = sorted(set(re.findall(r"type=0x([0-9a-f]+)",
                                          "\n".join(rst))))
            verdicts.append(("TZ reset types", ",".join(types),
                             "from TZ's own reset table"))
        else:
            verdicts.append(("TZ reset types", "NONE",
                             "TZ did not report a reset table"))
        boots = grep(lines, r"alioth: tzlog: boot cpu=")
        psci_bad, wb_bad, pc_bad = [], [], []
        for h in boots[:8]:
            print("  " + h.strip())
            m = re.search(r"boot cpu=(\d+) wb=(\d+)/(\d+) pc=(\d+)/(\d+) "
                          r"psci=(\d+)/(\d+)", h)
            if not m:
                continue
            cpu = int(m.group(1))
            wb_in, wb_out = int(m.group(2)), int(m.group(3))
            pc_in, pc_out = int(m.group(4)), int(m.group(5))
            psci_in, psci_out = int(m.group(6)), int(m.group(7))
            if psci_in != psci_out:
                psci_bad.append("cpu%d %d/%d" % (cpu, psci_in, psci_out))
            if wb_in != wb_out:
                wb_bad.append("cpu%d %d/%d" % (cpu, wb_in, wb_out))
            if pc_in != pc_out:
                pc_bad.append("cpu%d %d/%d" % (cpu, pc_in, pc_out))
        if boots:
            verdicts.append(("TZ PSCI in-flight",
                             ",".join(psci_bad) if psci_bad else "NO",
                             "TZ boot table entry/exit counters"))
            if wb_bad:
                verdicts.append(("TZ warmboot in-flight", ",".join(wb_bad),
                                 "TZ boot table entry/exit counters"))
            if pc_bad:
                verdicts.append(("TZ power-collapse in-flight",
                                 ",".join(pc_bad),
                                 "TZ boot table entry/exit counters"))
        for h in grep(lines, r"alioth: tzlog: int (?:num|cpu)=")[:24]:
            print("  " + h.strip())
        text = [ln for ln in lines if "alioth: tzlog: " in ln
                and "diag magic" not in ln and "diag area at" not in ln
                and "tz_version=" not in ln and "offsets" not in ln
                and "reset cpu=" not in ln and "boot cpu=" not in ln
                and "int num=" not in ln and "int cpu=" not in ln
                and "ring head" not in ln and "ring pos" not in ln
                and "ring wrapped" not in ln]
        if text:
            print("  TZ log lines: %d" % len(text))
            for ln in text[-12:]:
                print("    " + ln.strip()[:160])
            verdicts.append(("TZ log", "PRESENT", "%d lines" % len(text)))
        else:
            print("  TZ log lines: none (TZ wrote nothing new)")
            verdicts.append(("TZ log", "EMPTY", "TZ wrote nothing new"))
        for h in grep(lines, r"alioth: tzlog: ring wrapped")[:1]:
            print("  " + h.strip())

    # EL2 (hyp) log ring + TZ/QSEE log buffer: the channels added in the
    # "secure side / hardware" step.  They are independent of the diag ring
    # above, so print them even when the diag header is absent.
    hyp_hdr = grep(lines, r"alioth: hyplog: phys=")
    if hyp_hdr:
        print("  " + hyp_hdr[0].strip())
        for h in grep(lines, r"alioth: hyplog: boot cpu=")[:8]:
            print("  " + h.strip())
        sf = grep(lines, r"alioth: hyplog: s2_fault")
        for h in sf:
            print("  " + h.strip())
        if sf:
            m = re.search(r"s2_fault (\d+) -> (\d+)\s*$", sf[-1].strip())
            if m:
                verdicts.append(("HYP s2 faults", m.group(2),
                                 "last counter change seen by EL2"))
        htext = [ln for ln in lines if "alioth: hyplog: " in ln
                 and "phys=" not in ln and "boot cpu=" not in ln
                 and "s2_fault" not in ln and "not enabled" not in ln
                 and "properties missing" not in ln
                 and "outside window" not in ln and "bad phys" not in ln
                 and "ioremap" not in ln and "does not fit" not in ln
                 and "ring wrapped" not in ln]
        if htext:
            print("  HYP log lines: %d" % len(htext))
            for ln in htext[-12:]:
                print("    " + ln.strip()[:160])
            verdicts.append(("HYP log", "PRESENT", "%d lines" % len(htext)))
        else:
            print("  HYP log lines: none")
    else:
        print("  HYP log: not read (old build, or no qcom,hyplog-enabled)")

    qreg = grep(lines, r"alioth: qseelog: buf=")
    if qreg:
        print("  " + qreg[0].strip())
        if re.search(r"scm_ret=0 resp=0\b", qreg[0]):
            verdicts.append(("QSEE log channel", "REGISTERED",
                             "TZ accepted the log buffer"))
        else:
            verdicts.append(("QSEE log channel", "FAILED",
                             "buffer was not registered with TZ"))
    else:
        print("  QSEE log: not registered (old build)")
    qtext = [ln for ln in lines if "alioth: qseelog: " in ln
             and "buf=" not in ln]
    if qtext:
        print("  QSEE log lines: %d" % len(qtext))
        for ln in qtext[-16:]:
            print("    " + ln.strip()[:160])
        verdicts.append(("QSEE log", "PRESENT", "%d lines" % len(qtext)))
    elif qreg:
        print("  QSEE log lines: none (TZ wrote nothing)")

    for h in grep(lines, r"alioth: tzdiag: "):
        print("  " + h.strip())
    for h in grep(lines, r"alioth: tzlog: ring pos")[:1]:
        print("  " + h.strip())

    section("3c hang samples (v2 CRC-checked; v1 legacy best-effort)")
    hang = parse_hang_blob(blob[HANG_OFF:HANG_OFF + HANG_BYTES])
    hang, stale_hang = current_session(hang, live_gen)
    valid_hang = [r for r in hang if r["valid"]]
    if not hang:
        if stale_hang:
            if live_gen is None:
                print("  generation unavailable; %d record(s) fail-closed "
                      "(not proven stale)" % len(stale_hang))
                print("  reason: no generation from the live seal, a late seal "
                      "or the boot_gen printk; a CRC-valid record from an "
                      "older boot cannot be excluded")
            else:
                print("  %d record(s) from an older boot generation" %
                      len(stale_hang))
        else:
            print("  missing: opt 0100 off, or no sampling round was published")
    else:
        print("  %d unique round(s); %d CRC-valid v2, %d torn, %d legacy" %
              (len(hang), len(valid_hang),
               len([r for r in hang if r["torn"] and not r["legacy"]]),
               len([r for r in hang if r["legacy"]])))
        # Only the newest round is printed: an older slot is stale evidence,
        # even when its CRC happens to be valid.
        shown = valid_hang[-1:] if valid_hang else [r for r in hang[-1:]
                                                     if r["legacy"]]
        if valid_hang:
            newest = valid_hang[-1]
            print("  newest valid v2: seq=%d t=%dms miss=0x%x cpus=%d "
                  "len=%d crc=%08x boot=%08x%s" %
                  (newest["seq"], newest["t_ms"], newest["miss"],
                   newest["cpus"], newest["declared"], newest["crc"],
                   newest["boot_gen"], gen_note))
            # Decode the per-CPU fields so the reader does not have to parse
            # the raw body: ack (the last tick a CPU acked), pc/comm and the
            # interrupt state are the evidence for the stall class.
            body_txt = newest["body"].decode("utf-8", "replace")
            acks = re.findall(r"^cpu(\d+) ack=(\d+)", body_txt, re.M)
            if acks:
                print("  decoded: %s" % " ".join("cpu%s ack=%s" % (c, a)
                                                 for c, a in acks))
            verdicts.append(("hang samples", "PRESENT",
                             "%d valid rounds, newest seq=%d t=%dms" %
                             (len(valid_hang), newest["seq"], newest["t_ms"])))
        else:
            print("  no CRC-valid v2 round; bodies suppressed (legacy/bad CRC)")
            verdicts.append(("hang samples", "UNKNOWN",
                             "no CRC-valid v2 round"))
        for r in shown:
            for line in r["body"].decode("utf-8", "replace").splitlines():
                if line.strip():
                    print("    " + line[:150])

    section("4  bbl -- which step of the previous dump died")
    hits = grep(lines, r"alioth: bbl recap|alioth: bbl +\d+ tag=", 80)
    if not hits:
        print("  missing: this dump predates 5abe98913 / bc7370766")
    else:
        recap = [h for h in hits if "recap" in h]
        if recap:
            print("  " + recap[0].strip())
        marks = []
        for h in hits:
            m = re.search(r"bbl +\d+ tag=(\d+) arg=(\d+) t=(\d+)ms", h)
            if m:
                marks.append((int(m.group(1)), int(m.group(2)), int(m.group(3))))
        for tag, arg, t in marks[-12:]:
            print("  t=%6dms tag=%-2d %-14s arg=%d" %
                  (t, tag, BBL_TAGS.get(tag, "?"), arg))
        if marks:
            last_tag = marks[-1][0]
            if last_tag in (3, 7):
                verdicts.append(("previous dump died", "FOUND",
                                 "block write never returned"))
            elif last_tag in (1, 5):
                verdicts.append(("previous dump died", "FOUND",
                                 "died before collecting kmsg"))
            elif last_tag in (4, 8):
                verdicts.append(("previous dump died", "FOUND",
                                 "after a successful write"))
            else:
                verdicts.append(("previous dump died", "FOUND",
                                 "last tag %s" % BBL_TAGS.get(last_tag)))

    section("4b write ladder on the minidump partition (20 MiB + 256 KiB)")
    # A truncated dump still parses whatever ladder blocks were pulled.
    ladder_blob = blob[LADDER_OFF:min(data_len, LADDER_OFF + LADDER_BYTES)]
    ladder = parse_ladder_blob(ladder_blob) if ladder_blob else []
    ladder, stale_ladder = current_session(ladder, live_gen)
    if stale_ladder:
        if live_gen is None:
            print("  generation unavailable; %d record(s) fail-closed "
                  "(not proven stale)" % len(stale_ladder))
            raw_valid = [r for r in stale_ladder if r["valid"]]
            if raw_valid:
                print("  raw CRC-valid records (generation not attributed):")
                for r in raw_valid[-6:]:
                    print("    seq=%d tag=%d t=%dms inflight=%d gen=%s" %
                          (r["seq"], r["tag"], r["t_ms"], r["inflight"],
                           "%08x" % r["boot_gen"]
                           if r["boot_gen"] is not None else "-"))
        else:
            print("  %d record(s) from an older boot generation ignored" %
                  len(stale_ladder))
    if not ladder:
        print("  empty: either the build predates the partition ladder, or the")
        print("         pull stopped before 20 MiB (use dd count=5200)")
    else:
        n_torn = len([r for r in ladder if r["torn"] and not r["legacy"]])
        n_legacy = len([r for r in ladder if r["legacy"]])
        print("  %d records: %d valid v2, %d torn v2, %d legacy v1" %
              (len(ladder),
               len([r for r in ladder if r["valid"]]), n_torn, n_legacy))
        for r in ladder[-12:]:
            shown = (("j=%d mask=0x%02x" % (r["arg"] >> 8, r["arg"] & 0xff))
                     if r["tag"] == 20 else r["arg"])
            print("  seq=%-5d t=%7dms %-14s arg=%-24s inflight=%-3d %s" %
                  (r["seq"], r["t_ms"], BBL_TAGS.get(r["tag"], "?"),
                   shown, r["inflight"],
                   "LEGACY" if r["legacy"] else
                   ("ok" if r["valid"] else "TORN/checksum mismatch")))
        verdict, why = storage_verdict(ladder)
        verdicts.append(("storage", verdict, why))
        # PS_HOLD no longer produces a ladder record; see the dedicated
        # printk-based check after this section.
        valid = [r for r in ladder if r["valid"] and not r["legacy"]]
        if valid:
            last = valid[-1]
            name = BBL_TAGS.get(last["tag"], "?")
            if name.endswith("WRITE-IN"):
                verdicts.append(("previous dump died", "BLOCK WRITE",
                                 "stuck in %s of seq %d" % (name, last["seq"])))
            elif name.endswith("COLLECT"):
                verdicts.append(("previous dump died", "COLLECT",
                                 "died after %s" % name))
            elif name.endswith("write-out"):
                verdicts.append(("previous dump died", "AFTER WRITE",
                                 "last step %s, thread gone before the next" % name))
        elif n_torn:
            verdicts.append(("previous dump died", "TORN",
                             "newest v2 ladder record is half written"))

    # The restart notifier no longer submits a ladder record (atomic-context
    # bio allocation is unsafe).  The kernel-side marker is a pr_emerg line,
    # and is only durable if a later snapshot captured it.
    pshold_lines = grep(
        [ln for ln in current_text.split("\n") if ln.strip()],
        r"alioth: PS_HOLD deasserted by kernel", 2)
    if pshold_lines:
        verdicts.append(("PS_HOLD writer", "KERNEL",
                         "printk marker only; durable only if a later "
                         "snapshot captured it"))
    else:
        verdicts.append(("PS_HOLD writer", "UNKNOWN",
                         "no tag-24 record (removed) and no printk in this "
                         "snapshot; secure side or uncaptured marker"))

    section("5  hang cpu=N -- per-CPU lines from a valid hang record")
    cpu_lines = []
    if valid_hang:
        newest = valid_hang[-1]
        cpu_lines = [ln for ln in
                     newest["body"].decode("utf-8", "replace").splitlines()
                     if re.match(r"^cpu\d+ ", ln)]
    if cpu_lines:
        # Symbolised PCs come from the DDR replay text (%pS); the partition
        # record uses %px (a raw address), so cross-reference by CPU number.
        syms = {}
        for h in grep(lines, r"alioth: hang cpu=", 20):
            m = re.search(r"hang cpu=(\d+).*pc=(\S+)", h)
            if m:
                syms[int(m.group(1))] = m.group(2)
        for ln in cpu_lines:
            print("  " + ln.strip()[:150])
            m = re.match(r"^cpu(\d+) ", ln)
            sym = syms.get(int(m.group(1)), "")
            if any(k in sym for k in ("scm", "smc", "psci", "el3")):
                verdicts.append(("hang class", "EL3", "pc=%s" % sym))
            elif any(k in sym for k in ("spin", "lock")):
                verdicts.append(("hang class", "SPINLOCK", "pc=%s" % sym))
            elif any(k in sym for k in ("schedule", "switch_to")):
                verdicts.append(("hang class", "SLEEPING", "pc=%s" % sym))
    else:
        # Old dumps have no CRC-checked partition record: fall back to the
        # kernel's own DDR replay lines, but do not claim validation.
        hits = grep(lines, r"alioth: hang cpu=", 20)
        if not hits:
            print("  missing: opt 0100 off, or this dump predates bc7370766")
        else:
            print("  legacy text lines only (no CRC-valid hang record):")
            for h in hits:
                print("  " + h.strip())
            for pc in grep(lines, r"alioth: hang cpu=.*pc=[^ ]+"):
                sym = re.search(r"pc=(\S+)", pc).group(1)
                if any(k in sym for k in ("scm", "smc", "psci", "el3")):
                    verdicts.append(("hang class", "EL3", "pc=%s" % sym))
                elif any(k in sym for k in ("spin", "lock")):
                    verdicts.append(("hang class", "SPINLOCK", "pc=%s" % sym))
                elif any(k in sym for k in ("schedule", "switch_to")):
                    verdicts.append(("hang class", "SLEEPING", "pc=%s" % sym))

    section("6  mark -- which SMC was in flight")
    hits = grep(lines, r"alioth: mark", 40)
    if not hits:
        print("  missing: this dump predates d4ba12aa9")
    else:
        for h in hits[:12]:
            m = re.search(r"mark (open )?cpu=(\d+) tag=(\d+) arg=([0-9a-f]+)", h)
            if m:
                name = MARK_TAGS.get(int(m.group(3)), "tag %s" % m.group(3))
                where = "OPEN " if m.group(1) else ""
                print("  %scpu=%s %-9s arg=0x%x" %
                      (where, m.group(2), name, int(m.group(4), 16)))
            else:
                print("  " + h.strip())
        if any("mark open" in h for h in hits):
            verdicts.append(("EL3 never returned", "YES",
                             "newest breadcrumb is an ENTER"))

    recap = grep(lines, r"alioth: hang recap")
    if recap:
        print("  " + recap[0].strip())

    section("7  pstore -- last printk that survives without any thread")
    if grep(lines, r"alioth: ramoops console"):
        print("  ramoops console registered: read /sys/fs/pstore/console-ramoops-0")
    else:
        print("  no ramoops line: this dump predates 97d329cae")

    section("version")
    versions = sorted({m.group(0) for m in
                       (re.search(r"6\.1\.193-g[0-9a-f]+", ln) for ln in raw) if m})
    for v in versions:
        print("  " + v)
    if len(versions) > 1:
        print("  MORE THAN ONE KERNEL IN THE WINDOW: stale slots, "
              "read sections 1-6 with care")

    section("tail (live slot only, byte order)")
    live_text = blob[:LIVE_BYTES].split(b"\x00", 1)[0].decode("utf-8", "replace")
    live_lines = [ln for ln in live_text.split("\n") if ln.strip()]
    tail_lines = [ln for ln in live_lines if ln.strip()][-nlines:]
    for ln in tail_lines:
        print("  " + ln.strip()[:150])

    section("summary")
    for what, verdict, why in verdicts:
        print("  %-22s %-14s %s" % (what, verdict, why))
    if not verdicts:
        print("  nothing decidable -- this dump predates the instrumentation")
    return 0


def seal_text(seal):
    if not seal["present"]:
        return "legacy absent (no seal in this slot)"
    gen = seal.get("boot_gen")
    return ("%s len=%s crc=%s%s (%s)" %
            ("SEAL OK" if seal["ok"] else "MISMATCH",
             seal["declared_len"],
             "%08x" % seal["crc"] if seal["crc"] is not None else "?",
             " gen=%08x" % gen if gen is not None else "",
             seal["reason"]))


if __name__ == "__main__":
    sys.exit(main())
