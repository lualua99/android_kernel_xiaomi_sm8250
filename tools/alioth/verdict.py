#!/usr/bin/env python3
"""Turn one alioth minidump into a verdict.

usage: verdict.py <md.bin> [--expect-sha g98bdf424b] [--expect-dtb HEX]
                  [--lines N]

The dump is the "oops" partition written by gate 49: the first 2MiB hold one
bootlog snapshot, the remaining slots hold the "late" snapshots.  Gate 49
rewrites the same ring on every loop iteration, so one dump carries many
identical copies of the same lines; every count below is therefore taken from
a content deduplicated view (raw counts are printed in parentheses next to it).

Sections:
  version gate  -- kernel variant (g<sha>) and the round/t/dtb stamp.  A dump
                   that fails the gate is old residue and is thrown away
                   (exit code 2), nothing below it is trustworthy.
  criteria      -- one line per check, with counts or the first raw line.
  conclusion    -- the three questions of this round (kgsl up? display
                   regressed? where did composer stop?) as PASS/FAIL/UNKNOWN,
                   each with the evidence it was decided on.

Kernel lines and the vendor-userspace lines relayed through logw() both end up
in the same ring, so the parser works on raw bytes: no external tools, no
third party modules.  Byte order, not timestamp order, is the order of events
here (the log timestamps are not monotonic).
"""
import argparse
import re
import sys

MAIN_BYTES = 2 * 1024 * 1024

# kmsg lines carry "<level>[time]"; console-formatted text-tail lines carry
# only "[time]".  Accept both: the tail is a separate, valuable copy of the
# last console-eligible printk and must not be dropped here.
TS_RE = re.compile(r'^(?:<\d+>)?\[\s*[0-9]+\.[0-9]+\]\s*')
KLOG_RE = re.compile(r'^(?:<\d+>\[|==== |\[\s*[0-9]+\.[0-9]+\])')

HDR_RE = re.compile(r'^==== alioth bootlog ====(?P<kv>.*)$')
KV_RE = re.compile(r'(\w+)=(\S+)')
LATE_RE = re.compile(r'^==== late (?P<n>\d+) (?P<what>start|done) t=(?P<t>\d+)s'
                     r'(?: dtb=(?P<dtb>[0-9a-fA-F]+))?')

LOGD_RE = re.compile(r'logw\s+(?P<comm>[A-Za-z0-9_.@-]+):\s*(?P<rest>.*)$')

TASK_RE = re.compile(r'alioth: task (?P<comm>\S+) pid=(?P<pid>-?\d+)'
                     r'(?: tgid=(?P<tgid>-?\d+))? state=(?P<state>-?\d+)')
PROBE_RE = re.compile(r'alioth: kgsl probe (?P<stage>\S+) ret=(?P<ret>-?\d+)')

VERSION_RE = re.compile(r'Linux version (?P<ver>\S+)')
SHA_RE = re.compile(r'-g(?P<sha>[0-9a-f]{6,40})\b')
RET_RE = re.compile(r'ret=(-?\d+)')
HAL_RE = re.compile(r'Registered (?P<hal>[A-Za-z0-9_.]+@[0-9.]+::[A-Za-z0-9_]+'
                    r'(?:/[A-Za-z0-9_.]+)?)')
START_RE = re.compile(r'(?<![A-Za-z])StartServices')

OPT_LINE_RE = re.compile(r'alioth: opt=0x(?P<opt>[0-9a-fA-F]+) '
                         r'gate=(?P<gate>-?\d+)')

# Firmware loader logs every candidate path it tries; the /vendor/firmware_mnt
# candidate fails with -13 even when another fw_path loads the image.  Only
# the final load result matters.
FW_CANDIDATE_RE = re.compile(
    r'loading /vendor/firmware_mnt/image/.* failed with error -13\b')

