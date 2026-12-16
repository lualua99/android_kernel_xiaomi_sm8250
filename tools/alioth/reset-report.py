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

Sections, in the order the notes say to read them:

  1  bb boot=N          does DDR survive the reset at all?  (N > 1 = yes)
  2  pureason / pon     what the *previous* power-off looked like
  3  wdt regs           is the APSS watchdog armed, and did it bite (sts & 1)
  4  bbl                which step of the previous dump died
  5  hang cpu=N         where each CPU stopped (EL3 / spinlock / sleeping)
  6  mark               which SMC was in flight ("mark open" = EL3 never returned)
  7  pstore hint        whether /sys/fs/pstore should hold the last printk
  *  tail               last real timestamp and the last few lines
"""

import re
import sys

TS = re.compile(r"^<[0-9]>\[\s*([0-9]+\.[0-9]{6})\]")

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
    16: "TA-ENTER",   # qseecom: arg = (img_len << 32) | fnv1a(name)
    17: "TA-EXIT",    # qseecom: arg = return code
    20: "HB-IN",      # heartbeat reached the beat; arg = live CPU mask
    21: "HB-OUT",     # ... and printk returned; arg = beat number
    22: "NO-PAYLOAD", # opt NO_PAYLOAD: snapshot write skipped; arg = its length
    23: "PAYLOAD-FAIL", # gave up at block (arg >> 32), errno (low 32 bits)
    24: "PS_HOLD",     # msm-poweroff: kernel took the PS_HOLD path; arg = caller
}

# enum alioth_mark_tag, include/linux/alioth_probe.h
MARK_TAGS = {1: "SMC_ENTER", 2: "SMC_EXIT", 3: "TA_ENTER", 4: "TA_EXIT"}

# qpnp_poff_reason[], vendor drivers/input/misc/qpnp-power-on.c
# qpnp_poff_reason[], as the in-tree driver prints it
# (drivers/soc/qcom/alioth_pon_reason.c, copied from vendor qpnp-power-on.c).
POFF = {
    0: "SOFT (software)", 1: "PS_HOLD (MSM controlled shutdown)",
    2: "PMIC_WD (PMIC watchdog)", 3: "GP1 (keypad reset 1)",
    4: "GP2 (keypad reset 2)", 5: "KPDPWR_AND_RESIN", 6: "RESIN_N",
    7: "KPDPWR_N (long press)", 8: "N/A", 9: "N/A", 10: "N/A",
    11: "CHARGER", 12: "TFT (thermal)", 13: "UVLO (undervoltage)",
    14: "OTST3 (overtemp)", 15: "STAGE3",
}

# RESTART_EVENT_*, vendor arch/arm64/include/asm/bootinfo.h
RESTART = {0x10000: "WDOG", 0x20000: "KPANIC", 0x40000: "NORMAL", 0x80000: "OTHER"}
POWERUP = {0: "HWRST", 1: "SMPL", 2: "RTC", 3: "DC_CHG", 4: "USB_CHG",
           5: "PON1", 6: "CABLE", 7: "KPD", 8: "WARMRST", 9: "LPK"}


LIVE_SLOT = 2 * 1024 * 1024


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


# The write ladder lives on the block device, right after the 20 MiB window
# (drivers/soc/qcom/alioth_bootlog.c, ALIOTH_LADDER_*): 64 self-contained 4 KiB
# records, {magic, seq, tag, sum, t_ms, arg, inflight, spare, pad}.
#
# "inflight" is the number of partition writes that were submitted and had
# not completed when the record was made.  It is the only direct evidence
# about the storage: when it grows monotonically, the block layer stopped
# answering, and the log that looks frozen is only a snapshot that cannot be
# written any more.
LADDER_OFF = 20 * 1024 * 1024
LADDER_SLOTS = 64
TAIL_OFF = LADDER_OFF + LADDER_SLOTS * 4096
TAIL_SLOTS = 8
HANGP_OFF = TAIL_OFF + TAIL_SLOTS * 4096
HANGP_SLOTS = 8
LADDER_MAGIC = 0x4C444144


def read_ladder(path):
    recs = []
    try:
        with open(path, "rb") as f:
            f.seek(LADDER_OFF)
            blob = f.read(LADDER_SLOTS * 4096)
    except OSError:
        return recs
    for i in range(LADDER_SLOTS):
        blk = blob[i * 4096:(i + 1) * 4096]
        if len(blk) < 32:
            continue
        magic, seq, tag, chk, t_ms, arg =             int.from_bytes(blk[0:4], "little"), int.from_bytes(blk[4:8], "little"), \
            int.from_bytes(blk[8:12], "little"), int.from_bytes(blk[12:16], "little"), \
            int.from_bytes(blk[16:24], "little"), int.from_bytes(blk[24:32], "little")
        inflight = int.from_bytes(blk[32:36], "little")
        if magic != LADDER_MAGIC:
            continue
        want = ~((seq ^ tag ^ (arg & 0xFFFFFFFF) ^ ((arg >> 32) & 0xFFFFFFFF)) & 0xFFFFFFFF) & 0xFFFFFFFF
        if chk != want:
            recs.append((seq, tag, t_ms, arg, False, inflight))
        else:
            recs.append((seq, tag, t_ms, arg, True, inflight))
    recs.sort()
    return recs


def section(title):
    print(f"\n== {title} ==")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    nlines = 8
    if "--lines" in sys.argv:
        nlines = int(sys.argv[sys.argv.index("--lines") + 1])

    raw = lines_of(path)
    lines = dedupe(raw)
    print(f"file {path}: {len(raw)} non-empty lines, {len(lines)} after dedupe")
    print(f"last kernel timestamp: {last_ts(raw):.6f}s")

    verdicts = []

    section("0b pmic sdam -- the only black box that survives the reset")
    hits = grep(lines, r"alioth: pmic sdam (.*)")
    if not hits:
        print("  missing: this dump predates 720c0d22f (SDAM black box)")
    else:
        for h in hits[-3:]:
            m = re.search(r"alioth: pmic sdam (.*)", h)
            print(f"  {m.group(1)}")
            beat = re.search(r"last beat=(\d+) jiffies=(\d+) mask=([0-9a-f]+)", m.group(1))
            if beat:
                b, j, mask = int(beat.group(1)), int(beat.group(2)), beat.group(3)
                print(f"  -> the previous boot's heartbeat stopped after {b} beats"
                      f" ({b * 250} ms), jiffies={j}, live CPUs=0x{mask}")
                if int(mask, 16) != 0xff:
                    print("     (a CPU was already missing from the tick mask)")
                verdicts.append(("last heartbeat", "MEASURED",
                                 f"{b} beats ~ {b * 250} ms, mask=0x{mask}"))

    section("0c text tail -- the last 8 KiB of printk, four times a second")
    best = None
    try:
        with open(path, "rb") as f:
            f.seek(TAIL_OFF)
            blob = f.read(8 * 4096)
        for i in range(8):
            rec = blob[i * 4096:(i + 1) * 4096]
            if not rec.startswith(b"==== tail"):
                continue
            head = rec.split(b"\n", 1)[0].decode("utf-8", "replace")
            m = re.search(r"t=(\d+)ms", head)
            if not m:
                continue
            if best is None or int(m.group(1)) > best[0]:
                best = (int(m.group(1)), head, rec)
    except OSError:
        pass
    if best is None:
        print("  missing: this dump predates the text black box")
    else:
        print(f"  newest record: {best[1]}")
        body = best[2].split(b"\n", 1)[1].decode("utf-8", "replace")
        # Do not clobber `lines`: every section from 1 onward greps the whole
        # deduped dump (pureason / poff / wdt regs / ladder / hang samples),
        # while the tail body is only the last 8 KiB of printk.
        tail_lines = [l for l in body.splitlines() if l.strip()]
        for line in tail_lines[-18:]:
            print(f"    {line}")
        verdicts.append(("last printk", "MEASURED", f"tail recorded at {best[0]} ms"))

    section("1  bb boot=N -- does DDR survive the reset?")
    hits = grep(lines, r"alioth: bb boot=(\d+)")
    if not hits:
        print("  missing: this dump predates a2a4d01fa (boot counter)")
        verdicts.append(("DDR survives", "UNKNOWN", "no boot counter in this build"))
    else:
        boots = max(int(re.search(r"boot=(\d+)", h).group(1)) for h in hits)
        print(f"  {hits[0].strip()}")
        if boots > 1:
            verdicts.append(("DDR survives", "YES", f"boot counter reached {boots}"))
        else:
            verdicts.append(("DDR survives", "NO", "counter is 1 on every boot"))

    section("2  previous power-off (pureason / PMIC POFF_REASON1)")
    hits = grep(lines, r"alioth: pureason=([0-9a-fx]+)")
    if hits:
        val = re.search(r"pureason=([0-9a-fx]+)", hits[0]).group(1)
        restart, bits = decode_pureason(val)
        print(f"  pureason={val} -> restart={restart}, powerup bits={bits or 'none'}")
        print("  (sticky history: not evidence of who reset *this* time)")
    else:
        print("  missing")
    hits = grep(lines, r"alioth: pon poff1=0x([0-9a-f]+)")
    if hits:
        for h in hits[:4]:
            m = re.search(r"poff1=0x([0-9a-f]+)", h)
            # POFF_REASON1 is a bitmap, not an index: vendor
            # qpnp-power-on.c:2229 does ffs(poff_sts) - 1.  0x1=SOFT,
            # 0x2=PS_HOLD, 0x4=PMIC_WD.  Parsing the raw value as a decimal
            # index (and in base 10!) made 0x2 read as PMIC_WD.
            poff_raw = int(m.group(1), 16)
            idx = poff_raw.bit_length() - 1 if poff_raw else 0
            print(f"  {h.strip()}")
            print(f"     -> POFF_REASON1 bit{idx} (raw 0x{poff_raw:x}): {POFF.get(idx, 'unknown')}")
            if poff_raw:
                verdicts.append(("last power-off", "INFO", POFF.get(idx, f"index {idx}")))
    else:
        print("  missing: no qpnp-power-on / alioth_pon_reason in this build")

    section("3  APSS watchdog (needs alioth.opt=0080)")
    hits = grep(lines, r"alioth: wdt regs")
    if hits:
        print(f"  {hits[-1].strip()}")
        m = re.search(r"en=([0-9a-f]+).*sts=([0-9a-f]+)", hits[-1])
        if m:
            en, sts = int(m.group(1), 16), int(m.group(2), 16)
            if sts & 1:
                verdicts.append(("APSS watchdog bite", "YES", "WDT0_STS.bit0 latched"))
            else:
                verdicts.append(("APSS watchdog bite", "NO", f"STS={sts:#x}"))
            print(f"  armed={en & 1} bite_latched={sts & 1}")
    else:
        print("  missing: opt 0080 off, or this dump predates f99ac60e3")

    section("3b TZ diagnostic area (the secure side's own log)")
    hits = grep(lines, r"alioth: tzlog: diag magic")
    if not hits:
        print("  missing: this build has no CONFIG_ALIOTH_TZ_LOG "
              "(or the node did not probe)")
    else:
        print(f"  {hits[0].strip()}")
        for h in grep(lines, r"alioth: tzlog: offsets")[:1]:
            print(f"  {h.strip()}")
        # TZ's own reset table: reset type + counter per CPU.
        rst = grep(lines, r"alioth: tzlog: reset cpu=")
        for h in rst:
            print(f"  {h.strip()}")
        if rst:
            types = sorted(set(re.findall(r"type=0x([0-9a-f]+)", "\n".join(rst))))
            verdicts.append(("TZ reset types", ",".join(types),
                             "from TZ's own reset table"))
        else:
            verdicts.append(("TZ reset types", "NONE",
                             "TZ did not report a reset table"))
        # The log text itself: this is the answer to "what did the secure
        # side say before it pulled PS_HOLD".
        text = [ln for ln in lines if "alioth: tzlog: " in ln
                and "diag magic" not in ln and "offsets" not in ln
                and "reset cpu=" not in ln and "ring head" not in ln]
        if text:
            print(f"  TZ log lines: {len(text)}")
            for ln in text[-12:]:
                print("    " + ln.strip()[:160])
            verdicts.append(("TZ log", "PRESENT", f"{len(text)} lines"))
        else:
            print("  TZ log lines: none (TZ wrote nothing new)")
            verdicts.append(("TZ log", "EMPTY", "TZ wrote nothing new"))
        for h in grep(lines, r"alioth: tzlog: ring wrapped")[:1]:
            print(f"  {h.strip()}")

    section("3c hang samples (per-CPU state, survives the reset)")
    try:
        with open(path, "rb") as f:
            f.seek(HANGP_OFF)
            blob = f.read(HANGP_SLOTS * 4096)
    except OSError:
        blob = b""
    rounds = []
    for i in range(HANGP_SLOTS):
        rec = blob[i * 4096:(i + 1) * 4096]
        if not rec.startswith(b"==== hang"):
            continue
        head = rec.split(b"\n", 1)[0].decode("utf-8", "replace")
        m = re.search(r"t=(\d+)ms seq=(\d+)", head)
        if m:
            rounds.append((int(m.group(2)), int(m.group(1)), rec))
    if not rounds:
        print("  missing: opt 0100 off, or no sampling round was published")
    else:
        rounds.sort()
        print(f"  {len(rounds)} round(s) published; newest:")
        for seq, t_ms, rec in rounds[-2:]:
            body = rec.decode("utf-8", "replace")
            for line in body.splitlines():
                if line.strip():
                    print("    " + line[:150])
        verdicts.append(("hang samples", "PRESENT",
                         f"{len(rounds)} rounds, newest seq={rounds[-1][0]} "
                         f"t={rounds[-1][1]}ms"))

    section("4  bbl -- which step of the previous dump died")
    hits = grep(lines, r"alioth: bbl recap|alioth: bbl +\d+ tag=", 80)
    if not hits:
        print("  missing: this dump predates 5abe98913 / bc7370766")
    else:
        recap = [h for h in hits if "recap" in h]
        if recap:
            print(f"  {recap[0].strip()}")
        marks = []
        for h in hits:
            m = re.search(r"bbl +\d+ tag=(\d+) arg=(\d+) t=(\d+)ms", h)
            if m:
                marks.append((int(m.group(1)), int(m.group(2)), int(m.group(3))))
        for tag, arg, t in marks[-12:]:
            print(f"  t={t:>6}ms tag={tag:<2} {BBL_TAGS.get(tag, '?'):<14} arg={arg}")
        if marks:
            last_tag = marks[-1][0]
            if last_tag in (3, 7):
                verdicts.append(("previous dump died", "FOUND", "block write never returned"))
            elif last_tag in (1, 5):
                verdicts.append(("previous dump died", "FOUND", "died before collecting kmsg"))
            elif last_tag in (4, 8):
                verdicts.append(("previous dump died", "FOUND", "after a successful write"))
            else:
                verdicts.append(("previous dump died", "FOUND", f"last tag {BBL_TAGS.get(last_tag)}"))

    section("4b write ladder on the minidump partition (20 MiB + 64 KiB)")
    ladder = read_ladder(path)
    if not ladder:
        print("  empty: either the build predates the partition ladder, or the")
        print("         pull stopped at 20 MiB (use dd count=5136)")
    else:
        for seq, tag, t_ms, arg, ok, infl in ladder[-12:]:
            # HB-IN packs (jiffies << 8) | live-CPU mask: print the useful half
            shown = f"j={arg >> 8} mask=0x{arg & 0xff:02x}" if tag == 20 else arg
            print(f"  seq={seq:<5} t={t_ms:>7}ms {BBL_TAGS.get(tag, '?'):<14} "
                  f"arg={shown:<24} inflight={infl:<3} "
                  f"{'ok' if ok else 'TORN/checksum mismatch'}")
        # The storage verdict: a growing "inflight" means the block layer
        # stopped completing writes.  A frozen log is then a snapshot that
        # cannot be written any more, not a printk that stopped.
        infl = [r[5] for r in ladder]
        if infl and max(infl) > 2:
            verdicts.append(("storage", "STALLED",
                             "inflight grew to %d (first %d, last %d) between "
                             "%dms and %dms" % (max(infl), infl[0], infl[-1],
                                               ladder[0][2], ladder[-1][2])))
        elif infl:
            verdicts.append(("storage", "ANSWERED",
                             "inflight stayed at %d" % infl[-1]))
        pshold = [r for r in ladder if r[1] == 24 and r[4]]
        if pshold:
            verdicts.append(("PS_HOLD writer", "KERNEL",
                             f"ladder seq={pshold[-1][0]} t={pshold[-1][2]}ms "
                             f"caller=0x{pshold[-1][3]:x}"))
        else:
            verdicts.append(("PS_HOLD writer", "NOT OBSERVED",
                             "no tag-24 record (secure side, or build predates probe)"))
        seq, tag, t_ms, arg, ok, infl = ladder[-1]
        name = BBL_TAGS.get(tag, "?")
        if not ok:
            verdicts.append(("previous dump died", "TORN",
                             f"newest ladder record {name} is half written"))
        elif name.endswith("WRITE-IN"):
            verdicts.append(("previous dump died", "BLOCK WRITE",
                             f"stuck in {name} of seq {seq}"))
        elif name.endswith("COLLECT"):
            verdicts.append(("previous dump died", "COLLECT",
                             f"died after {name}"))
        elif name.endswith("write-out"):
            verdicts.append(("previous dump died", "AFTER WRITE",
                             f"last step {name}, thread gone before the next"))

    section("5  hang cpu=N -- where each CPU stopped (needs alioth.opt=0100)")
    hits = grep(lines, r"alioth: hang cpu=", 20)
    if not hits:
        print("  missing: opt 0100 off, or this dump predates bc7370766")
    else:
        for h in hits:
            print(f"  {h.strip()}")
        for pc in grep(lines, r"alioth: hang cpu=.*pc=[^ ]+"):
            sym = re.search(r"pc=(\S+)", pc).group(1)
            if "scm" in sym or "smc" in sym or "psci" in sym or "el3" in sym:
                verdicts.append(("hang class", "EL3", f"pc={sym}"))
            elif "spin" in sym or "lock" in sym:
                verdicts.append(("hang class", "SPINLOCK", f"pc={sym}"))
            elif "schedule" in sym or "switch_to" in sym:
                verdicts.append(("hang class", "SLEEPING", f"pc={sym}"))

    section("6  mark -- which SMC was in flight")
    hits = grep(lines, r"alioth: mark", 40)
    if not hits:
        print("  missing: this dump predates d4ba12aa9")
    else:
        for h in hits[:12]:
            m = re.search(r"mark (open )?cpu=(\d+) tag=(\d+) arg=([0-9a-f]+)", h)
            if m:
                name = MARK_TAGS.get(int(m.group(3)), f"tag {m.group(3)}")
                where = "OPEN " if m.group(1) else ""
                print(f"  {where}cpu={m.group(2)} {name:<9} arg=0x{int(m.group(4), 16):x}")
            else:
                print(f"  {h.strip()}")
        if any("mark open" in h for h in hits):
            verdicts.append(("EL3 never returned", "YES", "newest breadcrumb is an ENTER"))

    recap = grep(lines, r"alioth: hang recap")
    if recap:
        print(f"  {recap[0].strip()}")

    section("7  pstore -- last printk that survives without any thread")
    if grep(lines, r"alioth: ramoops console"):
        print("  ramoops console registered: read /sys/fs/pstore/console-ramoops-0")
    else:
        print("  no ramoops line: this dump predates 97d329cae")

    section("version")
    versions = sorted({m.group(0) for m in
                       (re.search(r"6\.1\.193-g[0-9a-f]+", ln) for ln in raw) if m})
    for v in versions:
        print(f"  {v}")
    if len(versions) > 1:
        print("  MORE THAN ONE KERNEL IN THE WINDOW: stale slots, read section 1-6 with care")

    section("tail (live slot only, byte order)")
    live = lines_of(path, LIVE_SLOT)
    tail = [ln for ln in live if ln.strip()][-nlines:]
    for ln in tail:
        print("  " + ln.strip()[:150])

    section("summary")
    for what, verdict, why in verdicts:
        print(f"  {what:<22} {verdict:<8} {why}")
    if not verdicts:
        print("  nothing decidable -- this dump predates the instrumentation")
    return 0


if __name__ == "__main__":
    sys.exit(main())
