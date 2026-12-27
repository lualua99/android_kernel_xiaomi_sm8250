#!/usr/bin/env python3
"""Host fixtures for reset-report.py (stdlib unittest, no dump file needed).

Run: python3 -m unittest test_reset_report.py -v
"""

import contextlib
import importlib.util
import io
import os
import re
import struct
import sys
import tempfile
import unittest
import unittest.mock
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "reset_report", os.path.join(HERE, "reset-report.py"))
mr = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(mr)


# ---------------------------------------------------------------------------
# Builders for synthetic dump records.  These mirror the kernel structs in
# drivers/soc/qcom/alioth_bootlog.c.
# ---------------------------------------------------------------------------

def ladder_record(seq, tag, t_ms, arg, inflight, *, crc_ok=True, legacy=False,
                  ver=2, hdr=None, boot_gen=0):
    rec = bytearray(mr.BLOCK)
    if hdr is None:
        hdr = mr.V2_HDR_LEN
    if legacy:
        # v1: magic u32, seq u32, tag u32, sum u32, t u64, arg u64, inflight u32
        struct.pack_into("<IIIIQQII", rec, 0, mr.V1_MAGIC, seq, tag, 0,
                         t_ms, arg, inflight, 0)
        want = (~((seq ^ tag ^ (arg & 0xFFFFFFFF) ^
                   ((arg >> 32) & 0xFFFFFFFF)) & 0xFFFFFFFF)) & 0xFFFFFFFF
        struct.pack_into("<I", rec, 12, 0 if crc_ok else want ^ 0xFFFFFFFF)
        return bytes(rec)
    # v2 current layout: magic, ver, hdr_len, boot_gen, seq, tag, <pad>,
    # t_ms, arg, inflight, crc (the C struct has a 4-byte hole after tag on
    # arm64; hdr_len = 48, CRC covers bytes 0..43).
    if hdr == mr.V2_HDR_LEN:
        struct.pack_into("<IHHIII", rec, 0, mr.V2_MAGIC, ver, hdr,
                         boot_gen, seq, tag)
        struct.pack_into("<QQII", rec, 24, t_ms, arg, inflight, 0)
        crc = zlib.crc32(rec[:mr.V2_CRC_END])
        if not crc_ok:
            crc ^= 0xFFFFFFFF
        struct.pack_into("<I", rec, 44, crc)
        return bytes(rec)
    # packed/legacy layouts used by the legacy tests only
    struct.pack_into("<IHHIIIQQII", rec, 0, mr.V2_MAGIC, ver, hdr, boot_gen,
                     seq, tag, t_ms, arg, inflight, 0)
    crc = zlib.crc32(rec[:40])
    if not crc_ok:
        crc ^= 0xFFFFFFFF
    struct.pack_into("<I", rec, 40, crc)
    return bytes(rec)


def hang_record(seq, t_ms, body_lines, *, crc_ok=True, legacy=False,
                miss=0, cpus=8, boot_gen=0):
    body = ("\n".join(body_lines) + "\n").encode() if body_lines else b""
    if legacy:
        head = ("==== hang t=%dms seq=%d miss=0x%x cpus=%d ====\n" %
                (t_ms, seq, miss, cpus)).encode()
        return (head + body).ljust(mr.BLOCK, b"\x00")
    crc = zlib.crc32(struct.pack("<IIQIII", boot_gen, seq, t_ms, miss,
                                 cpus, len(body)) + body)
    if not crc_ok:
        crc ^= 0xFFFFFFFF
    head = ("==== hang v2 t=%dms seq=%d boot=%08x miss=0x%x cpus=%d "
            "len=%d crc=%08x ====\n" %
            (t_ms, seq, boot_gen, miss, cpus, len(body), crc)).encode()
    return (head + body).ljust(mr.BLOCK, b"\x00")


def tail_record(t_ms, why, body="kernel still running\n"):
    head = ("==== tail t=%dms %s ====\n" % (t_ms, why)).encode()
    return (head + body.encode()).ljust(mr.BLOCK, b"\x00")


def sealed_slot(text, gen=0):
    crc = zlib.crc32(struct.pack("<I", gen), zlib.crc32(text))
    trailer = ("==== snap len=%010d crc=%08x gen=%08x ====\n" %
               (len(text), crc, gen)).encode()
    return text + trailer


def put(blob, off, data):
    blob[off:off + len(data)] = data


def set_ladder(blob, records):
    for i, rec in enumerate(records[:mr.LADDER_SLOTS]):
        put(blob, mr.LADDER_OFF + i * mr.BLOCK, rec)


def set_hang(blob, records):
    for i, rec in enumerate(records[:mr.HANG_SLOTS]):
        put(blob, mr.HANG_OFF + i * mr.BLOCK, rec)


def set_tail(blob, records):
    for i, rec in enumerate(records[:mr.TAIL_SLOTS]):
        put(blob, mr.TAIL_OFF + i * mr.BLOCK, rec)


def base_text(seq=2):
    return ("<4>[%012.6f] alioth: bb boot=%d\n"
            "<4>[%012.6f] alioth: pureason=0x10000\n"
            "<4>[%012.6f] alioth: hb %d j=10 tick=ff inflight=0 wret=0 drops=0\n"
            % (1.5, seq, 1.6, 1.7, 3)).encode()


# ---------------------------------------------------------------------------

class TestCRC(unittest.TestCase):
    def test_zlib_vector(self):
        self.assertEqual(zlib.crc32(b"123456789"), 0xCBF43926)

    def test_kernel_nonfinal_vector(self):
        # alioth_crc32() = crc32_le(~0, data, len) ^ ~0 == zlib.crc32().
        # The un-finalised accumulator before the last XOR is the complement.
        self.assertEqual(zlib.crc32(b"123456789") ^ 0xFFFFFFFF, 0x340BC6D9)