# Runtime GPU failures get their own "gpu draw" conclusion instead of making
# the probe/open "kgsl up" verdict fail.
DRAW_FAIL_RE = re.compile(
    r'(MISC: GPU hang detected|gpu fault ctx|gpu fault rb|gpu timeout ctx|'
    r'Timed out waiting for HFI response|Failed to set GPU perf|'
    r'GPU BW scaling failure|GPU clk freq set failure|SMMU is stalled)')

# The five HALs composer-service declares in its VINTF manifest.  None of them
# appears until HWCSession::Init returns, so this is the composer scoreboard.
COMPOSER_HALS = [
    ('vendor.qti.hardware.display.composer@3.0::', 'QtiComposer'),
    ('android.hardware.graphics.composer@2.4::', 'IComposer'),
    ('vendor.display.config@2.0::', 'IDisplayConfig'),
    ('vendor.display.color@1.5::', 'IColor'),
    ('vendor.display.postproc@1.0::', 'IPostproc'),
]

# logd tag of composer-service; AGENTS.md 5.3: "SDM 自己的行带 SDM|".
SDM_MARK = 'SDM|'


def clip(text, n=200):
    """One-line, length limited rendering."""
    text = text.rstrip()
    if len(text) > n:
        text = text[:n] + '...'
    return text


def split_logw(line):
    """Split a relayed userspace log line into (comm, tag, message).

    logw() writes "logw <comm>: |junk|junk|junk|junkTAG|message|" where the
    leading pipe fields are logd's per-message bookkeeping.  They differ
    between gate-49 snapshots, so they are dropped before comparing lines; the
    tag is glued to their tail and is only recovered on demand (see
    SDM_MARK / "HidlServiceManagement|").
    """
    m = LOGD_RE.search(line)
    if not m:
        return None
    rest = m.group('rest').rstrip()
    parts = rest.split('|')
    if len(parts) >= 4 and rest.endswith('|'):
        return m.group('comm'), parts[-3], parts[-2]
    if '|' in rest:
        # Message without the closing pipe (ring cut, or a payload that
        # carries an embedded '|'): everything after the last pipe is text.
        tag = parts[-2] if len(parts) >= 2 else None
        return m.group('comm'), tag, rest.rsplit('|', 1)[1]
    return m.group('comm'), None, rest


def pretty(line, n=200):
    """Readable one-liner: "<ts> <tag/comm>: <message>", logd junk removed."""
    ts = ''
    m = TS_RE.match(line)
    if m:
        ts = m.group(0).strip()
    body = line[m.end():] if m else line
    lp = split_logw(body)
    if lp:
        comm, _tag, msg = lp
        if SDM_MARK in line:
            comm = 'SDM'
        elif 'HidlServiceManagement|' in line:
            comm = 'hwservicemgr'
        body = f'{comm}: {msg}'
    return clip((ts + ' ' + body).strip() if ts else body, n)


def dedupe_key(line):
    """Snapshot independent identity of a log line.

    Drops the kmsg timestamp prefix and logd's junk fields, so the same
    message recorded by twenty loop iterations collapses to one entry.
    """
    s = TS_RE.sub('', line).rstrip()
    lp = split_logw(s)
    if lp:
        return f'logw {lp[0]}: {lp[2]}'
    return s


def load(path):
    with open(path, 'rb') as f:
        data = f.read()
    text = data.decode('latin-1')
    raw = [ln.replace('\x00', '').rstrip() for ln in text.split('\n')]
    raw = [ln for ln in raw if ln]
    log = [ln for ln in raw if KLOG_RE.match(ln)]
    seen = set()
    uniq = []
    for ln in log:
        key = dedupe_key(ln)
        if key in seen:
            continue
        seen.add(key)
        uniq.append(ln)
    return data, raw, log, uniq


class View:
    """A deduplicated log plus the raw log, for counts and samples."""

    def __init__(self, raw, uniq):
        self.raw = raw
        self.uniq = uniq

    def match(self, needle, uniq=None):
        src = self.uniq if uniq is None else uniq
        return [ln for ln in src if needle in ln]

    def counts(self, needle):
        return len(self.match(needle)), len(self.match(needle, self.raw))

    def fail(self, needle, ret=0):
        """Lines with `needle` whose ret= field is not `ret`."""
        out = []
        for ln in self.match(needle):
            m = RET_RE.search(ln)
            if m and int(m.group(1)) != ret:
                out.append(ln)
        return out


