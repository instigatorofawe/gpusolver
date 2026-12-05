#!/usr/bin/env python3
"""Tests for the PoC benchmark driver (tools/poc). Python 3 stdlib only.

    python3 tools/poc/test_poc.py                 mock tests (~10 s)
    PFS_DIR=/path/to/pfs python3 tools/poc/test_poc.py     + real postflop-solver smoke run (S3 QsJh2d, 1 run,
                                                  1% target; builds poc_flop there if needed; ~1 min)
    PFS_BIN=/path/to/poc_flop ...                 same, with an already built poc_flop (custom-alloc)

The real-pfs test is skipped when neither PFS_DIR nor PFS_BIN is set. All runs use LOAD_MAX=0 (no load wait)
and ALLOW_BATTERY=1, and write under a temporary directory.
"""
import os
import re
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import poc_common as pc  # noqa: E402
import poc_run  # noqa: E402

MOCK = os.path.join(HERE, "mock_solve.py")
MOCK_PFS = os.path.join(HERE, "mock_poc_flop")
RUN = os.path.join(HERE, "run_poc.sh")


def run_driver(out, args=(), **env):
    e = dict(os.environ)
    for k in ("SPOTS", "FLOPS", "CONTENDERS", "RUNS", "TARGETS", "MAX_ITERS", "OURS_THREADS", "SOLVE_ARGS", "OUT",
              "MOCK_FAIL", "MOCK_NO_EV", "MOCK_EV_BIAS", "MOCK_SPEED", "EV_TOL_PCT", "PFS_DIR"):
        e.pop(k, None)
    e.update({"SOLVE_BIN": MOCK, "PFS_BIN": MOCK_PFS, "LOAD_MAX": "0", "ALLOW_BATTERY": "1", "OUT": out})
    e.update({k: str(v) for k, v in env.items()})
    p = subprocess.run([RUN] + list(args), capture_output=True, text=True, env=e, timeout=900)
    return p.returncode, p.stdout, p.stderr


def read_csv(path):
    return pc.read_csv(path)