class TestLayout(unittest.TestCase):
    def test_constants(self):
        self.assertEqual(mr.LAYOUT_BYTES, 5200 * 4096)
        self.assertEqual(mr.DATA_BYTES, 5184 * 4096)
        self.assertEqual(mr.LADDER_BYTES, 64 * 4096)
        self.assertEqual(mr.TAIL_BYTES, 8 * 4096)
        self.assertEqual(mr.HANG_BYTES, 8 * 4096)
        self.assertEqual(mr.LIVE_BYTES, 2 * 1024 * 1024)
        self.assertEqual(mr.LATE_SLOTS, 9)

    def test_region_map_complete(self):
        m = mr.region_map(mr.LAYOUT_BYTES)
        self.assertFalse(m["truncated"])
        self.assertEqual(m["blocks"], 5200)
        self.assertEqual(m["live"], "present")
        self.assertEqual(m["late"], ["present"] * 9)
        self.assertEqual(m["ladder"], "present")
        self.assertEqual(m["tail"], "present")
        self.assertEqual(m["hang"], "present")

    def test_region_map_truncated(self):
        m = mr.region_map(mr.DUMP_WINDOW + 100)
        self.assertTrue(m["truncated"])
        self.assertEqual(m["live"], "present")
        self.assertEqual(m["late"], ["present"] * 9)
        self.assertEqual(m["ladder"], "partial")
        self.assertEqual(m["tail"], "missing")
        self.assertEqual(m["hang"], "missing")