def state_name(v):
    """Decode a task_struct::__state value for the report."""
    base = {0: 'R', 1: 'S', 2: 'D', 4: 'T', 8: 't', 0x40: 'P', 0x80: 'X'}
    flags = [(0x100, 'wakekill'), (0x200, 'waking'), (0x400, 'noload'),
             (0x800, 'new'), (0x1000, 'freezable')]
    name = base.get(v & 0xff, '?')
    extra = [n for bit, n in flags if v & bit]
    return name + ('+' + '+'.join(extra) if extra else '')


def gate_section(args, data, raw, log, uniq):
    """Version/DT gate.  Returns (ok, report_lines)."""
    out = []
    ok = True
    late = data[MAIN_BYTES:]
    out.append(f"file      {args.md}  {len(data)} B "
               f"(main {min(len(data), MAIN_BYTES) // 1024} KiB + late "
               f"{len(late) // 1024} KiB)")

    # --- kernel variant ---------------------------------------------------
    ver = None
    for ln in log:
        m = VERSION_RE.search(ln)
        if m:
            ver = m.group('ver')
            break
    sha = SHA_RE.search(ver).group('sha') if ver and SHA_RE.search(ver) else None
    if not ver:
        ok = False
        out.append("kernel    NO 'Linux version' LINE -> not a kernel dump")
    elif not sha:
        out.append(f"kernel    {ver}  variant g<sha>: none in the version string")
    else:
        note = ''
        if args.expect_sha:
            want = args.expect_sha.strip()
            if want[:1].lower() == 'g':
                want = want[1:]
            if sha == want:
                note = f"expect g{want}  PASS"
            elif sha.startswith(want) or want.startswith(sha):
                note = f"expect g{want}  PASS (prefix match)"
            else:
                ok = False
                note = f"expect g{want}  FAIL"
        out.append(f"kernel    {ver}  variant g{sha}  {note}".rstrip())

    # --- bootlog header: round/t/dtb, gate/opt when present ---------------
    hdr = None
    for ln in log:
        m = HDR_RE.match(ln)
        if m:
            hdr = dict(KV_RE.findall(m.group('kv')))
            break
    if not hdr:
        ok = False
        out.append("bootlog   NO '==== alioth bootlog ====' HEADER -> "
                   "not a gate-49 dump")
    else:
        dtb = hdr.get('dtb')
        note = ''
        if args.expect_dtb:
            want = args.expect_dtb.strip().lower()
            if want.startswith('0x'):
                want = want[2:]
            got = (dtb or '').lower()
            if not got:
                ok = False
                note = f"expect {want}  FAIL (no dtb= in header)"
            elif got.lstrip('0') == want.lstrip('0'):
                note = f"expect {want}  PASS"
            else:
                ok = False
                note = f"expect {want}  FAIL"
        out.append(f"bootlog   round={hdr.get('round', '?')} "
                   f"t={hdr.get('t', '?')} dtb={dtb or '?'} "
                   f"gate={hdr.get('gate', '-')} opt={hdr.get('opt', '-')}  "
                   f"{note}".rstrip())

    # The bootlog_init() line records the same gate/opt inside the log body,
    # so a dump can be told apart from one of another packaging even when the
    # header was overwritten by an older round.
    for ln in log:
        m = OPT_LINE_RE.search(ln)
        if m:
            out.append(f"opt line  gate={m.group('gate')} "
                       f"opt=0x{int(m.group('opt'), 16):04x}  "
                       f"(from the log body)")
            break

    # --- late snapshots: the real end of the log -------------------------
    blocks = [m.groupdict() for ln in log
              for m in [LATE_RE.match(ln)] if m]
    starts = [b for b in blocks if b['what'] == 'start']
    if blocks:
        last = blocks[-1]
        out.append(f"late      {len(starts)} snapshots, last marker "
                   f"'late {last['n']} {last['what']} t={last['t']}s "
                   f"dtb={last['dtb'] or '?'}'")
    else:
        out.append("late      no late region (main 2MiB only) -> truncated dump")

    out.append(f"lines     {len(raw)} non-empty, {len(log)} kernel-log, "
               f"{len(uniq)} after content dedupe (gate-49 snapshots collapse)")
    return ok, out