class Static(unittest.TestCase):
    def test_ranges_match_test_data_and_poc_flop(self):
        hpp = pc.read_text(os.path.join(ROOT, "tests", "test_data.hpp"))
        oop = re.search(r'kSrpOopRange\s*=\s*"([^"]+)"', hpp).group(1)
        ip = re.search(r'kSrpIpRange\s*=\s*"([^"]+)"', hpp).group(1)
        self.assertEqual(pc.SRP_OOP, oop)
        self.assertEqual(pc.SRP_IP, ip)
        rs = pc.read_text(os.path.join(ROOT, "tools", "pfs_baseline", "poc_flop.rs"))
        self.assertEqual(re.search(r'SRP_OOP: &str = "([^"]+)"', rs).group(1), oop)
        self.assertEqual(re.search(r'SRP_IP: &str = "([^"]+)"', rs).group(1), ip)
        self.assertIn('env_or("POT", %d)' % pc.POT, rs)
        self.assertIn('env_or("STACK", %d)' % pc.STACK, rs)

    def test_parse_result_and_time(self):
        self.assertIsNone(pc.parse_result_line("RESULT a=1\nlater line\n"))
        self.assertEqual(pc.parse_result_line("x\nRESULT a=1 t_0.5=2\n\n"), {"a": "1", "t_0.5": "2"})
        err = "  123  maximum resident set size\n  456  peak memory footprint\n"
        self.assertEqual(pc.parse_time_l(err), ("123", "456"))
        self.assertEqual(pc.parse_targets(" 1, 0.50 ,0.3"), ["1", "0.50", "0.3"])
        self.assertRaises(ValueError, pc.parse_targets, "1,-0.5")

    def test_mock_follows_contract(self):
        p = subprocess.run([MOCK, "--backend", "hybrid", "--no-iso", "--board", "QsJh2h", "--pot", "55", "--stack",
                            "975", "--flop-bet", "33%", "--flop-raise", "", "--targets", "1.0,0.25",
                            "--check-every", "7", "--fine-ratio", "2"], capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        lines = p.stdout.strip().splitlines()
        res = pc.parse_result_line(p.stdout)
        for k in pc.REQUIRED_OURS + pc.target_keys(["1.0", "0.25"]) + pc.OPTIONAL_EV:
            self.assertIn(k, res)
        self.assertEqual((res["backend"], res["iso"], res["check_every"], res["fine_ratio"]), ("hybrid", "0", "7", "2"))
        self.assertTrue(any(re.match(r"^  iter +\d+  solve +[\d.]+s  exploitability [\d.]+% pot$", ln) for ln in lines))
        self.assertLessEqual(float(res["final_pct"]), 0.25)
        self.assertEqual(int(res["it_0.25"]), int(res["iters"]))
        # unknown flags are rejected like a strict CLI
        p = subprocess.run([MOCK, "--bogus"], capture_output=True, text=True)
        self.assertEqual(p.returncode, 2)

    def test_check_result_rejects_mismatch(self):
        c = poc_run.load_config(False)
        res = pc.parse_result_line(subprocess.run(
            [MOCK, "--backend", "cpu", "--board", "QsJh2d", "--pot", "55", "--stack", "975"],
            capture_output=True, text=True).stdout)
        self.assertEqual(poc_run.check_result(c, res, "cpu", "QsJh2d"), "")
        self.assertIn("backend", poc_run.check_result(c, res, "hybrid", "QsJh2d"))
        self.assertIn("flop", poc_run.check_result(c, res, "cpu", "QsJh2h"))
        bad = dict(res, fine_ratio="0")
        self.assertIn("check rule", poc_run.check_result(c, bad, "cpu", "QsJh2d"))
        del bad["t_0.3"]
        self.assertIn("lacks t_0.3", poc_run.check_result(c, bad, "cpu", "QsJh2d"))

    def test_dry_run_full_matrix(self):
        with tempfile.TemporaryDirectory() as d:
            code, out, err = run_driver(os.path.join(d, "r"), ["--dry-run"])
            self.assertEqual(code, 0, err)
            lines = out.strip().splitlines()
            self.assertEqual(len(lines), 2 * 2 * 4 * 3)  # spots x flops x contenders x runs
            # interleaved: all 16 configs per run; contender order rotated by one per run
            self.assertTrue(all(ln.startswith("run 1 ") for ln in lines[:16]))
            self.assertEqual([ln.split()[4] for ln in lines[:4]], ["pfs-fp32", "pfs-c16", "cpu", "hybrid"])
            self.assertEqual([ln.split()[4] for ln in lines[16:20]], ["pfs-c16", "cpu", "hybrid", "pfs-fp32"])
            s4 = [ln for ln in lines if " S4 QsJh2h cpu " in ln][0]
            for frag in ("--flop-bet 33%,75%", "--flop-raise 3x", "--turn-bet 50%,100%", "--river-raise 3x",
                         "--iso", "--targets 1,0.5,0.3", "--check-every 10", "--fine-ratio 1.5", "--max-iters 5000"):
                self.assertIn(frag, s4)
            s3p = [ln for ln in lines if " S3 QsJh2d pfs-c16 " in ln][0]
            for frag in ("FLOP_RAISE=none", "COMPRESS=1", "RAYON_NUM_THREADS=12", "FINE_RATIO=1.5"):
                self.assertIn(frag, s3p)


class EndToEndMock(unittest.TestCase):
    def test_quick(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, so, err = run_driver(out, ["--quick"])
            self.assertEqual(code, 0, err)
            for f in ("report.md", "summary.csv", "speedups.csv", "raw.csv", "meta.json"):
                self.assertTrue(os.path.exists(os.path.join(out, f)), f)
            raw = read_csv(os.path.join(out, "raw.csv"))
            self.assertEqual(len(raw), 2 * 4)
            self.assertTrue(all(r["status"] == "ok" and int(r["max_rss_bytes"]) > 0 for r in raw))
            summ = read_csv(os.path.join(out, "summary.csv"))
            self.assertEqual({(r["flop"], r["contender"]) for r in summ},
                             {(f, c) for f in ("QsJh2d", "QsJh2h") for c in ("pfs-fp32", "pfs-c16", "cpu", "hybrid")})
            sp = read_csv(os.path.join(out, "speedups.csv"))
            self.assertEqual(len(sp), 2)
            for r in sp:
                self.assertEqual(r["best_pfs"], "pfs-fp32")  # mock: fp32 180 ms/iter < c16 190
                self.assertAlmostEqual(float(r["cpu_vs_pfs"]), 3.0, delta=0.15)  # 180 vs 60 ms/iter
                self.assertAlmostEqual(float(r["hybrid_vs_cpu"]), 1.5, delta=0.1)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("PoC benchmark (quick)", rep)
            self.assertIn("Correctness: all checks passed", rep)
            self.assertIn("cpu faster than best pfs in every cell: YES", rep)
            self.assertEqual(pc.read_json(os.path.join(out, "meta.json"))["config"]["targets"], ["1"])
            self.assertEqual(so, pc.read_text(os.path.join(out, "report.md")))  # report printed to stdout

    def test_two_runs_median_min_and_resume_after_failure(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            env = dict(SPOTS="S3", FLOPS="QsJh2d", RUNS=2, TARGETS="1,0.5")
            code, _, err = run_driver(out, MOCK_FAIL="hybrid", **env)
            self.assertEqual(code, 3, err)
            raw = read_csv(os.path.join(out, "raw.csv"))
            self.assertEqual(sorted(r["status"] for r in raw if r["contender"] == "hybrid"), ["fail", "fail"])
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("## Failed runs", rep)
            self.assertIn("hybrid faster than cpu in every cell: n/a (missing data)", rep)
            # refuses to overwrite, then resumes: only the failed runs are redone
            code, _, err = run_driver(out, **env)
            self.assertEqual(code, 1)
            self.assertIn("already holds a run", err)
            code, _, err = run_driver(out, ["--resume", out], **env)
            self.assertEqual(code, 0, err)
            self.assertIn("2 left", err)
            raw = read_csv(os.path.join(out, "raw.csv"))
            self.assertEqual(len(raw), 8)
            self.assertTrue(all(r["status"] == "ok" for r in raw))
            summ = {r["contender"]: r for r in read_csv(os.path.join(out, "summary.csv"))}
            self.assertEqual(summ["cpu"]["n_runs"], "2")
            self.assertEqual(summ["cpu"]["t_0.5"], summ["cpu"]["t_0.5_min"])  # deterministic mock
            self.assertIn("Correctness: all checks passed", pc.read_text(os.path.join(out, "report.md")))

    def test_ev_mismatch_fails_and_missing_ev_is_optional(self):
        with tempfile.TemporaryDirectory() as d:
            env = dict(SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1", CONTENDERS="pfs-fp32 cpu")
            code, _, err = run_driver(os.path.join(d, "bias"), MOCK_EV_BIAS=3.0, **env)
            self.assertEqual(code, 4, err)
            rep = pc.read_text(os.path.join(d, "bias", "report.md"))
            self.assertIn("FAIL (> bound)", rep)
            self.assertIn("1 check(s) FAILED", rep)
            # a fixed tolerance tighter than the bound also catches a small bias
            code, _, err = run_driver(os.path.join(d, "tol"), MOCK_EV_BIAS=0.2, EV_TOL_PCT=0.1, **env)
            self.assertEqual(code, 4, err)
            self.assertIn("FAIL (> EV_TOL_PCT", pc.read_text(os.path.join(d, "tol", "report.md")))
            code, _, err = run_driver(os.path.join(d, "noev"), MOCK_NO_EV=1, **env)
            self.assertEqual(code, 0, err)
            rep = pc.read_text(os.path.join(d, "noev", "report.md"))
            self.assertIn("SKIP (no ev from cpu)", rep)
            self.assertIn("no ev_oop/ev_ip in RESULT", rep)

    def test_unreached_target_is_flagged(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1,0.3",
                                      CONTENDERS="pfs-fp32 cpu", MAX_ITERS=200)
            self.assertEqual(code, 4, err)
            summ = {r["contender"]: r for r in read_csv(os.path.join(out, "summary.csv"))}
            self.assertEqual(summ["cpu"]["t_0.3"], "-1")
            self.assertGreater(float(summ["cpu"]["t_1"]), 0)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("FAIL: 0.3% not reached in 1/1 runs", rep)
            self.assertIn("n/r", rep)


def real_pfs_env():
    if os.environ.get("PFS_BIN"):
        return {"PFS_BIN": os.environ["PFS_BIN"]}
    if os.environ.get("PFS_DIR"):
        return {"PFS_BIN": "", "PFS_DIR": os.environ["PFS_DIR"]}  # run_poc.sh builds poc_flop
    return None


@unittest.skipIf(real_pfs_env() is None, "set PFS_DIR or PFS_BIN for the real postflop-solver smoke run")
class RealPfsSmoke(unittest.TestCase):
    def test_s3_rainbow_1pct(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            env = dict(SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1", CONTENDERS="pfs-fp32 cpu hybrid")
            env.update(real_pfs_env())
            code, _, err = run_driver(out, **env)
            self.assertEqual(code, 0, err)
            raw = {r["contender"]: r for r in read_csv(os.path.join(out, "raw.csv"))}
            pfs = raw["pfs-fp32"]
            self.assertEqual(pfs["status"], "ok")
            # S3 QsJh2d reaches 1% pot at iteration 77 (0.976% pot) with this check rule (tools/pfs_baseline)
            self.assertEqual(pfs["it_1"], "77")
            self.assertEqual(pfs["gap_1"], "1")
            self.assertAlmostEqual(float(pfs["final_pct"]), 0.976, delta=0.002)
            self.assertAlmostEqual(float(pfs["ev_oop"]) + float(pfs["ev_ip"]), 55.0, delta=1e-3)
            # equilibrium value is ~21.38 (S3.pfsref at 0.3%); at 1% pfs must be within 2 x 1% pot of it
            self.assertLess(abs(float(pfs["ev_oop"]) - 21.376917), 2 * 0.0098 * 55)
            self.assertGreater(int(pfs["max_rss_bytes"]), 2 << 30)  # ~2.7 GiB on this spot
            self.assertEqual(pfs["threads"], "12")
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("Correctness: all checks passed", rep)  # mock ev is the S3 reference value
            self.assertIn("custom-alloc", rep)


if __name__ == "__main__":
    unittest.main(verbosity=2)
