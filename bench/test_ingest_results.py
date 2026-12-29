#!/usr/bin/env python3
"""Tests for ingest_results.py: v1/v2 baselines + v3 multi-run format.

Run: python3 bench/test_ingest_results.py
"""
import math
import unittest
from pathlib import Path

import ingest_results as ir

BENCH = Path(__file__).resolve().parent

V3_SYNTHETIC = """\
LazyDBT benchmark results
core: real DBT core linked
JIT: JIT enabled (brk-prepared dual-map rx=0x1 rw=0x2)
device: iPhone, iOS 27.2.1
timing: mach_absolute_time; v3 multi-run
runs: n=3 order=interleaved seed=42

fib_iter (100M iterations)
  native[1]: 60.00 ms checksum OK (aaaa)
  native[2]: 58.00 ms checksum OK (aaaa)
  native[3]: 59.00 ms checksum OK (aaaa)
  dbt cold[1]: 55.00 ms checksum OK (aaaa)  translation: 0.60 ms
  dbt cold[2]: 53.00 ms checksum OK (aaaa)  translation: 0.40 ms
  dbt cold[3]: 54.00 ms checksum OK (aaaa)  translation: 0.50 ms
  dbt warm[1]: 50.00 ms checksum OK (aaaa)
  dbt warm[2]: 49.00 ms checksum OK (aaaa)
  dbt warm[3]: 51.00 ms checksum OK (aaaa)
  dbt[1]: 52.00 ms checksum OK (aaaa)
  dbt[2]: 50.00 ms checksum OK (aaaa)
  dbt[3]: 51.00 ms checksum OK (aaaa)
  interp: 13000.00 ms checksum OK (aaaa)
  dbt stats: blocks=6 dispatcher=6 chain_patches=4 host/guest_insns=6.107
  profile: helper_calls=1 spills=8 dispatcher_exits=6 memory_checks=6 chain_hits=999999 chain_transfers=999995 chain_misses=4 dispatcher_fallbacks=6 host_insns_generated=366 host_insns_executed=300000000 guest_insns_executed=200000000 retranslations=1 invalidations=0 blocks_invalidated=0
fib_rec (fib(30) x 24)
  native: 60.00 ms checksum OK (bbbb)
  dbt: 120.00 ms checksum OK (bbbb)
sieve (N=4,000,000 x 6)
  native: 40.00 ms checksum OK (cccc)
  dbt: 80.00 ms checksum OK (cccc)
memcpy (4 MiB)
  native: 20.00 ms checksum OK (dddd)
  dbt: 40.00 ms checksum OK (dddd)
matmul (192x192 x 8)
  native: 25.00 ms checksum OK (eeee)
  dbt: 75.00 ms checksum OK (eeee)
vm (2M iters)
  native: 100.00 ms checksum OK (ffff)
  dbt: 250.00 ms checksum OK (ffff)
crc32 (1 MiB x 32)
  native: 85.00 ms checksum OK (1111)
  dbt: 127.50 ms checksum OK (1111)
qsort (200k keys x 6)
  native: 75.00 ms checksum OK (2222)
  dbt: 100.00 ms checksum OK (2222)
coremark (list+matrix+text)
  native: 100.00 ms checksum OK (3333)
  dbt: 100.00 ms checksum OK (3333)
"""


class Baselines(unittest.TestCase):
    def test_build4_v1(self):
        run = ir.parse_results(
            (BENCH / "results-build4-2026-12-22.txt").read_text())
        self.assertEqual(len(run["benches"]), 8)
        self.assertEqual(run["geomean_dbt_native_8"], 2.5567)
        self.assertEqual(run["geomean_dbt_native_all"], 2.5567)
        self.assertEqual(run["geomean_basis"], "original-8")
        self.assertEqual(run["benches"]["fib_iter"]["dbt_ms"], 95.31)

    def test_build6_v2_same8_vs_all(self):
        run = ir.parse_results(
            (BENCH / "results-build6-2026-12-22.txt").read_text())
        self.assertEqual(len(run["benches"]), 9)
        # Methodology lock: headline is same-8, coremark excluded.
        self.assertEqual(run["geomean_dbt_native_8"], 2.0703)
        self.assertEqual(run["geomean_dbt_native_all"], 2.0473)
        self.assertEqual(run["geomean_dbt_native"], 2.0703)
        self.assertEqual(run["benches"]["crc32"]["dbt_ms"], 177.62)
        self.assertIn("profile", run["benches"]["fib_iter"])