def kgsl_bad_lines(v):
    """kgsl lines that look like a probe/open failure.

    Excluded on purpose:
      - nommu band-out ("vendor SMMU register API unavailable"): expected
        state of this port (AGENTS 4.7);
      - "open-stage gpu-fault": a normal open-stage probe name;
      - firmware candidate-path -13 lines: request_firmware() logs each
        fw_path candidate and the image may load from another path;
      - runtime draw/hang lines: reported by the separate "gpu draw" row;
      - DIAG diagnostic snapshots (including "DIAG fault regs" and
        "idle-timeout=..." in "DIAG kgsl no-slumber"): informational.
    """
    noise = re.compile(r'(fail|error|timeout|fault|denied|unavailab|crash)',
                       re.I)
    out = []
    for ln in v.match('kgsl'):
        key = dedupe_key(ln)
        if 'DIAG ' in key:
            continue
        # The identity CB deliberately falls back to bypass when 6.1's
        # io-pgtable rejects the 1:1 map; that is reported separately and
        # is not a kgsl probe/open failure (the fallback can still open).
        if 'gpu identity' in key or 'aop mbox retry failed' in key:
            continue
        if 'SMMU register API unavailable' in key:
            continue
        if 'open-stage gpu-fault' in key:
            continue
        if FW_CANDIDATE_RE.search(key):
            continue
        if DRAW_FAIL_RE.search(key):
            continue
        if noise.search(key):
            out.append(ln)
    return out


def kgsl_firmware_candidate_lines(v):
    """Failed candidate firmware paths (not fatal by themselves)."""
    return [ln for ln in v.match('kgsl')
            if FW_CANDIDATE_RE.search(dedupe_key(ln))]


def kgsl_draw_fail_lines(v):
    """Runtime GPU hang/fault/timeout lines, most specific first."""
    out = []
    for pat in ('MISC: GPU hang detected', 'gpu fault ctx', 'gpu timeout ctx',
                'Timed out waiting for HFI response', 'Failed to set GPU perf',
                'GPU BW scaling failure', 'GPU clk freq set failure',
                'SMMU is stalled'):
        out.extend(v.match(pat))
    return out


def kgsl_probe_stages(v):
    """(stage, ret) of every "alioth: kgsl probe <stage> ret=<n>" line."""
    stages = []
    for ln in v.match('alioth: kgsl probe'):
        m = PROBE_RE.search(ln)
        if m:
            stages.append((m.group('stage'), int(m.group('ret'))))
    return stages


