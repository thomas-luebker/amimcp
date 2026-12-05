#!/usr/bin/env python3
"""Leases, the AS preamble, HAM/EHB decoding and downloads past 16 MiB.

All against tests/fake_agent.py; the lease model there mirrors
agent/amiagent.c closely enough to exercise the client, not to prove the C.
"""

from __future__ import annotations

import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "server"))
sys.path.insert(0, HERE)

import amiga  # noqa: E402
import amimcp  # noqa: E402
import fake_agent  # noqa: E402
from amiga import Amiga, AmigaError  # noqa: E402
from test_e2e import Base  # noqa: E402


class TestLeases(Base):
    def setUp(self):
        fake_agent.LEASES.reset()
        fake_agent.Leases.PRIOS = {}
        fake_agent.AS_LOG.clear()
        self.a = Amiga("127.0.0.1", self.port, timeout=10, client="raytracer-1")
        self.b = Amiga("127.0.0.1", self.port, timeout=10, client="sampler-2")

    def test_name_is_sent_on_every_request(self):
        self.a.ping()
        self.assertEqual(fake_agent.AS_LOG, ["raytracer-1"])

    def test_no_lease_no_change(self):
        self.assertEqual(self.b.exec_command("echo hi")[0], 0)

    def test_holder_works_others_are_busy_and_can_queue(self):
        self.assertEqual(self.a.claim(ttl=60, note="render")["state"], "granted")
        self.a.exec_command("echo mine")
        with self.assertRaisesRegex(AmigaError, "BUSY: raytracer-1 holds.*not queued"):
            self.b.exec_command("echo theirs")
        kv = self.b.claim()
        self.assertEqual((kv["state"], kv["pos"]), ("queued", "1"))
        with self.assertRaisesRegex(AmigaError, "#1 in the queue"):
            self.b.list_dir("SYS:")
        self.assertEqual(self.a.release()["result"], "released")
        self.assertEqual(self.b.leases()["holder"], "sampler-2")
        self.b.exec_command("echo now mine")

    def test_ping_and_info_always_answer(self):
        self.a.claim()
        self.b.ping()
        self.b.system_info()

    def test_priority_is_capped_unless_configured(self):
        self.assertEqual(self.b.claim(prio=90)["prio"], "50")
        self.b.release()
        fake_agent.Leases.PRIOS = {"raytracer-1": 80}
        self.assertEqual(self.a.claim(prio=90)["prio"], "80")

    def test_preempt_takes_it_from_lower_priority_and_tells_them(self):
        fake_agent.Leases.PRIOS = {"raytracer-1": 80, "sampler-2": 30}
        self.b.claim()
        kv = self.a.claim(preempt=True, note="urgent")
        self.assertEqual((kv["state"], kv["how"]), ("granted", "preempted"))
        with self.assertRaisesRegex(AmigaError, "preempted by raytracer-1.*#1 in the queue"):
            self.b.exec_command("echo x")

    def test_preempt_does_nothing_against_higher_priority(self):
        fake_agent.Leases.PRIOS = {"raytracer-1": 80, "sampler-2": 30}
        self.a.claim()
        self.assertEqual(self.b.claim(preempt=True)["state"], "queued")

    def test_claim_without_a_name_is_refused_locally(self):
        anon = Amiga("127.0.0.1", self.port, timeout=10, client="")
        with self.assertRaisesRegex(AmigaError, "AMIGA_CLIENT"):
            anon.claim()

    def test_mcp_tool_text(self):
        self.a.claim(note="render")
        out = amimcp.tool_leases(self.b, {})[0]["text"]
        self.assertIn("Holder: raytracer-1", out)
        self.assertIn("render", out)

    def test_old_agent_without_as_still_works(self):
        fake_agent.NO_AS = True
        try:
            c = Amiga("127.0.0.1", self.port, timeout=10, client="old-agent-test")
            self.assertIn("fake_agent", c.ping())
            self.assertFalse(c._agent_has_as)
            c.ping()   # second request goes straight through
        finally:
            fake_agent.NO_AS = False


class TestHam(Base):
    def setUp(self):
        fake_agent.LEASES.reset()
        fake_agent.HAM = True

    def tearDown(self):
        fake_agent.HAM = False

    def test_ham6_row_decodes(self):
        shot = self.ami.screenshot()
        self.assertEqual(shot.mode, "ham6")
        self.assertIsNone(shot.palette)
        px = [tuple(shot.pixels[i * 3:i * 3 + 3]) for i in range(16)]
        self.assertEqual(px[0], (0x11, 0x22, 0x33))      # base colour 1
        self.assertEqual(px[1], (0xFF, 0x22, 0x33))      # red := F
        self.assertEqual(px[2], (0xFF, 0xAA, 0x33))      # green := A
        self.assertEqual(px[3], (0xFF, 0xAA, 0x55))      # blue := 5
        self.assertEqual(px[4], (0, 0, 0))               # base colour 0
        self.assertEqual(px[5], (0, 0, 0xFF))            # blue := F

    def test_region_starting_mid_line_matches_full_decode(self):
        full = self.ami.screenshot()
        part = self.ami.screenshot(x=3, y=0, w=4, h=2)
        self.assertEqual((part.width, part.height), (4, 2))
        for y in range(2):
            self.assertEqual(part.pixels[y * 12:(y + 1) * 12],
                             full.pixels[y * 48 + 9:y * 48 + 21])

    def test_ham8_modify_keeps_low_bits(self):
        pal = [(0, 0, 0), (0x03, 0x02, 0x01)] + [(0, 0, 0)] * 62
        # base 1, modify red with 0x3F, modify green with 0x01
        rgb = amiga.decode_ham(3, 1, pal, bytes([0x01, 0x80 | 0x3F, 0xC0 | 0x01]), 8)
        self.assertEqual(rgb, bytes([3, 2, 1, 0xFF, 2, 1, 0xFF, 0x06, 1]))

    def test_ehb_palette(self):
        p = amiga.ehb_palette([(200, 100, 51)] * 32)
        self.assertEqual(len(p), 64)
        self.assertEqual(p[40], (100, 50, 25))


class TestDownload(Base):
    def setUp(self):
        fake_agent.LEASES.reset()

    def test_download_in_pieces(self):
        data = os.urandom(300_000)
        self.ami.write_file("Work:big.wav", data)
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "big.wav")
            n = self.ami.download("Work:big.wav", out, chunk=64 * 1024)
            self.assertEqual(n, len(data))
            with open(out, "rb") as fh:
                self.assertEqual(fh.read(), data)
            self.assertEqual(os.listdir(d), ["big.wav"])   # no temp left behind

    def test_exact_multiple_of_the_chunk(self):
        data = b"x" * (64 * 1024 * 2)
        self.ami.write_file("Work:even.bin", data)
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "even.bin")
            self.assertEqual(self.ami.download("Work:even.bin", out, chunk=64 * 1024), len(data))

    def test_read_file_tool_with_local_path(self):
        self.ami.write_file("Work:t.txt", b"hello")
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "t.txt")
            text = amimcp.tool_read_file(self.ami, {"path": "Work:t.txt", "local_path": out})[0]["text"]
            self.assertIn("5 bytes saved", text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
