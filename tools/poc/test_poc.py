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
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import poc_common as pc  # noqa: E402
import poc_report  # noqa: E402
import poc_run  # noqa: E402

MOCK = os.path.join(HERE, "mock_solve.py")
MOCK_PFS = os.path.join(HERE, "mock_poc_flop")
RUN = os.path.join(HERE, "run_poc.sh")


def run_driver(out, args=(), **env):
    e = dict(os.environ)
    for k in list(e):
        if k.startswith("MOCK_") or k in (
                "SPOTS", "FLOPS", "CONTENDERS", "RUNS", "TARGETS", "MAX_ITERS", "OURS_THREADS", "SOLVE_ARGS", "OUT",
                "EV_TOL_PCT", "ITER_TOL", "MIN_GAIN", "BR_TOL", "CPU_DROP", "LOAD_TIMEOUT", "ALLOW_NO_EV",
                "FORCE_MIXED", "PFS_DIR", "PFS_ALLOC",
                "PFS_THREADS"):
            e.pop(k, None)
    e.update({"SOLVE_BIN": MOCK, "PFS_BIN": MOCK_PFS, "LOAD_MAX": "0", "THERM_MAX": "-1", "ALLOW_BATTERY": "1",
              "OUT": out})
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
        # unknown flags are rejected like a strict CLI, and so is --ref with spot flags (as solve_ref does)
        p = subprocess.run([MOCK, "--bogus"], capture_output=True, text=True)
        self.assertEqual(p.returncode, 2)
        p = subprocess.run([MOCK, "--ref", "x.pfsref", "--board", "QsJh2d"], capture_output=True, text=True)
        self.assertEqual(p.returncode, 2)
        self.assertIn("--ref excludes", p.stderr)

    def test_time_parsing(self):
        err = "solver noise\n       16.49 real       180.05 user         1.06 sys\n  123  maximum resident set size\n"
        self.assertEqual(pc.parse_time_cpu(err), (16.49, 180.05, 1.06))
        self.assertIsNone(pc.parse_time_cpu("nothing"))
        self.assertAlmostEqual(poc_run.unaccounted({"build_s": "0.04", "solve_s": "12.87", "br_calls": "19",
                                                    "br_ms_per_call": "177"}, 16.49), 0.217, places=3)
        self.assertIn(poc_run.thermal_pressure(), (None, 0, 1, 2, 3, 4))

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
        # malformed values are reported, never raised
        for k, v in (("iso", "auto"), ("check_every", "ten"), ("fine_ratio", "x"), ("t_1", "soon"), ("it_0.5", "1.5"),
                     ("gap_0.3", ""), ("solve_s", "nan"), ("ev_oop", "?"), ("threads", "all")):
            self.assertIn("%s=%s is malformed" % (k, v), poc_run.check_result(c, dict(res, **{k: v}), "cpu", "QsJh2d"))
        # threads must echo OURS_THREADS when set
        self.assertEqual(poc_run.check_result(dict(c, ours_threads=res["threads"]), res, "cpu", "QsJh2d"), "")
        self.assertIn("OURS_THREADS", poc_run.check_result(dict(c, ours_threads="3"), res, "cpu", "QsJh2d"))
        # pfs: alloc and threads are checked
        pres = pc.parse_result_line(subprocess.run([MOCK_PFS], capture_output=True, text=True,
                                                   env=dict(os.environ, RAYON_NUM_THREADS="12")).stdout)
        self.assertEqual(poc_run.check_result(c, pres, "pfs-fp32", "QsJh2d"), "")
        self.assertIn("alloc=system", poc_run.check_result(c, dict(pres, alloc="system"), "pfs-fp32", "QsJh2d"))
        self.assertEqual(poc_run.check_result(dict(c, pfs_alloc="system"), dict(pres, alloc="system"), "pfs-fp32",
                                              "QsJh2d"), "")
        self.assertIn("PFS_THREADS", poc_run.check_result(c, dict(pres, threads="8"), "pfs-fp32", "QsJh2d"))
        self.assertIn("lacks alloc", poc_run.check_result(c, {k: v for k, v in pres.items() if k != "alloc"},
                                                          "pfs-fp32", "QsJh2d"))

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
                         "--iso", "--targets 1,0.5,0.3", "--check-every 10", "--fine-ratio 1.5", "--max-iters 5000",
                         "--check-rule fine"):
                self.assertIn(frag, s4)
            s3p = [ln for ln in lines if " S3 QsJh2d pfs-c16 " in ln][0]
            for frag in ("FLOP_RAISE=none", "COMPRESS=1", "RAYON_NUM_THREADS=12", "FINE_RATIO=1.5"):
                self.assertIn(frag, s3p)

    def test_warmup_uses_configured_fine_ratio(self):
        c = poc_run.load_config(False)
        cmd, _ = poc_run.ours_cmd(c, "S3", "QsJh2d", "cpu", True)
        self.assertEqual(cmd[cmd.index("--fine-ratio") + 1], "1.5")
        self.assertEqual(cmd[cmd.index("--max-iters") + 1], "10")
        _, e = poc_run.pfs_cmd(c, "S3", "QsJh2d", 0, True)
        self.assertEqual(e["FINE_RATIO"], "1.5")