def kgsl_device_section(v, n):
    out = []
    dev, dev_raw = v.counts('kgsl-3d0')
    opens, opens_raw = v.counts('alioth: kgsl open')
    probes, probes_raw = v.counts('alioth: kgsl probe')
    smmu, smmu_raw = v.counts('SMMU register API unavailable')
    out.append(f"kgsl device   : kgsl-3d0 lines {dev} (raw {dev_raw}) | "
               f"alioth: kgsl probe {probes} (raw {probes_raw}) | "
               f"'SMMU register API unavailable' {smmu} (raw {smmu_raw})")
    stages = kgsl_probe_stages(v)
    if stages:
        # adreno.c walks these in order and returns on the first failure, so
        # the last stage seen is where the driver got to.
        trace = ' '.join(f"{s}={r}" for s, r in stages)
        out.append(f"                probe stages: {trace}")
    ident = v.match('gpu identity')
    if ident:
        out.append(f"                gpu identity lines {len(ident)}:")
        for ln in ident[-2:]:
            out.append(f"                {pretty(ln)}")
    aop = v.match('aop mbox retry failed')
    if aop:
        out.append(f"                AOP mailbox retry lines {len(aop)}")
    ib = v.match('DIAG fault ib')
    if ib:
        out.append(f"                fault IB dump lines {len(ib)}")
    for ln in v.match('kgsl-3d0')[:3]:
        out.append(f"                {pretty(ln)}")
    for ln in v.match('SMMU register API unavailable')[:2]:
        out.append(f"                nommu band-out: {pretty(ln)}")
    skip = v.match('vendor kgsl skipped by alioth.opt')
    if skip:
        out.append(f"                ALIOTH_OPT_NO_KGSL set: {pretty(skip[0])}")
    bad = kgsl_bad_lines(v)
    if bad:
        out.append(f"                kgsl error-ish lines {len(bad)}:")
        for ln in bad[:n]:
            out.append(f"                {pretty(ln)}")
    fw_cand = kgsl_firmware_candidate_lines(v)
    if fw_cand:
        out.append(f"                firmware candidate-path warnings "
                   f"{len(fw_cand)} (not counted as failures)")

    if not (dev or opens or probes):
        out.append("                no kgsl trace at all (image predates the "
                   "vendor GPU driver, or the GPU node is still disabled)")
    return out


def display_section(v, n):
    out = []
    seeded, seeded_raw = v.counts('fbdev seeded with vendor logo')
    begin, begin_raw = v.counts('commit begin')
    end, end_raw = v.counts('commit end')
    ppdone, ppdone_raw = v.counts('pp_done')
    bad = v.fail('commit end')
    pair = 'paired' if begin and begin == end else 'NOT PAIRED'
    out.append(f"display       : fbdev seeded {seeded} (raw {seeded_raw}) | "
               f"commit begin {begin} (raw {begin_raw}) / end {end} "
               f"(raw {end_raw}) -> {pair} | end ret!=0 {len(bad)} | "
               f"pp_done {ppdone} (raw {ppdone_raw})")
    for ln in v.match('fbdev seeded with vendor logo')[:1]:
        out.append(f"                {pretty(ln)}")
    for ln in v.match('commit begin')[:2]:
        out.append(f"                {pretty(ln)}")
    for ln in v.match('commit end')[:2]:
        out.append(f"                {pretty(ln)}")
    for ln in bad[:n]:
        out.append(f"                FAILED commit: {pretty(ln)}")
    for ln in v.match('pp_done')[:2]:
        out.append(f"                {pretty(ln)}")
    if not (begin or end or ppdone):
        out.append("                no DRM commit lines at all")
    return out


def kgsl_interact_section(v, n):
    out = []
    opens = v.match('alioth: kgsl open')
    ioctls = v.match('alioth: kgsl ioctl')
    closes = v.match('alioth: kgsl close')
    failed = [ln for ln in ioctls if RET_RE.search(ln)
              and int(RET_RE.search(ln).group(1)) != 0]
    out.append(f"kgsl interact : alioth: kgsl open {len(opens)} | "
               f"ioctl {len(ioctls)} (ret!=0 {len(failed)}) | "
               f"close {len(closes)}")
    # Every open is shown (a boot has a handful), every failure is shown; the
    # 40 line cap is only a guard against a client failing in a tight loop.
    cap = 40
    for ln in opens[:cap]:
        out.append(f"                open  {pretty(ln)}")
    if len(opens) > cap:
        out.append(f"                ... {len(opens) - cap} more open")
    for ln in ioctls[:12]:
        out.append(f"                ioctl {pretty(ln)}")
    rest_fail = [x for x in failed if x not in ioctls[:12]]
    for ln in rest_fail[:cap]:
        out.append(f"                ioctl(ret!=0) {pretty(ln)}")
    if len(rest_fail) > cap:
        out.append(f"                ... {len(rest_fail) - cap} more ret!=0 ioctl")
    if not opens and not ioctls:
        out.append("                no 'alioth: kgsl' lines: nothing opened "
                   "/dev/kgsl-3d0 yet")
    return out