class TestLadder(unittest.TestCase):
    def test_v2_fields_and_crc(self):
        rec = ladder_record(7, 20, 1234, (99 << 8) | 0xFF, 3)
        out = mr.parse_ladder_blob(rec + bytes(mr.BLOCK) * 63)
        self.assertEqual(len(out), 1)
        r = out[0]
        self.assertTrue(r["valid"])
        self.assertFalse(r["torn"])
        self.assertFalse(r["legacy"])
        self.assertEqual((r["seq"], r["tag"], r["t_ms"], r["inflight"]),
                         (7, 20, 1234, 3))
        self.assertEqual(r["arg"], (99 << 8) | 0xFF)

    def test_torn_crc_excluded_from_storage(self):
        recs = [ladder_record(i, 20, i * 500, i, i, crc_ok=False)
                for i in range(1, 5)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        self.assertTrue(all(r["torn"] and not r["valid"] for r in out))
        self.assertEqual(mr.storage_verdict(out)[0], "UNKNOWN")

    def test_storage_stalled(self):
        recs = [ladder_record(i, 20, 1000 * i, i, i) for i in range(1, 5)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        verdict, why = mr.storage_verdict(out)
        self.assertEqual(verdict, "STALLED")
        self.assertIn("inflight 1->4", why)

    def test_storage_no_stall(self):
        recs = [ladder_record(i, 21, 1000 * i, i, 0) for i in range(1, 5)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        verdict, why = mr.storage_verdict(out)
        self.assertEqual(verdict, "NO STALL SEEN")
        self.assertNotIn("normal", why.lower())

    def test_storage_unknown_too_few(self):
        recs = [ladder_record(i, 20, 1000 * i, i, i) for i in range(1, 3)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        self.assertEqual(mr.storage_verdict(out)[0], "UNKNOWN")

    def test_storage_unknown_short_span(self):
        recs = [ladder_record(i, 20, 100 * i, i, i) for i in range(1, 5)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        verdict, why = mr.storage_verdict(out)
        self.assertEqual(verdict, "UNKNOWN")
        self.assertIn("span", why)

    def test_storage_single_last_outstanding_is_not_stalled(self):
        recs = [ladder_record(1, 20, 1000, 0, 0),
                ladder_record(2, 20, 1500, 0, 0),
                ladder_record(3, 20, 2100, 0, 1)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        verdict, why = mr.storage_verdict(out)
        self.assertEqual(verdict, "UNKNOWN")
        self.assertIn("0->1", why)

    def test_storage_two_requests_at_last_point_is_unknown(self):
        recs = [ladder_record(1, 20, 1000, 0, 0),
                ladder_record(2, 20, 1500, 0, 0),
                ladder_record(3, 20, 2100, 0, 2)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        verdict, why = mr.storage_verdict(out)
        self.assertEqual(verdict, "UNKNOWN")
        self.assertIn("not sustained", why)

    def test_storage_nonmonotonic_trend_is_unknown(self):
        vals = [(1000, 0), (1500, 1), (2000, 0), (2500, 2)]
        recs = [ladder_record(i, 20, t, 0, n)
                for i, (t, n) in enumerate(vals, 1)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        verdict, why = mr.storage_verdict(out)
        self.assertEqual(verdict, "UNKNOWN")
        self.assertIn("not monotonic", why)

    def test_legacy_never_drives_storage(self):
        recs = [ladder_record(i, 20, 1000 * i, i, i, legacy=True)
                for i in range(1, 5)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        self.assertTrue(all(r["legacy"] and not r["valid"] for r in out))
        self.assertEqual(mr.storage_verdict(out)[0], "UNKNOWN")

    def test_dedupe_and_sort(self):
        # Slot order deliberately scrambled and seq 3 written twice.
        recs = [ladder_record(5, 21, 5000, 0, 0), ladder_record(3, 20, 3000, 0, 0),
                ladder_record(9, 21, 9000, 0, 0), ladder_record(3, 20, 3000, 0, 0)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        self.assertEqual([r["seq"] for r in out], [3, 5, 9])

    def test_stage_tags_present(self):
        for tag, name in ((25, "HB-PRINTK"), (26, "HB-SDAM"),
                          (27, "HB-TAIL"), (28, "HB-TZ")):
            self.assertEqual(mr.BBL_TAGS[tag], name)

    def test_current_session_filters_old_generation(self):
        recs = [ladder_record(i, 20, 1000 * i, i, i, boot_gen=1)
                for i in range(1, 4)]
        recs += [ladder_record(i + 10, 20, 1000 * i, i, i, boot_gen=2)
                 for i in range(1, 4)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        current, stale = mr.current_session(out, expected_gen=2)
        self.assertEqual([r["boot_gen"] for r in current], [2, 2, 2])
        self.assertEqual([r["boot_gen"] for r in stale], [1, 1, 1])
        self.assertEqual(mr.storage_verdict(current)[0], "STALLED")

    def test_storage_uses_time_order_not_seq_order(self):
        # seq allocation is concurrent: give later timestamps lower seq.
        recs = [ladder_record(30, 20, 1000, 0, 3),
                ladder_record(20, 20, 2000, 0, 2),
                ladder_record(10, 20, 3000, 0, 1)]
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        # Sorted by seq the 1,2,3 inflight looks like growth (STALLED);
        # sorted by time it is 3,2,1, i.e. no growth.  The verdict must
        # follow time order.
        self.assertEqual(mr.storage_verdict(out)[0], "NO STALL SEEN")
        # Same timestamps carry no ordering information at all.
        same = [ladder_record(i, 20, 1000, 0, i) for i in range(1, 4)]
        out2 = mr.parse_ladder_blob(b"".join(same) +
                                    bytes(mr.BLOCK) * (64 - len(same)))
        self.assertEqual(mr.storage_verdict(out2)[0], "UNKNOWN")

    def test_current_session_nonmonotonic_generation(self):
        # Repro: previous boot's gen is numerically larger than this one's.
        old = [ladder_record(i, 20, 1000 * i, i, i, boot_gen=0xF0000000)
               for i in range(1, 4)]
        new = [ladder_record(i + 10, 20, 1000 * i, i, i, boot_gen=1)
               for i in range(1, 4)]
        recs = old + new
        out = mr.parse_ladder_blob(b"".join(recs) +
                                   bytes(mr.BLOCK) * (64 - len(recs)))
        current, stale = mr.current_session(out, expected_gen=1)
        self.assertEqual([r["boot_gen"] for r in current], [1, 1, 1])
        self.assertEqual([r["boot_gen"] for r in stale],
                         [0xF0000000] * 3)
        # Without an authoritative generation we must not guess.
        none, _ = mr.current_session(out)
        self.assertEqual(none, [])

    def test_generation_is_covered_by_crc(self):
        rec = bytearray(ladder_record(1, 20, 1000, 0, 0, boot_gen=7))
        struct.pack_into("<I", rec, 8, 8)   # relabel without recomputing CRC
        out = mr.parse_ladder_blob(bytes(rec) + bytes(mr.BLOCK) * 63)
        self.assertEqual(len(out), 1)
        self.assertFalse(out[0]["valid"])
        self.assertTrue(out[0]["torn"])

    def test_old_v2_layout_is_legacy_not_evidence(self):
        rec = ladder_record(1, 20, 1000, 0, 0, hdr=40, boot_gen=0)
        out = mr.parse_ladder_blob(rec + bytes(mr.BLOCK) * 63)
        self.assertEqual(len(out), 1)
        self.assertTrue(out[0]["legacy"])
        self.assertEqual(mr.storage_verdict(out)[0], "UNKNOWN")


class TestSeal(unittest.TestCase):
    def test_good(self):
        s = mr.parse_snap_seal(sealed_slot(base_text()))
        self.assertTrue(s["present"])
        self.assertTrue(s["ok"])
        self.assertEqual(s["reason"], "ok")

    def test_bad_crc(self):
        sealed = bytearray(sealed_slot(base_text()))
        sealed[-27:-19] = b"deadbeef"  # overwrite the 8 crc hex digits
        s = mr.parse_snap_seal(bytes(sealed))
        self.assertTrue(s["present"])
        self.assertFalse(s["ok"])
        self.assertIn("MISMATCH", mr.seal_text(s))

    def test_len_mismatch(self):
        text = base_text()
        crc = zlib.crc32(text)
        trailer = ("==== snap len=%010d crc=%08x ====\n" %
                   (len(text) + 5, crc)).encode()
        s = mr.parse_snap_seal(text + trailer)
        self.assertFalse(s["ok"])
        self.assertIn("trailer offset", s["reason"])

    def test_legacy_absent(self):
        s = mr.parse_snap_seal(base_text())
        self.assertFalse(s["present"])
        self.assertIn("legacy absent", mr.seal_text(s))

    def test_long_then_short_snapshot(self):
        # Regression: a 1.5 MiB snapshot is followed by a shorter 1.2 MiB one.
        # The old trailer at 1.5 MiB is still self-consistent in length but
        # its CRC no longer covers the bytes overwritten by the short write.
        # The parser must ignore it and accept the new, valid seal.
        old = sealed_slot(b"A" * (1500 * 1024))
        new = sealed_slot(b"B" * (1200 * 1024))
        blob = bytearray(old)
        blob[:len(new)] = new
        s = mr.parse_snap_seal(bytes(blob))
        self.assertTrue(s["ok"], s["reason"])
        self.assertEqual(s["declared_len"], 1200 * 1024)
        self.assertEqual(s["crc"],
                         zlib.crc32(struct.pack("<I", 0),
                                    zlib.crc32(b"B" * (1200 * 1024))))

    def test_seal_carries_generation(self):
        s = mr.parse_snap_seal(sealed_slot(base_text(), gen=0x1234abcd))
        self.assertTrue(s["ok"])
        self.assertEqual(s["boot_gen"], 0x1234abcd)

    def test_seal_generation_bitflip_invalidates(self):
        sealed = bytearray(sealed_slot(base_text(), gen=1))
        # gen is the last 8 hex digits before the trailing " ====\n".
        sealed[-14:-6] = b"00000002"
        s = mr.parse_snap_seal(bytes(sealed))
        self.assertFalse(s["ok"])
        self.assertEqual(s["boot_gen"], 2)


class TestHangTail(unittest.TestCase):
    def test_hang_v2_valid_body(self):
        rec = hang_record(4, 2000, ["cpu0 ack=3 pc=0x1 lr=0x2"])
        out = mr.parse_hang_blob(rec + bytes(mr.BLOCK) * 7)
        self.assertEqual(len(out), 1)
        self.assertTrue(out[0]["valid"])
        self.assertIn(b"cpu0 ack=3", out[0]["body"])

    def test_hang_bad_crc_suppresses_body(self):
        rec = hang_record(4, 2000, ["cpu0 ack=3 pc=0x1"], crc_ok=False)
        out = mr.parse_hang_blob(rec + bytes(mr.BLOCK) * 7)
        self.assertEqual(len(out), 1)
        self.assertFalse(out[0]["valid"])
        self.assertEqual(out[0]["body"], b"")

    def test_hang_stale_and_duplicate_not_output(self):
        old = hang_record(4, 1000, ["cpu4 stale ack=1"])
        new = hang_record(9, 2000, ["cpu0 ack=3 pc=0x1"])
        out = mr.parse_hang_blob(new + old + bytes(mr.BLOCK) * 6)
        # Every unique seq is kept and sorted; the report prints only the
        # newest, so a stale round never reaches the console output.
        self.assertEqual([r["seq"] for r in out], [4, 9])
        self.assertEqual(out[-1]["seq"], 9)
        self.assertNotIn(b"stale", out[-1]["body"])

    def test_hang_legacy_kept_but_not_valid(self):
        rec = hang_record(1, 500, ["cpu0 ack=1"], legacy=True)
        out = mr.parse_hang_blob(rec + bytes(mr.BLOCK) * 7)
        self.assertEqual(len(out), 1)
        self.assertTrue(out[0]["legacy"])
        self.assertFalse(out[0]["valid"])

    def test_hang_boot_generation_filter(self):
        old = hang_record(1, 500, ["cpu0 stale"], boot_gen=1)
        new = hang_record(2, 600, ["cpu0 current"], boot_gen=2)
        out = mr.parse_hang_blob(new + old + bytes(mr.BLOCK) * 6)
        self.assertEqual([r["boot_gen"] for r in out], [1, 2])
        current, stale = mr.current_session(out, expected_gen=2)
        self.assertEqual([r["boot_gen"] for r in current], [2])
        self.assertIn(b"current", current[0]["body"])
        self.assertEqual([r["boot_gen"] for r in stale], [1])

    def test_hang_header_bitflip_invalidates(self):
        rec = hang_record(4, 2000, ["cpu0 ack=1 pc=0x1"])
        flipped = rec.replace(b"seq=4 ", b"seq=9 ", 1)
        out = mr.parse_hang_blob(flipped + bytes(mr.BLOCK) * 7)
        self.assertEqual(len(out), 1)
        self.assertFalse(out[0]["valid"])
        self.assertEqual(out[0]["body"], b"")

    def test_tail_newest_wins(self):
        old = tail_record(100, "hb", "old tail\n")
        new = tail_record(900, "hb", "new tail\n")
        out = mr.parse_tail_blob(new + old + bytes(mr.BLOCK) * 6)
        self.assertIsNotNone(out)
        self.assertEqual(out["t_ms"], 900)
        self.assertIn("new tail", out["body"])
        self.assertNotIn("old tail", out["body"])

    def test_tail_stops_at_nul(self):
        rec = tail_record(200, "hb", "before\x00after garbage\n")
        out = mr.parse_tail_blob(rec + bytes(mr.BLOCK) * 7)
        self.assertIn("before", out["body"])
        self.assertNotIn("after garbage", out["body"])

    def test_tail_invalid_none(self):
        out = mr.parse_tail_blob(bytes(mr.TAIL_BYTES))
        self.assertIsNone(out)


class TestFullDump(unittest.TestCase):
    def build_dump(self, full=True, *, stalled=True):
        blob = bytearray(mr.LAYOUT_BYTES if full else
                         mr.DUMP_WINDOW + mr.LADDER_BYTES // 2)
        put(blob, 0, sealed_slot(base_text()))
        for i in range(1, mr.LATE_SLOTS + 1):
            off = mr.LIVE_BYTES + (i - 1) * mr.LATE_STRIDE
            if off + mr.LATE_STRIDE > len(blob):
                break
            put(blob, off, sealed_slot(base_text(1)))
        inflight = range(1, 5) if stalled else [0, 0, 0, 0]
        recs = [ladder_record(i, 20, 1000 * i, i, n)
                for i, n in enumerate(inflight, 1)]
        if len(blob) > mr.LADDER_OFF:
            n_fit = min(len(recs), (len(blob) - mr.LADDER_OFF) // mr.BLOCK)
            set_ladder(blob, recs[:n_fit])
        if full:
            set_tail(blob, [tail_record(900, "hb", "kernel alive at 9s\n")])
            set_hang(blob, [hang_record(3, 2500,
                                        ["cpu0 ack=2 pc=0x1 lr=0x2"])])
        return bytes(blob)

    def run_main(self, blob):
        with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as f:
            f.write(blob)
            path = f.name
        try:
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                with unittest.mock.patch.object(mr.sys, "argv",
                                                ["reset-report.py", path]):
                    rc = mr.main()
            return rc, out.getvalue()
        finally:
            os.unlink(path)

    def test_complete_layout(self):
        rc, out = self.run_main(self.build_dump(full=True))
        self.assertEqual(rc, 0)
        self.assertIn("complete layout: all regions pulled", out)
        self.assertIn("live seal   : SEAL OK", out)
        self.assertIn("late[9] seal: SEAL OK", out)
        self.assertIn("newest record: ==== tail t=900ms hb ====", out)
        self.assertIn("newest valid v2: seq=3", out)
        self.assertIn("cpu0 ack=2", out)
        self.assertIn("storage", out)
        self.assertIn("STALLED", out)

    def test_sdam_v1_record_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdam v1 seq=42 t=32000ms "
                b"issued=0 compl=0 out_high=0 eh=0 abort=0 hr=0 qhr=0 "
                b"(slot B)\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("seq=42 t=32000ms", out)
        self.assertIn("slot=B", out)
        self.assertIn("SDAM v1 record", out)

    def test_sdam_legacy_format_still_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: pmic sdam last beat=7 "
                b"jiffies=1234 mask=ff gate=49 off=0x50\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("last beat=7", out)
        self.assertIn("heartbeat stopped after 7 beats", out)

    def test_sdam_hang_tick_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdam hang seq=12 t=32000ms "
                b"hseq=310 miss=0x0 ncpu=8 miss_total=0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("hseq=310 t=32000ms", out)
        self.assertIn("SDAM hang tick", out)

    def test_sdam_diag_smc_inflight(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdiag seq=7 t=31000ms hseq=310 "
                b"inflight=1 enter=12 exec=5 miss=0x0 ncpu=8 "
                b"miss_total=0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("sdam diag (slot D)", out)
        self.assertIn("smc_inflight=1", out)
        self.assertIn("SMC in-flight", out)
        self.assertTrue(re.search(r"SMC in-flight\s+YES", out))

    def test_sdam_diag_smc_balanced(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdiag seq=7 t=31000ms hseq=310 "
                b"inflight=0 enter=12 exec=5 miss=0x0 ncpu=8 "
                b"miss_total=0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertTrue(re.search(r"SMC in-flight\s+NO", out))

    def test_sdam_live_record_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: slive seq=9 t=33000ms tick=ff "
                b"inflight=0 exec=7 hseq=330 hmiss=0x0 ncpu=8\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("sdam live (slot E)", out)
        self.assertIn("tick=ff", out)
        self.assertIn("SDAM live record", out)

    def test_sdam_shutdown_record_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdown seq=1 t=28000ms "
                b"reason=4 state=6\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("sdam shutdown (slot F)", out)
        self.assertIn("RESTART", out)
        self.assertTrue(re.search(r"kernel shutdown path\s+YES", out))

    def test_sdam_shutdown_absent_is_not_evidence(self):
        # Without any slot F line the report must not claim either path.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdam hang seq=12 t=32000ms "
                b"hseq=310 miss=0x0 ncpu=8 miss_total=0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertNotIn("kernel shutdown path", out)
        self.assertNotIn("kernel panic/shutdown path", out)
        self.assertNotIn("kernel panic path", out)

    def test_sdam_shutdown_none_is_negative(self):
        # The kernel printed that slot F holds no valid record: neither a
        # panic nor a kernel-initiated shutdown was recorded (the dumper now
        # accepts every reason up to KMSG_DUMP_SHUTDOWN).
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: sdown none (magic=0x0 ver=0 "
                b"crc=0x0)\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("no valid record", out)
        self.assertIn("no panic and no kernel-initiated shutdown", out)
        self.assertTrue(re.search(r"kernel panic/shutdown path\s+NO", out))

    def test_sdam_panic_record_parsed(self):
        # ver=14 slot F record written by the PANIC branch of kmsg_dump:
        # reason/state, the low 32 bits of panic()'s caller, and the kind.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: spanic seq=2 t=33500ms "
                b"reason=1 state=3 caller=0x81234567 kind=1\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("sdam panic (slot F)", out)
        self.assertIn("caller=0x81234567", out)
        self.assertIn("SError Interrupt", out)
        self.assertTrue(re.search(r"kernel panic path\s+YES", out))
        self.assertNotIn("kernel panic/shutdown path", out)

    def test_imem_panic_log_parsed(self):
        # The previous boot's panic text, saved in IMEM and printed into
        # kmsg by this boot.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.150000] alioth: imem panic log ver=1 kind=1 "
                b"t=31612ms len=42\n"
                b"<6>[    0.150001] alioth: imem| SError Interrupt on CPU2, "
                b"code 0xbf000000\n"
                b"<6>[    0.150002] alioth: imem| Kernel panic - not syncing: "
                b"Fatal exception\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("0b2 imem panic log", out)
        self.assertIn("SError Interrupt on CPU2", out)
        self.assertIn("Fatal exception", out)
        self.assertTrue(re.search(r"IMEM panic log\s+MEASURED", out))

    def test_sdam_panic_serror_esr_far_parsed(self):
        # ver=15 slot F: SError panic with ESR/FAR instead of caller.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00002.000000] alioth: spanic seq=3 t=31656ms "
                b"reason=1 state=3 esr=0xbe000000 kind=1 pc=0x9d000000\n"
                + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("sdam panic (slot F, SError)", out)
        self.assertIn("ESR=0xbe000000", out)
        self.assertIn("PC=0x9d000000", out)
        self.assertTrue(re.search(r"kernel panic path\s+YES", out))

    def test_serror_ctx_parsed(self):
        # ver=16 record in M1: PC of the async external abort.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: serror ctx cpu=2 kind=1 "
                b"pc=0xffffffc008123456 esr=0xbe000011\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("0b3 SError fault context", out)
        self.assertIn("SError on CPU2", out)
        self.assertIn("pc=0xffffffc008123456", out)
        self.assertTrue(re.search(r"SError fault PC\s+MEASURED", out))

    def test_serror_ctx_apps_smmu_fault_parsed(self):
        # ver=17 record in M1: a context fault latched in the firmware-owned
        # apps-SMMU stream table names the external master and its IOVA.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: serror ctx cpu=0 kind=1 "
                b"smmu cb=4 sid=0x820 far=0x1000 fsr=0x13 fsynr0=0x10 "
                b"gfsr=0x0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("apps-SMMU context fault latched in CB4", out)
        self.assertIn("SID=0x820", out)
        self.assertIn("display's firmware mapping", out)
        self.assertTrue(re.search(r"apps-SMMU fault latch\s+FAULT", out))

    def test_serror_ctx_apps_smmu_none_parsed(self):
        # ver=17 record with no latched context fault: the abort did not come
        # through the firmware stream table.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: serror ctx cpu=3 kind=1 "
                b"smmu=none gfsr=0x0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("no apps-SMMU context fault", out)
        self.assertTrue(re.search(r"apps-SMMU fault latch\s+NONE", out))

    def test_reset_note_kernel_dropped_pshold(self):
        # ver=18 note: the restart handler ran and wrote the PS_HOLD
        # register -> the kernel is the writer of the reset.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: sreset code=3 cpu=0 t=31604ms\n"
                + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("0b4 reset path", out)
        self.assertIn("before the write", out)
        self.assertTrue(re.search(r"PS_HOLD writer\s+KERNEL", out))

    def test_reset_note_missing_means_external(self):
        # No note at all: Linux never entered the restart path, so the reset
        # came from outside it (or the build predates ver=18).
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: sdam base=0xb100 nvmem=1 "
                b"regmap=1\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("no reset-path note", out)
        self.assertTrue(re.search(r"PS_HOLD writer\s+UNKNOWN", out))

    def test_reset_note_errno_uncapped(self):
        # 100+errno with the cap raised to 155: 210 = -ETIMEDOUT (110).
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: sreset code=210 cpu=3 t=26488ms\n"
                + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("kgsl open FAILED errno=110", out)

    def test_code_trace_parsed(self):
        # ver=23 bitmap: codes 20..99 at bits 0..79 and 200..203 at 80..83.
        codes = [33, 41, 59, 78, 79, 80, 81, 82, 99, 200, 203]
        bm = bytearray(11)
        for c in codes:
            i = c - 20 if c <= 99 else 80 + c - 200
            bm[i >> 3] |= 1 << (i & 7)
        blob = bytearray(self.build_dump(full=True))
        text = ((b"<6>[    0.900000] alioth: trace bits=" +
                 bm.hex().encode() + b"\n") +
                b"<6>[    0.900000] alioth: sreset code=9 cpu=0 t=1012ms\n" +
                base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("code trace:", out)
        self.assertIn("hfi-start", out)
        self.assertIn("hfi_send_cmd before poll", out)
        self.assertIn("a6xx_start after hwcg_set", out)
        self.assertTrue(re.search(r"code trace\s+MEASURED", out))

    def test_pdiag_snapshot_parsed(self):
        # Spin-idle timeout snapshot: sGFSR.USF set names an unmatched GPU
        # SMMU stream; the other registers must be printed as well.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: pdiag sGFSR=0x00000002\n"
                b"<6>[    0.900000] alioth: pdiag CP_INT=0x00000000\n"
                b"<6>[    0.900000] alioth: pdiag RBBM_STATUS=0x00000000\n"
                b"<6>[    0.900000] alioth: pdiag CP_HW_FAULT=0x00000000\n"
                b"<6>[    0.900000] alioth: pdiag RBBM_INT0=0x00000000\n"
                b"<6>[    0.900000] alioth: pdiag CP_RPTR=0x00000000\n"
                b"<6>[    0.900000] alioth: pdiag SPTPRAC_PWR=0x00000000\n"
                + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("0b5 kgsl spin-idle register snapshot", out)
        self.assertIn("sGFSR", out)
        self.assertIn("gx_on=1", out)
        self.assertTrue(re.search(r"GPU SMMU fault\s+USF", out))

    def test_sdam_merged_record_parsed(self):
        # New layout: the merged continuous record in the gauge-free SDAM
        # range, alternating between slot 1 (0x85) and slot 2 (0x95).
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908410] alioth: sdam merged seq=57 t=4294698052ms "
                b"hseq=295 miss=0x1 tick=0xfe inflight=0 exec=244 rt_sts=0x4 (slot 1)\n" +
                base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("sdam merged (slot 1)", out)
        self.assertIn("smc_inflight=0", out)
        self.assertIn("hseq=295", out)
        self.assertIn("tick=0xfe", out)
        self.assertTrue(re.search(r"SMC in-flight\s+NO", out))

    def test_sdam_merged_carries_kpdpwr(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908410] alioth: sdam merged seq=68 t=4294703756ms "
                b"hseq=350 miss=0x1 tick=0xfe inflight=0 exec=249 rt_sts=0x1 "
                b"(slot 2)\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("rt_sts=0x1", out)
        self.assertTrue(re.search(r"PON reset source\s+KPDPWR", out))

    def test_sdam_merged_missing_is_reported(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908410] alioth: sdam merged no valid record "
                b"(slots 0x85/0x95)\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("no valid record (slots 0x85/0x95)", out)
        self.assertTrue(re.search(r"SDAM merged record\s+MISSING", out))

    def test_sdam_live_compact_record_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908539] alioth: slive t=4294668408ms tick=0xff\n" +
                base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("compact record", out)
        self.assertIn("tick=0xff", out)

    def test_pon_reset_path_kpdpwr(self):
        # RT_STS with KPDPWR_N_SET latched: the PMIC was asked to reset
        # through KPDPWR, not by the AP.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[    1.967834] alioth: pon reset rt_sts=0x21 "
                b"KPDPWR_N_SET RESIN_BARK_N_SET kpdpwr s1=0x1f s2=0x01 "
                b"ctl=0x00 ctl2=0x80 wdctl=0x00 wdctl2=0x00 "
                b"ps_hold_ctl=0x00 ps_hold_ctl2=0x04 trig_en=0x02 "
                b"parent=0-00\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("KPDPWR_N_SET", out)
        self.assertTrue(re.search(r"PON reset source\s+KPDPWR", out))
        self.assertIn("vendor DT asks for 4480/2000", out)

    def test_pon_reset_path_no_trigger(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[    1.967834] alioth: pon reset rt_sts=0x00 "
                b"kpdpwr s1=0x1f s2=0x01 ctl=0x00 ctl2=0x00 "
                b"wdctl=0x00 wdctl2=0x00 ps_hold_ctl=0x00 ps_hold_ctl2=0x00 "
                b"trig_en=0x02 parent=0-00\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("no KPDPWR/RESIN trigger latched", out)
        self.assertTrue(re.search(r"PON reset source\s+none", out))

    def test_pon_sdam_sample_kpdpwr(self):
        # The liveness thread polled the PMIC's RT_STS just before the
        # reset and caught KPDPWR_N_SET: the secure side was pulling the
        # keep-alive line.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908539] alioth: slive t=4294668408ms "
                b"rt_sts=0x1 KPDPWR_N_SET\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("PMIC sample", out)
        self.assertIn("KPDPWR_N_SET", out)
        self.assertTrue(re.search(r"PON reset source\s+KPDPWR", out))

    def test_pon_sdam_sample_no_trigger(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908539] alioth: slive t=4294668408ms "
                b"rt_sts=0x4\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("PMIC sample", out)
        self.assertTrue(re.search(r"PON reset source\s+none", out))

    def test_pon_sdam_sample_read_failure_is_not_a_trigger(self):
        # 0xff is the kernel's "the register read failed" sentinel, not a
        # status: it must not be reported as a KPDPWR trigger.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.908539] alioth: slive t=4294668408ms "
                b"rt_sts=0xff KPDPWR_N_SET KPDPWR_RESIN_BARK_N_SET\n" +
                base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("RT_STS read FAILED", out)
        self.assertTrue(re.search(r"PON reset source\s+UNKNOWN", out))
        self.assertNotIn("PON reset source  KPDPWR", out)

    def test_pon_bank_latches_parsed(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00001.200000] alioth: pon bank subtype=0x04 pbl=0x12 "
                b"pon1=0x04(USB) warm1=0x00 soft1=0x02 "
                b"wd_s1=0x00 wd_s2=0x00 parent=x\n"
                b"<4>[00001.201000] alioth: pon bank gen2 fault1=0x01 "
                b"fault2=0x00 s3=0x00 parent=x\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("PON reset register bank", out)
        self.assertIn("soft1=0x02", out)
        self.assertIn("fault1=0x01", out)
        self.assertIn("PON SOFT1", out)
        self.assertIn("PON FAULT1", out)

    def test_tz_boot_psci_inflight(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00000.600000] alioth: tzlog: diag magic=0x747a6461\n"
                b"<4>[00000.601000] alioth: tzlog: boot cpu=0 wb=1/1 "
                b"pc=0/0 psci=3/2 jmp=0 instr=0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("TZ PSCI in-flight", out)
        self.assertIn("cpu0 3/2", out)

    def test_tz_boot_psci_balanced(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00000.600000] alioth: tzlog: diag magic=0x747a6461\n"
                b"<4>[00000.601000] alioth: tzlog: boot cpu=0 wb=1/1 "
                b"pc=0/0 psci=2/2 jmp=0 instr=0\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertTrue(re.search(r"TZ PSCI in-flight\s+NO", out))

    def test_secure_side_hyp_qsee_channels(self):
        # New secure-side channels: EL2 diag ring with an s2 fault counter
        # change, the QSEE log buffer registration, a line of QSEE text, and
        # live TZ diag counter deltas.
        blob = bytearray(self.build_dump(full=True))
        text = (b"<6>[    0.617000] alioth: hyplog: phys=0x80000000 "
                b"size=0x600000 magic=0x48595044 cpus=8 ring_off=0x100 "
                b"pos=0/12 log_len=0x0 s2_fault=0\n"
                b"<6>[    0.617100] alioth: hyplog: boot cpu=0 warm=1/1\n"
                b"<6>[    0.700000] alioth: qseelog: buf=00000000b2000000 "
                b"size=0x8000 bridge=0x12 scm_ret=0 resp=0\n"
                b"<6>[    5.000000] alioth: qseelog: TZ hello\n"
                b"<6>[   31.600000] alioth: hyplog: s2_fault 0 -> 3\n"
                b"<6>[   31.600100] alioth: tzdiag: int num=0x204 cpu=0 "
                b"count=4 (was 3)\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("HYP s2 faults", out)
        self.assertTrue(re.search(r"HYP s2 faults\s+3", out))
        self.assertTrue(re.search(r"QSEE log channel\s+REGISTERED", out))
        self.assertIn("TZ hello", out)
        self.assertIn("int num=0x204 cpu=0 count=4", out)

    def test_truncated_dump_still_parses_ladder(self):
        rc, out = self.run_main(self.build_dump(full=False))
        self.assertEqual(rc, 0)
        self.assertIn("TRUNCATED dump", out)
        self.assertIn("ladder : partial", out)
        self.assertIn("tail   : missing", out)
        self.assertIn("hang   : missing", out)
        self.assertIn("valid v2", out)

    def test_stale_hang_body_not_printed(self):
        blob = bytearray(self.build_dump(full=True))
        # Keep a stale, higher-timestamp-looking round in an older slot; its
        # seq is lower, so it must never show up in the report.
        set_hang(blob, [
            hang_record(3, 2500, ["cpu0 ack=2 pc=0x1 lr=0x2"]),
            hang_record(2, 2499, ["cpu7 stale ack=99 pc=0xdead"]),
        ])
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("cpu0 ack=2", out)
        self.assertNotIn("stale ack=99", out)

    def test_pshold_from_old_generation_ignored(self):
        blob = bytearray(self.build_dump(full=True))
        put(blob, 0, sealed_slot(base_text(), gen=2))
        old = (b"<4>[00001.800000] alioth: PS_HOLD deasserted by kernel, "
               b"caller 0x0\n" + base_text())
        put(blob, mr.LIVE_BYTES, sealed_slot(old, gen=1))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("PS_HOLD writer", out)
        self.assertIn("UNKNOWN", out)
        self.assertNotIn("PS_HOLD writer         KERNEL", out)

    def test_bad_live_seal_does_not_supply_generation(self):
        blob = bytearray(self.build_dump(full=True))
        live = bytearray(blob[:mr.LIVE_BYTES])
        m = re.search(rb"crc=([0-9a-f]{8})", live)
        live[m.start(1):m.end(1)] = b"deadbeef"
        put(blob, 0, bytes(live))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("boot generation        UNKNOWN", out)
        self.assertIn("live seal   : MISMATCH", out)
        self.assertNotIn("PS_HOLD writer         KERNEL", out)

    def test_bad_late_seal_does_not_supply_pshold(self):
        blob = bytearray(self.build_dump(full=True))
        put(blob, 0, sealed_slot(base_text(), gen=2))
        old = (b"<4>[00001.800000] alioth: PS_HOLD deasserted by kernel, "
               b"caller 0x0\n" + base_text())
        late = bytearray(sealed_slot(old, gen=2))
        m = re.search(rb"crc=([0-9a-f]{8})", late)
        late[m.start(1):m.end(1)] = b"deadbeef"
        put(blob, mr.LIVE_BYTES, bytes(late))
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertNotIn("PS_HOLD writer         KERNEL", out)

    def test_legacy_seal_without_gen_does_not_supply_pshold(self):
        blob = bytearray(self.build_dump(full=True))
        text = (b"<4>[00001.800000] alioth: PS_HOLD deasserted by kernel, "
                b"caller 0x0\n")
        crc = zlib.crc32(text)
        trailer = ("==== snap len=%010d crc=%08x ====\n" %
                   (len(text), crc)).encode()
        put(blob, 0, text + trailer)   # valid old-format seal, no gen=
        rc, out = self.run_main(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("live seal   : SEAL OK", out)
        self.assertIn("boot generation        UNKNOWN", out)
        self.assertIn("live seal is valid but has no generation", out)
        self.assertIn("fail-closed (not proven stale)", out)
        self.assertNotIn("PS_HOLD writer         KERNEL", out)


class TestHangDecodeAndNotes(unittest.TestCase):
    """12-26/12-27: decode the hang rounds when only the live seal is
    broken, keep bad CRC fail-closed, and read the byte0-damaged reset note."""

    def setUp(self):
        self._full = TestFullDump()
        self._full.setUp()

    def run_blob(self, blob):
        return self._full.run_main(blob)

    def _broken_seal(self, text, gen):
        blob = bytearray(self._full.build_dump(full=True))
        put(blob, 0, sealed_slot(text, gen=gen))
        live = bytearray(blob[:mr.LIVE_BYTES])
        m = re.search(rb"crc=([0-9a-f]{8})", live)
        live[m.start(1):m.end(1)] = b"deadbeef"
        put(blob, 0, bytes(live))
        return blob

    def test_hang_decoded_when_live_seal_invalid_but_boot_gen_printed(self):
        # Real 12-26 dumps: live seal MISMATCH (the live text was still
        # growing when the seal was written) while the 8 x 4 KiB hang slots
        # are CRC-clean; the boot's own printk names the generation, so the
        # record must be decoded instead of fail-closed (pitfall 7.56).
        text = (b"<6>[    0.900000] alioth: boot_gen=00000002\n" +
                base_text())
        blob = self._broken_seal(text, 2)
        set_hang(blob, [hang_record(7, 29000, [
            "cpu0 ack=5 pc=ffffffc00816dd4c comm=sscrpcd preempt=1 "
            "irqoff=1 miss=8"], miss=1, boot_gen=2)])
        rc, out = self.run_blob(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("live seal   : MISMATCH", out)
        self.assertIn("boot generation        UNKNOWN", out)
        self.assertIn("recovered from boot_gen printk", out)
        self.assertIn("cpu0 ack=5", out)
        self.assertIn("cpu0 ack=5 pc=ffffffc00816dd4c", out)
        self.assertTrue(re.search(r"hang samples\s+PRESENT", out))
        self.assertNotIn("generation unavailable", out)
        self.assertNotIn("PS_HOLD writer         KERNEL", out)

    def test_hang_bad_crc_with_generation_stays_fail_closed(self):
        text = b"<6>[    0.900000] alioth: boot_gen=00000003\n" + base_text()
        blob = self._broken_seal(text, 3)
        set_hang(blob, [hang_record(9, 30000, [
            "cpu0 ack=9 pc=0x1 comm=x irqoff=1"], crc_ok=False,
            boot_gen=3)])
        rc, out = self.run_blob(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("no CRC-valid v2 round; bodies suppressed", out)
        self.assertNotIn("cpu0 ack=9", out)
        self.assertTrue(re.search(r"hang samples\s+UNKNOWN", out))

    def test_hang_ambiguous_boot_gen_printk_stays_fail_closed(self):
        text = (b"<6>[    0.900000] alioth: boot_gen=00000002\n"
                b"<6>[    0.900000] alioth: boot_gen=00000003\n" +
                base_text())
        blob = self._broken_seal(text, 2)
        set_hang(blob, [hang_record(7, 29000, ["cpu0 ack=5"],
                                    boot_gen=2)])
        rc, out = self.run_blob(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("ambiguous", out)
        self.assertIn("generation unavailable", out)
        self.assertNotIn("cpu0 ack=5", out)

    def test_sreset_magic_byte_clobber_still_names_reset_path(self):
        # A foreign writer replaces byte 0 of the 0x5d copy (0xa5 -> 0x68)
        # while bytes 1..7 + CRC stay intact and match when the magic is put
        # back.  The kernel prints that repaired record as
        # "sreset code=... slot=0x5d b0=0x68"; it must still name the writer.
        blob = bytearray(self._full.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: sreset code=3 cpu=0 "
                b"t=31604ms slot=0x5d b0=0x68\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_blob(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("before the write", out)
        self.assertIn("magic byte 0x5d clobbered", out)
        self.assertTrue(re.search(r"PS_HOLD writer\s+KERNEL", out))

    def test_progress_only_note_is_not_a_reset_path(self):
        # 12-27 split: progress codes go to the 0xb4 bitmap and no longer
        # overwrite the 8 B note.  An old dump whose note holds only a
        # progress code (37 = kgsl open success) must not name a writer.
        blob = bytearray(self._full.build_dump(full=True))
        text = (b"<6>[    0.900000] alioth: sreset code=37 cpu=3 "
                b"t=13520ms\n" + base_text())
        put(blob, 0, sealed_slot(text, gen=0))
        rc, out = self.run_blob(bytes(blob))
        self.assertEqual(rc, 0)
        self.assertIn("kgsl open success", out)
        self.assertIn("no reset-path code", out)
        self.assertTrue(re.search(r"PS_HOLD writer\s+UNKNOWN", out))
        self.assertNotIn("PS_HOLD writer         KERNEL", out)


class TestProbeControlFlow(unittest.TestCase):
    """Static control-flow checks for the C probe (no kernel harness here)."""

    def _source(self):
        path = os.path.abspath(os.path.join(
            HERE, "..", "..", "drivers", "soc", "qcom",
            "alioth_bootlog.c"))
        with open(path, "r", encoding="utf-8") as f:
            return f.read()

    def _probe_body(self, src):
        start = src.index("static void alioth_target_probe(void)")
        end = src.index("\n}\n", start)
        return src[start:end]

    def test_scan_finds_no_fallback_after_label_miss(self):
        # Label-only targeting: when no "minidump" label is found the probe
        # must publish NOTHING.  The size/content fallbacks that used to
        # live here wrote a kernel log over vendor_boot_a (also 96 MiB)
        # on the first boot of the merged driver tree (4d7473e61) and
        # unbricked nothing.
        src = self._source()
        body = self._probe_body(src)
        self.assertIn("goto scan_done;", body)
        self.assertIn("scan_done:", body)
        self.assertIn("NOT writing anywhere", body)
        # No size- or content-based candidate may exist anywhere.
        self.assertNotIn("by_size", body)
        self.assertNotIn("by_oops", body)
        # The census is what diagnoses an enumeration shift next boot.
        self.assertIn("census", body)

    def test_reserve_budget_arithmetic(self):
        # The reserve covers the selected-target reopen; the scan guard
        # must stop early enough for that reopen to stay under budget.
        src = self._source()
        body = self._probe_body(src)
        reserve = int(re.search(
            r"#define\s+ALIOTH_PROBE_RESERVE\s+(\d+)", src).group(1))
        budget = int(re.search(
            r"#define\s+ALIOTH_PROBE_MAX_CALLS\s+(\d+)", src).group(1))
        self.assertEqual(budget, 512)
        self.assertGreaterEqual(reserve, 1)   # the label reopen
        self.assertIn("opens + ALIOTH_PROBE_RESERVE >=", body)
        self.assertIn("ALIOTH_PROBE_MAX_CALLS", body)
        # Exactly one post-scan open path remains: the label reopen.
        self.assertEqual(
            body.count("opens++ >= ALIOTH_PROBE_MAX_CALLS"), 1)


if __name__ == "__main__":
    unittest.main()