def synth_row(contender, kind, t, run=1, build_s=0.05, status="ok", cpu_util="8.0"):
    """A raw.csv row for report unit tests (one target "1")."""
    return {"run": str(run), "spot": "S3", "flop": "QsJh2d", "contender": contender, "kind": kind,
            "backend": contender if kind == "ours" else "pfs", "compress": "1" if contender == "pfs-c16" else "0",
            "iso": "1", "status": status, "final_pct": "0.99", "load1": "1.0", "build_s": str(build_s),
            "t_1": str(t), "it_1": "77", "gap_1": "1", "cpu_util": cpu_util}


class ReportUnits(unittest.TestCase):
    def test_best_pfs_is_chosen_per_statistic(self):
        rows = [synth_row("pfs-fp32", "pfs", 10.0, i) for i in (1, 2, 3)]
        rows += [synth_row("pfs-c16", "pfs", v, i) for i, v in ((1, 10.1), (2, 10.1), (3, 8.0))]
        rows += [synth_row("cpu", "ours", 9.5, i) for i in (1, 2, 3)]
        summ = poc_report.aggregate(rows, ["1"])
        r = poc_report.speedup_rows(summ, ["S3"], ["QsJh2d"], ["1"])[0]
        self.assertEqual(r["best_pfs"], "pfs-fp32")  # lower median
        self.assertAlmostEqual(r["cpu_vs_pfs"], 10.0 / 9.5)
        self.assertAlmostEqual(r["cpu_vs_pfs_min"], 8.0 / 9.5)  # c16's min, not fp32's
        self.assertAlmostEqual(r["cpu_vs_pfs_setup_min"], 8.05 / 9.55)

    def test_setup_time_statistics(self):
        rows = [synth_row("cpu", "ours", 5.0, i, build_s=0.1) for i in (1, 2, 3)]
        rows += [synth_row("hybrid", "ours", v, i, build_s=b) for i, v, b in ((1, 3.0, 2.0), (2, 3.2, 1.5),
                                                                              (3, 3.1, 2.5))]
        summ = poc_report.aggregate(rows, ["1"])
        self.assertAlmostEqual(summ[("S3", "QsJh2d", "hybrid")]["tsetup_1"], 5.0)
        self.assertAlmostEqual(summ[("S3", "QsJh2d", "hybrid")]["tsetup_1_min"], 4.7)
        r = poc_report.speedup_rows(summ, ["S3"], ["QsJh2d"], ["1"])[0]
        self.assertGreater(r["hybrid_vs_cpu"], 1.5)
        self.assertLess(r["hybrid_vs_cpu_setup"], 1.10)

    def test_state_check_flags_load_thermal_and_cpu_outliers(self):
        rows = [synth_row("cpu", "ours", 5.0, 1), synth_row("cpu", "ours", 5.0, 2, status="ok+loadtimeout"),
                synth_row("cpu", "ours", 5.0, 3, cpu_util="4.0"),
                synth_row("pfs-fp32", "pfs", 9.0, 1, status="ok+thermal")]
        summ = poc_report.aggregate(rows, ["1"])
        notes, n = poc_report.state_check(summ, "S3", "QsJh2d", ["pfs-fp32", "cpu"], 0.25)
        self.assertEqual(n, 3)
        self.assertTrue(any("cpu run(s) 2 started above LOAD_MAX" in x for x in notes), notes)
        self.assertTrue(any("cpu run(s) 3 with CPU utilization" in x for x in notes), notes)
        self.assertTrue(any("pfs-fp32 run(s) 1 under thermal pressure" in x for x in notes), notes)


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
            self.assertIn("hybrid at least 1.10x faster than cpu in every cell (MIN_GAIN): YES", rep)
            self.assertIn("Cross-checks: correctness passed; iterations to target (ours vs pfs, cpu vs hybrid; "
                          "ITER_TOL 15%): agree; time accounting: ok; best response hybrid vs cpu (BR_TOL 15%): ok; "
                          "machine state: ok; failed runs: 0", rep)
            self.assertNotIn("NOT verified", rep)
            self.assertIn("custom-alloc build, 12 threads", rep)
            self.assertIn("incl. setup", rep)
            self.assertIn("Peak memory, GiB", rep)
            for r in raw:  # the mock sleeps for what it reports: accounting closes, as for a real solver
                self.assertLess(abs(float(r["unaccounted_s"])), 0.5, r)
                self.assertNotEqual(r["cpu_util"], "")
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
            self.assertIn("8 timed runs, 2 failed;", rep)
            self.assertIn("hybrid at least 1.10x faster than cpu in every cell (MIN_GAIN): n/a (missing data)", rep)
            self.assertIn("NOT verified", rep)
            # refuses to overwrite, then resumes: only the failed runs are redone
            code, _, err = run_driver(out, **env)
            self.assertEqual(code, 1)
            self.assertIn("already holds a run", err)
            code, _, err = run_driver(out, ["--resume", out], **env)
            self.assertEqual(code, 0, err)
            self.assertIn("2 left", err)
            raw = read_csv(os.path.join(out, "raw.csv"))
            self.assertEqual(len(raw), 10)  # the failed attempts stay as history
            self.assertEqual([r["status"] for r in raw].count("fail"), 2)
            logs = os.listdir(os.path.join(out, "logs"))
            self.assertIn("S3_QsJh2d_hybrid_run1.err", logs)  # failed attempt's logs kept
            self.assertIn("S3_QsJh2d_hybrid_run1_try1.err", logs)
            summ = {r["contender"]: r for r in read_csv(os.path.join(out, "summary.csv"))}
            self.assertEqual(summ["cpu"]["n_runs"], "2")
            self.assertEqual(summ["hybrid"]["n_runs"], "2")
            self.assertEqual(summ["hybrid"]["n_ok"], "2")
            self.assertEqual(summ["cpu"]["t_0.5"], summ["cpu"]["t_0.5_min"])  # deterministic mock
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("Correctness: all checks passed", rep)
            self.assertIn("8 timed runs, 0 failed, 2 earlier attempt(s) superseded by --resume", rep)
            self.assertIn("fail (superseded)", rep)

    def test_resume_refuses_changed_binary(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            solve = os.path.join(d, "solve")
            shutil.copy2(MOCK, solve)
            env = dict(SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1", CONTENDERS="pfs-fp32 cpu hybrid",
                       SOLVE_BIN=solve)
            code, _, err = run_driver(out, MOCK_FAIL="hybrid", **env)
            self.assertEqual(code, 3, err)
            with open(solve, "a") as f:
                f.write("# rebuilt\n")
            code, _, err = run_driver(out, ["--resume", out], **env)
            self.assertEqual(code, 1, err)
            self.assertIn("binary changed", err)
            code, _, err = run_driver(out, ["--resume", out], FORCE_MIXED=1, **env)
            self.assertEqual(code, 0, err)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("MIXED BINARIES: bench/solve", rep)
            raw = read_csv(os.path.join(out, "raw.csv"))
            self.assertEqual(len({r["bin_sha256"] for r in raw if r["kind"] == "ours" and r["status"] == "ok"}), 2)

    def test_ev_mismatch_fails_and_missing_ev_is_incomplete(self):
        with tempfile.TemporaryDirectory() as d:
            env = dict(SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1", CONTENDERS="pfs-fp32 cpu")
            code, _, err = run_driver(os.path.join(d, "bias"), MOCK_EV_BIAS=3.0, **env)
            self.assertEqual(code, 4, err)
            rep = pc.read_text(os.path.join(d, "bias", "report.md"))
            self.assertIn("FAIL (> bound)", rep)
            self.assertIn("1 check(s) FAILED", rep)
            # the default empirical tolerance (EV_TOL_PCT 0.1% pot) catches a bias well inside the bound
            code, _, err = run_driver(os.path.join(d, "tol"), MOCK_EV_BIAS=0.2, **env)
            self.assertEqual(code, 4, err)
            rep = pc.read_text(os.path.join(d, "tol", "report.md"))
            self.assertIn("FAIL (> EV_TOL_PCT 0.1%)", rep)
            self.assertIn("NOT verified", rep)
            code, _, err = run_driver(os.path.join(d, "tol0"), MOCK_EV_BIAS=0.2, EV_TOL_PCT=0, **env)
            self.assertEqual(code, 0, err)  # 0 = off: only the rigorous bound (~2.2 chips at 1%)
            # missing EVs: INCOMPLETE, exit 5 unless ALLOW_NO_EV=1
            code, _, err = run_driver(os.path.join(d, "noev"), MOCK_NO_EV=1, **env)
            self.assertEqual(code, 5, err)
            self.assertIn("ALLOW_NO_EV=1", err)
            rep = pc.read_text(os.path.join(d, "noev", "report.md"))
            self.assertIn("SKIP = INCOMPLETE (no ev from cpu)", rep)
            self.assertIn("Correctness: INCOMPLETE (EV cross-check skipped for cpu)", rep)
            self.assertIn("Cross-checks: correctness INCOMPLETE (EV cross-check skipped for cpu)", rep)
            self.assertNotIn("all checks passed", rep)
            code, _, err = run_driver(os.path.join(d, "noev2"), ["--quick"], MOCK_NO_EV=1, ALLOW_NO_EV=1, **env)
            self.assertEqual(code, 0, err)
            self.assertIn("INCOMPLETE", pc.read_text(os.path.join(d, "noev2", "report.md")))

    def test_iteration_and_accounting_warnings(self):
        with tempfile.TemporaryDirectory() as d:
            env = dict(SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1,0.5", CONTENDERS="pfs-fp32 cpu hybrid")
            # cpu needs ~40% more iterations than pfs, and hybrid hides 1.5 s outside its reported times
            code, _, err = run_driver(os.path.join(d, "w"), MOCK_CONV="cpu=1.3", MOCK_HIDDEN_S="hybrid=1.5",
                                      EV_TOL_PCT=0, **env)
            self.assertEqual(code, 0, err)  # warnings do not change the exit code
            self.assertIn("iteration-agreement", err)
            rep = pc.read_text(os.path.join(d, "w", "report.md"))
            self.assertRegex(rep, r"pfs-fp32 vs cpu .*WARN: differ by > 15% at 1%, 0.5%")
            self.assertRegex(rep, r"cpu vs hybrid .*WARN")
            self.assertRegex(rep, r"pfs-fp32 vs hybrid .*\| ok")
            self.assertIn("iterations to target (ours vs pfs, cpu vs hybrid; ITER_TOL 15%): 2 WARN", rep)
            self.assertIn("WARN: hybrid unaccounted", rep)
            self.assertIn("time accounting: 1 WARN", rep)
            self.assertIn("NOT verified", rep)

    def test_solve_time_hidden_in_best_response_is_flagged(self):
        # hybrid reports half of its solve time as best-response time (total unchanged): the accounting check
        # cannot see it, the best-response check must
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1",
                                      CONTENDERS="pfs-fp32 cpu hybrid", MOCK_BR_SHIFT="hybrid=0.5",
                                      MOCK_TIME_SCALE=0.1)
            self.assertEqual(code, 0, err)
            self.assertIn("best-response warning", err)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("time accounting: ok", rep)
            self.assertIn("best response hybrid vs cpu (BR_TOL 15%): 1 WARN", rep)
            self.assertIn("WARN: hybrid best response", rep)
            self.assertIn("NOT verified", rep)
            code, _, err = run_driver(os.path.join(d, "r2"), SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1",
                                      CONTENDERS="cpu hybrid", MOCK_BR_SHIFT="hybrid=0.5", MOCK_TIME_SCALE=0.1,
                                      BR_TOL=10, ALLOW_NO_EV=1)
            self.assertNotIn("best-response warning", err)

    def test_setup_time_counts_in_criteria(self):
        # hybrid's solve is 1.5x faster but it spends 2 s more in setup: solve + setup is slower than cpu's
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1",
                                      CONTENDERS="pfs-fp32 cpu hybrid", MOCK_BUILD_S="hybrid=2.0")
            self.assertEqual(code, 0, err)
            sp = read_csv(os.path.join(out, "speedups.csv"))[0]
            self.assertGreater(float(sp["hybrid_vs_cpu"]), 1.4)
            self.assertLess(float(sp["hybrid_vs_cpu_setup"]), 1.0)
            self.assertLess(float(sp["hybrid_vs_cpu_setup_min"]), 1.0)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("hybrid at least 1.10x faster than cpu in every cell (MIN_GAIN): NO", rep)
            self.assertIn("cpu faster than best pfs in every cell: YES", rep)

    def test_load_timeout_marks_criteria_unverified(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1",
                                      CONTENDERS="pfs-fp32 cpu", LOAD_MAX=0.001, LOAD_TIMEOUT=0)
            self.assertEqual(code, 0, err)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("machine state: 2 run(s) flagged", rep)
            self.assertIn("cpu run(s) 1 started above LOAD_MAX", rep)
            self.assertIn("NOT verified", rep)

    def test_hybrid_gain_below_min_gain(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1",
                                      CONTENDERS="pfs-fp32 cpu hybrid", MOCK_SPEED="hybrid=1.4")
            self.assertEqual(code, 0, err)
            rep = pc.read_text(os.path.join(out, "report.md"))
            self.assertIn("hybrid vs cpu: faster in 1/1 cells", rep)  # 1.07x: faster, but within noise
            self.assertIn("hybrid at least 1.10x faster than cpu in every cell (MIN_GAIN): NO", rep)

    def test_malformed_result_is_recorded_not_fatal(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1",
                                      CONTENDERS="cpu hybrid", MOCK_SET="iso=auto")
            self.assertEqual(code, 3, err)
            self.assertIn("iso=auto is malformed", err)
            raw = read_csv(os.path.join(out, "raw.csv"))
            self.assertEqual([r["status"] for r in raw], ["badresult", "badresult"])
            self.assertTrue(os.path.exists(os.path.join(out, "report.md")))

    def test_pfs_alloc_mismatch_is_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1", CONTENDERS="pfs-fp32",
                                      MOCK_PFS_ALLOC="system")
            self.assertEqual(code, 3, err)
            self.assertIn("alloc=system, expected custom", err)

    def test_unreached_target_is_flagged(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "r")
            code, _, err = run_driver(out, SPOTS="S3", FLOPS="QsJh2d", RUNS=1, TARGETS="1,0.3",
                                      CONTENDERS="pfs-fp32 cpu", MAX_ITERS=150)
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
            self.assertEqual(pfs["alloc"], "custom")
            # pfs's own timing closes: wall = build + solve + best response + ~0.2 s (start-up, EV, exit)
            self.assertGreater(float(pfs["unaccounted_s"]), 0.0)
            self.assertLess(float(pfs["unaccounted_s"]), 1.0)
            self.assertGreater(float(pfs["cpu_util"]), 4.0)  # 12 threads busy most of the time
            rep = pc.read_text(os.path.join(out, "report.md"))
            # mock ev is the S3 reference value; mock iterations follow pfs's on S3
            self.assertIn("Correctness: all checks passed", rep)
            self.assertIn("ITER_TOL 15%): agree", rep)
            self.assertIn("custom-alloc build, 12 threads", rep)


if __name__ == "__main__":
    unittest.main(verbosity=2)