def task_section(v, n):
    out = []
    tasks = []
    for ln in v.uniq:
        m = TASK_RE.search(ln)
        if m:
            tasks.append(m.groupdict())
    nodisp, nodisp_raw = v.counts('alioth: no display task')
    dumps, dumps_raw = v.counts('alioth: task dump t=')
    out.append(f"task stacks   : alioth: task {len(tasks)} | task dumps {dumps} "
               f"(raw {dumps_raw}) | 'no display task' {nodisp} "
               f"(raw {nodisp_raw})")
    groups = {}
    for t in tasks:
        key = int(t['tgid'] if t['tgid'] is not None else t['pid'])
        g = groups.setdefault(key, {'pids': set(), 'comms': set(),
                                    'states': set()})
        g['pids'].add(int(t['pid']))
        g['comms'].add(t['comm'])
        g['states'].add(int(t['state']))
    if groups:
        out.append(f"                {len(groups)} tgid group(s):")
    for tgid in sorted(groups):
        g = groups[tgid]
        comms = ','.join(sorted(g['comms']))
        states = ', '.join(f"{s} ({state_name(s)})" for s in sorted(g['states']))
        out.append(f"                tgid={tgid} threads={len(g['pids'])} "
                   f"comm={comms} state={states}")
    if not tasks:
        out.append("                no 'alioth: task' lines: the task dumper "
                   "never sampled composer (probe missed, or NO_TASKS is set)")
    return out


def composer_section(v, n):
    out = []
    start = [ln for ln in v.uniq if START_RE.search(ln)]
    start_raw = [ln for ln in v.raw if START_RE.search(ln)]
    start_sdm = [ln for ln in start if SDM_MARK in ln]
    cfg, cfg_raw = v.counts('display.config')
    retry, retry_raw = v.counts('Trying again for')
    sfwait, sfwait_raw = v.counts('Waited one second for SurfaceFlinger')
    sdms = v.match(SDM_MARK)

    hals = {}
    hal_raw = 0
    for ln in v.uniq:
        m = HAL_RE.search(ln)
        if m:
            hals[m.group('hal')] = hals.get(m.group('hal'), 0) + 1
    for ln in v.raw:
        if HAL_RE.search(ln):
            hal_raw += 1
    missing = [short for prefix, short in COMPOSER_HALS
               if not [h for h in hals if h.startswith(prefix)]]
    out.append(f"composer      : HALs registered "
               f"{len(COMPOSER_HALS) - len(missing)}/{len(COMPOSER_HALS)}"
               + (f" (missing {','.join(missing)})" if missing else ''))
    out.append(f"                StartServices {len(start)} (raw "
               f"{len(start_raw)}, SDM-scoped {len(start_sdm)}) | "
               f"Registered(HAL) distinct {len(hals)} (raw hits {hal_raw})")
    out.append(f"                display.config {cfg} (raw {cfg_raw}) | "
               f"getService retries 'Trying again for' {retry} "
               f"(raw {retry_raw}) | 'Waited one second for "
               f"SurfaceFlinger' {sfwait} (raw {sfwait_raw})")
    for ln in start_sdm[:2]:
        out.append(f"                StartServices (SDM): {pretty(ln)}")
    if not start_sdm:
        out.append("                no composer (SDM) StartServices line")
    for ln in v.match('Registered vendor.qti.hardware.display.allocator')[:1]:
        out.append(f"                {pretty(ln)}")
    for ln in v.match('display.config')[:2]:
        out.append(f"                {pretty(ln)}")
    for ln in v.match('Waited one second for SurfaceFlinger')[:1]:
        out.append(f"                {pretty(ln)}")
    maxdisp, maxdisp_raw = v.counts('GetMaxDisplaysSupported')
    out.append(f"                GetMaxDisplaysSupported {maxdisp} "
               f"(raw {maxdisp_raw})")
    # Successor of GetMaxDisplaysSupported in HWCSession::Init.  When the
    # capabilities blob carries "display type=primary" this line appears and
    # the five HAL registrations follow right behind it.
    created, created_raw = v.counts('Created primary display')
    out.append(f"                Created primary display {created} "
               f"(raw {created_raw})")
    if sdms:
        out.append(f"                first/last composer (SDM) line:")
        out.append(f"                  {pretty(sdms[0])}")
        if len(sdms) > 1:
            out.append(f"                  {pretty(sdms[-1])}")
    else:
        out.append("                no composer (SDM) lines: composer never "
                   "ran or its logw() relay never landed in the ring")
    return out, hals, missing, sdms