class V3MultiRun(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.parsed = ir.parse_results(V3_SYNTHETIC)
        cls.fib = cls.parsed["benches"]["fib_iter"]

    def test_runs_header(self):
        self.assertEqual(self.parsed["runs"]["n"], 3)
        self.assertEqual(self.parsed["runs"]["order"], "interleaved")
        self.assertEqual(self.parsed["runs"]["seed"], 42)

    def test_median_headline_and_spread(self):
        self.assertEqual(self.fib["native_ms"], 59.0)
        self.assertEqual(self.fib["native_n"], 3)
        self.assertEqual(self.fib["native_min_ms"], 58.0)
        self.assertAlmostEqual(self.fib["native_variance_ms2"], 2 / 3,
                               places=5)
        self.assertEqual(self.fib["dbt_ms"], 51.0)
        self.assertEqual(self.fib["dbt_cold_ms"], 54.0)
        self.assertEqual(self.fib["dbt_warm_ms"], 50.0)
        self.assertEqual(self.fib["translation_ms"], 0.5)
        self.assertEqual(self.fib["samples"]["native_ms"],
                         [60.0, 58.0, 59.0])

    def test_ratios_from_medians(self):
        self.assertAlmostEqual(self.fib["dbt_native_ratio"], 51 / 59,
                               places=4)

    def test_real_counters_preserved_as_ints(self):
        p = self.fib["profile"]
        for k in ("chain_hits", "chain_transfers", "chain_misses",
                  "dispatcher_fallbacks", "host_insns_generated",
                  "host_insns_executed", "guest_insns_executed",
                  "retranslations", "invalidations",
                  "blocks_invalidated"):
            self.assertIsInstance(p[k], int, k)
        self.assertEqual(p["chain_transfers"], 999995)

    def test_geomean_lock_excludes_coremark(self):
        ratios8 = [51 / 59, 2.0, 2.0, 2.0, 3.0, 2.5, 1.5, 100 / 75]
        expect8 = round(math.exp(
            sum(math.log(r) for r in ratios8) / 8), 4)
        self.assertEqual(self.parsed["geomean_dbt_native_8"], expect8)
        self.assertLess(self.parsed["geomean_dbt_native_all"], expect8)

    def test_checksum_failure_not_averaged_away(self):
        bad = V3_SYNTHETIC.replace(
            "native[2]: 58.00 ms checksum OK",
            "native[2]: 58.00 ms checksum FAILED")
        run = ir.parse_results(bad)
        self.assertFalse(run["benches"]["fib_iter"]["checksum_ok"])
        self.assertEqual(
            run["benches"]["fib_iter"]["checksum_failures"], 1)

    def test_summary_line_parsed(self):
        text = V3_SYNTHETIC.replace(
            "  interp: 13000.00",
            "  native summary: n=3 median=59.00 min=58.00 variance=0.67\n"
            "  interp: 13000.00")
        run = ir.parse_results(text)
        s = run["benches"]["fib_iter"]["summaries"]["native_ms"]
        self.assertEqual(s["median"], 59.0)
        self.assertEqual(s["n"], 3)


REALISTIC_SYNTHETIC = V3_SYNTHETIC + """\
json (512 KiB doc x 32 parses)
  native[1]: 100.00 ms checksum OK (aaaa)
  dbt[1]: 150.00 ms checksum OK (aaaa)
  interp: 9000.00 ms checksum OK (aaaa)
sha256 (1 MiB x 8 hashes)
  native: 100.00 ms checksum OK (bbbb)
  dbt: 200.00 ms checksum OK (bbbb)
lz4 (1 MiB x 8 round-trips)
  native: 50.00 ms checksum OK (cccc)
  dbt: 50.00 ms checksum OK (cccc)
regex (2 MiB log text x 8 scans)
  native: 80.00 ms checksum OK (dddd)
  dbt: 160.00 ms checksum OK (dddd)
graph (131072 nodes deg-4, 32 BFS + full chase)
  native: 40.00 ms checksum OK (eeee)
  dbt: 80.00 ms checksum OK (eeee)
matvec (1024x1024 x 128 products)
  native: 60.00 ms checksum OK (ffff)
  dbt: 30.00 ms checksum OK (ffff)
geomean-8 dbt/native: 9.9999x (original eight, medians)
geomean-realistic dbt/native: 1.4142x (realistic six, medians)
geomean-all dbt/native: 1.5000x (all benches, medians)
"""


class RealisticSuite(unittest.TestCase):
    def test_realistic_geomean_separate(self):
        run = ir.parse_results(REALISTIC_SYNTHETIC)
        self.assertEqual(len(run["benches"]), 15)
        ratios = [1.5, 2.0, 1.0, 2.0, 2.0, 0.5]
        expect = round(math.exp(
            sum(math.log(r) for r in ratios) / 6), 4)
        self.assertEqual(run["geomean_dbt_native_realistic"], expect)
        # Geomean-8 unchanged by realistic benches / reported lines.
        base = ir.parse_results(V3_SYNTHETIC)
        self.assertEqual(run["geomean_dbt_native_8"],
                         base["geomean_dbt_native_8"])
        self.assertEqual(run["reported_geomean_8"], 9.9999)
        self.assertEqual(run["reported_geomean_realistic"], 1.4142)
        self.assertEqual(run["reported_geomean_all"], 1.5)

    def test_realistic_failed_checksum_nulls_geomean(self):
        bad = REALISTIC_SYNTHETIC.replace(
            "dbt: 30.00 ms checksum OK",
            "dbt: 30.00 ms checksum FAILED")
        run = ir.parse_results(bad)
        self.assertIsNone(run["geomean_dbt_native_realistic"])
        self.assertIsNotNone(run["geomean_dbt_native_8"])

    def test_old_fixtures_unchanged(self):
        # Build 4-13 fixtures: geomean-8 pinned, realistic absent.
        expect8 = {4: 2.5567, 6: 2.0703, 7: 1.2171, 8: 1.236,
                   9: 1.1574, 10: 1.2193, 11: 1.1634, 12: None,
                   13: 1.1318}
        for build, geo in expect8.items():
            files = list(BENCH.glob(f"results-build{build}-*.txt"))
            self.assertEqual(len(files), 1, build)
            run = ir.parse_results(files[0].read_text())
            self.assertEqual(run["geomean_dbt_native_8"], geo, build)
            self.assertIsNone(run["geomean_dbt_native_realistic"],
                              build)


if __name__ == "__main__":
    unittest.main(verbosity=2)