def conclusion(v, hals, missing, sdms):
    out = []

    # 1) kgsl up?
    open_ok = [ln for ln in v.match('alioth: kgsl open')
               if RET_RE.search(ln) and int(RET_RE.search(ln).group(1)) == 0]
    probes, _ = v.counts('alioth: kgsl probe')
    smmu, _ = v.counts('SMMU register API unavailable')
    stages = kgsl_probe_stages(v)
    failed_stage = [s for s in stages if s[1] != 0]
    skipped = v.match('vendor kgsl skipped by alioth.opt') or \
        [s for s in stages if s[0] == 'opt-skip']
    bad = kgsl_bad_lines(v)
    if skipped:
        out.append(("1. kgsl up      ", 'FAIL',
                    "deliberately skipped: ALIOTH_OPT_NO_KGSL (bit0) is set in "
                    "this image"))
    elif bad:
        out.append(("1. kgsl up      ", 'FAIL',
                    f"{len(bad)} kgsl error line(s), first: "
                    f"{pretty(bad[0], 120)}"))
    elif failed_stage:
        # adreno_probe() returns on the first failure, so that one is the
        # stage the driver stopped at.
        stage, ret = failed_stage[0]
        out.append(("1. kgsl up      ", 'FAIL',
                    f"probe stopped at stage '{stage}' ret={ret} "
                    f"(stages seen: {' '.join(s for s, _ in stages)})"))
    elif open_ok:
        out.append(("1. kgsl up      ", 'PASS',
                    f"a client opened /dev/kgsl-3d0 ({pretty(open_ok[0], 100)})"
                    + (", nommu band-out present (expected, 4.7)" if smmu
                       else "")))
    elif stages and stages[-1][1] == 0:
        out.append(("1. kgsl up      ", 'PASS',
                    f"probe reached '{stages[-1][0]}' ret=0 (driver bound), "
                    f"nothing opened the node yet"
                    + (", nommu band-out present (expected, 4.7)" if smmu
                       else "")))
    elif probes:
        out.append(("1. kgsl up      ", 'UNKNOWN',
                    f"{probes} probe trace line(s) but no successful stage"))
    else:
        out.append(("1. kgsl up      ", 'UNKNOWN',
                    "no kgsl evidence in this dump (GPU node disabled, or the "
                    "image predates the vendor driver)"))

    # 2) display regression?
    seeded, _ = v.counts('fbdev seeded with vendor logo')
    begin, _ = v.counts('commit begin')
    end, _ = v.counts('commit end')
    ppdone, _ = v.counts('pp_done')
    badend = v.fail('commit end')
    if badend:
        out.append(("2. display      ", 'FAIL',
                    f"commit end ret!=0: {pretty(badend[0], 120)}"))
    elif seeded and begin and begin == end and ppdone:
        out.append(("2. display      ", 'PASS',
                    f"logo seeded, commit begin/end {begin}/{end} paired, "
                    f"pp_done {ppdone}"))
    elif seeded and not (begin or ppdone):
        out.append(("2. display      ", 'FAIL',
                    "logo seeded but no commit/pp_done: the panel never "
                    "flipped"))
    elif not seeded:
        out.append(("2. display      ", 'FAIL',
                    "'fbdev seeded with vendor logo' missing: the logo seed "
                    "regressed, or ALIOTH_OPT_NO_SPLASH is set"))
    else:
        out.append(("2. display      ", 'UNKNOWN',
                    f"seeded {seeded}, begin/end {begin}/{end}, pp_done "
                    f"{ppdone}: incomplete commit pairing"))

    # 3) where did composer stop?
    sfwait, sfwait_raw = v.counts('Waited one second for SurfaceFlinger')
    if len(missing) < len(COMPOSER_HALS):
        out.append(("3. composer     ", 'PASS',
                    f"{len(COMPOSER_HALS) - len(missing)}/"
                    f"{len(COMPOSER_HALS)} HALs registered "
                    f"(missing {','.join(missing) or 'none'}), "
                    f"SF wait {sfwait}"))
    elif sdms:
        out.append(("3. composer     ", 'FAIL',
                    f"0/{len(COMPOSER_HALS)} HALs registered, last composer "
                    f"line '{pretty(sdms[-1], 90)}', SF still waiting "
                    f"({sfwait_raw} retries)"))
    elif sfwait:
        out.append(("3. composer     ", 'FAIL',
                    "SF waited for display.config but composer printed nothing"))
    else:
        out.append(("3. composer     ", 'UNKNOWN',
                    "no composer and no SF lines in this dump"))

    # 4) did the GPU execute a draw?
    draw = kgsl_draw_fail_lines(v)
    if draw:
        first = draw[0]
        for pat in ('MISC: GPU hang detected', 'gpu fault ctx',
                    'gpu timeout ctx', 'Timed out waiting for HFI response',
                    'Failed to set GPU perf', 'GPU BW scaling failure',
                    'GPU clk freq set failure', 'SMMU is stalled'):
            m = v.match(pat)
            if m:
                first = m[0]
                break
        out.append(("4. gpu draw     ", 'FAIL',
                    f"{len(draw)} draw/fault line(s), first: "
                    f"{pretty(first, 160)}"))
    elif open_ok:
        out.append(("4. gpu draw     ", 'UNKNOWN',
                    "kgsl open succeeded; no GPU hang/fault marker in this "
                    "dump (no positive draw-completion marker exists; "
                    "UNKNOWN is not PASS)"))
    else:
        out.append(("4. gpu draw     ", 'UNKNOWN',
                    "no successful kgsl open; draw not evaluated"))
    return out


def main():
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter,
        description='Verdict for one alioth minidump (gate 49 ring).',
        epilog='Counts are content deduplicated (gate 49 rewrites the same '
               'ring every second); the raw count is shown in parentheses. '
               'Exit codes: 0 ok, 2 version/DT gate failed, 1 input error.')
    ap.add_argument('md', help='minidump file, 2MiB main + late region')
    ap.add_argument('--expect-sha', metavar='g98bdf424b',
                    help='expected kernel variant; mismatch -> exit 2 '
                         '(a g prefix is optional)')
    ap.add_argument('--expect-dtb', metavar='HEX',
                    help='expected dtb stamp from the bootlog header; '
                         'mismatch -> exit 2')
    ap.add_argument('--lines', type=int, default=12, metavar='N',
                    help='sample lines per criterion (default 12; 0 = none)')
    args = ap.parse_args()
    if args.lines < 0:
        ap.error('--lines must be >= 0')

    try:
        data, raw, log, uniq = load(args.md)
    except OSError as exc:
        print(f"cannot read {args.md}: {exc}")
        return 1

    ok, gate = gate_section(args, data, raw, log, uniq)
    v = View(raw, uniq)
    n = args.lines

    rows = []
    rows += kgsl_device_section(v, n)
    rows += display_section(v, n)
    rows += kgsl_interact_section(v, n)
    rows += task_section(v, n)
    comp, hals, missing, sdms = composer_section(v, n)
    rows += comp

    print('===== version gate =====')
    for ln in gate:
        print('  ' + ln)
    print('===== criteria =====')
    for ln in rows:
        print('  ' + ln)
    print('===== conclusion =====')
    for name, state, ev in conclusion(v, hals, missing, sdms):
        print(f"  {name} : {state}")
        print(f"                    -> {ev}")
    if not ok:
        print('gate FAILED: old residue, the conclusions above are not for the '
              'image you just flashed')
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
