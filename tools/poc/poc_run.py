#!/usr/bin/env python3
"""PoC benchmark driver (docs/PLAN.md section 0). Normally started by run_poc.sh, which builds pfs first.

    poc_run.py [--quick] [--dry-run]        configuration from environment variables (README.md)
    poc_run.py --resume results/<run>       finish an interrupted run (its meta.json config is reused)

Runs every (spot, flop, contender) config RUNS times, interleaved: run 1 of every config, then run 2, ...,
with the contender order rotated by one per run. Before a config's first timed run it does WARMUP discarded
runs of WARMUP_ITERS iterations. Before every timed run it waits until the 1-minute load average is below
LOAD_MAX (at most LOAD_TIMEOUT seconds, then it proceeds and flags the run) and records load, power source
and thermal state. Every run is a fresh process under /usr/bin/time -l (peak RSS / footprint). Writes
<out>/meta.json, <out>/raw.csv (one row per timed run, appended as runs finish), <out>/logs/, then calls
poc_report.py for <out>/summary.csv, <out>/speedups.csv and <out>/report.md.

Exit code: 0 ok, 1 setup error, 3 some run failed, 4 runs ok but a correctness check failed.
"""
import argparse
import csv
import datetime
import hashlib
import json
import os
import shlex
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import poc_common as pc  # noqa: E402
import poc_report  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))

BASE_COLS = ["spot", "flop", "contender", "kind", "backend", "compress", "iso", "run", "status", "exit_code",
             "wall_s", "load1", "load_wait_s", "power", "therm", "threads", "iters", "solve_s", "ms_per_iter",
             "final_pct", "br_calls", "br_ms_per_call", "mem_bytes", "build_s", "max_rss_bytes",
             "peak_footprint_bytes", "ev_oop", "ev_ip", "check_every", "fine_ratio"]


def log(msg):
    sys.stderr.write("poc: %s\n" % msg)
    sys.stderr.flush()


def sh(cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=30).stdout
    except (OSError, subprocess.SubprocessError):
        return ""


# ---------------------------------------------------------------------------------------------- machine state
def power_source():
    """('AC' | 'battery' | 'unknown', first line of pmset -g batt)."""
    out = sh(["pmset", "-g", "batt"])
    first = out.splitlines()[0] if out else ""
    if "AC Power" in first:
        return "AC", out.strip()
    if "Battery Power" in first:
        return "battery", out.strip()
    return "unknown", out.strip()


def thermal_state():
    """'nominal' when pmset -g therm reports no warning, else its lines condensed (CSV-safe)."""
    out = sh(["pmset", "-g", "therm"])
    lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
    if not lines:
        return "unknown"
    notable = [ln for ln in lines if not (ln.startswith("Note: No ") and ln.endswith("recorded"))]
    if not notable:
        return "nominal"
    return "; ".join(notable).replace(",", " ")


def power_mode():
    out = sh(["pmset", "-g"])
    modes = {}
    for ln in out.splitlines():
        p = ln.split()
        if len(p) >= 2 and p[0] in ("powermode", "lowpowermode"):
            modes[p[0]] = p[1]
    return modes


def wait_for_load(load_max, timeout, cooldown):
    """Sleeps until the 1-minute load average < load_max. Returns (load1, waited_s, timed_out)."""
    if cooldown > 0:
        time.sleep(cooldown)
    t0 = time.time()
    announced = False
    while True:
        load1 = os.getloadavg()[0]
        if load_max <= 0 or load1 < load_max:
            return load1, time.time() - t0, False
        if time.time() - t0 >= timeout:
            log("WARNING: load %.2f still >= LOAD_MAX %.2f after %.0f s; running anyway (flagged)"
                % (load1, load_max, timeout))
            return load1, time.time() - t0, True
        if not announced:
            log("waiting for load average < %.2f (now %.2f)" % (load_max, load1))
            announced = True
        time.sleep(5)


def file_info(path):
    if not path or not os.path.exists(path):
        return {"path": path, "exists": False}
    st = os.stat(path)
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return {"path": path, "exists": True, "size": st.st_size, "sha256": h.hexdigest()[:16],
            "mtime": datetime.datetime.fromtimestamp(st.st_mtime).isoformat(timespec="seconds")}


def git_info(path):
    def g(*a):
        return sh(["git", "-C", path] + list(a)).strip()
    if not g("rev-parse", "--git-dir"):
        return {}
    return {"commit": g("rev-parse", "--short", "HEAD"), "branch": g("rev-parse", "--abbrev-ref", "HEAD"),
            "dirty": bool(g("status", "--porcelain", "--untracked-files=no")),
            "commit_time": g("log", "-1", "--format=%ct")}


def pfs_git_info(pfs_dir, pfs_bin):
    """git_info of the postflop-solver clone holding pfs_dir or pfs_bin (empty for anything else, e.g. a mock)."""
    start = pfs_dir or (os.path.dirname(os.path.abspath(pfs_bin)) if pfs_bin else "")
    if not start or not os.path.isdir(start):
        return {}
    top = sh(["git", "-C", start, "rev-parse", "--show-toplevel"]).strip()
    try:
        if 'name = "postflop-solver"' not in pc.read_text(os.path.join(top, "Cargo.toml")):
            return {}
    except OSError:
        return {}
    return dict(git_info(top), path=top)


def machine_state():
    power, batt = power_source()
    return {
        "time": datetime.datetime.now().isoformat(timespec="seconds"),
        "host_model": sh(["sysctl", "-n", "hw.model"]).strip(),
        "cpu": sh(["sysctl", "-n", "machdep.cpu.brand_string"]).strip(),
        "ncpu": os.cpu_count(),
        "mem_bytes": sh(["sysctl", "-n", "hw.memsize"]).strip(),
        "macos": sh(["sw_vers", "-productVersion"]).strip(),
        "power": power, "pmset_batt": batt, "therm": thermal_state(), "power_mode": power_mode(),
        "loadavg": list(os.getloadavg()),
        "top_cpu": sh(["ps", "-Ao", "pcpu,comm", "-r"]).splitlines()[:8],
    }


# ---------------------------------------------------------------------------------------------- configuration
def env(name, default, quick=None, is_quick=False):
    v = os.environ.get(name)
    if v is not None and v != "":
        return v
    return quick if (is_quick and quick is not None) else default


def load_config(quick):
    c = {
        "quick": quick,
        "solve_bin": env("SOLVE_BIN", os.path.join(ROOT, "build", "bench", "solve")),
        "pfs_bin": env("PFS_BIN", ""),
        "pfs_build": env("PFS_BUILD", "custom-alloc"),
        "pfs_dir": env("PFS_DIR", ""),
        "spots": env("SPOTS", "S3 S4", "S3", quick).replace(",", " ").split(),
        "flops": env("FLOPS", "QsJh2d QsJh2h").replace(",", " ").split(),
        "contenders": env("CONTENDERS", " ".join(pc.DEFAULT_CONTENDERS)).replace(",", " ").split(),
        "runs": int(env("RUNS", "3", "1", quick)),
        "targets": pc.parse_targets(env("TARGETS", "1,0.5,0.3", "1", quick)),
        "max_iters": int(env("MAX_ITERS", "5000")),
        "check_every": int(env("CHECK_EVERY", "10")),
        "fine_ratio": env("FINE_RATIO", "1.5"),
        "pfs_threads": int(env("PFS_THREADS", "12")),
        "ours_threads": env("OURS_THREADS", ""),
        "iso": pc.as_bool(env("ISO", "1")),
        "solve_args": shlex.split(env("SOLVE_ARGS", "")),
        "solve_args_backend": {b: shlex.split(env("SOLVE_ARGS_" + b.upper(), "")) for b in ("cpu", "hybrid", "ref")},
        "warmup": int(env("WARMUP", "1")),
        "warmup_iters": int(env("WARMUP_ITERS", "10")),
        "load_max": float(env("LOAD_MAX", "2.5")),
        "load_timeout": float(env("LOAD_TIMEOUT", "600")),
        "cooldown": float(env("COOLDOWN", "0")),
        "run_timeout": float(env("RUN_TIMEOUT", "7200")),
        "allow_battery": pc.as_bool(env("ALLOW_BATTERY", "0")),
        "ev_tol_pct": env("EV_TOL_PCT", ""),
    }
    float(c["fine_ratio"])
    for s in c["spots"]:
        if s not in pc.SPOTS:
            raise ValueError("unknown spot %s (known: %s)" % (s, " ".join(pc.SPOTS)))
    for k in c["contenders"]:
        if k not in pc.CONTENDERS:
            raise ValueError("unknown contender %s (known: %s)" % (k, " ".join(pc.CONTENDERS)))
    for f in c["flops"]:
        if len(f) != 6:
            raise ValueError("bad flop " + f)
    if c["runs"] < 1 or c["check_every"] < 1 or c["max_iters"] < 1:
        raise ValueError("RUNS, CHECK_EVERY and MAX_ITERS must be >= 1")
    return c


def raw_columns(targets):
    return BASE_COLS + pc.target_keys(targets) + ["log"]


# ---------------------------------------------------------------------------------------------- commands
def nospace(sizes):
    return ",".join(s.strip() for s in sizes.split(",") if s.strip())


def ours_cmd(c, spot, flop, backend, warm):
    s = pc.SPOTS[spot]
    cmd = [c["solve_bin"], "--backend", backend, "--iso" if c["iso"] else "--no-iso",
           "--board", flop, "--pot", str(pc.POT), "--stack", str(pc.STACK),
           "--flop-bet", nospace(s["flop_bet"]), "--flop-raise", nospace(s["flop_raise"])]
    for street in ("turn", "river"):
        cmd += ["--%s-bet" % street, nospace(s["later_bet"]), "--%s-raise" % street, nospace(s["later_raise"])]
    cmd += ["--thresholds", pc.THRESHOLDS, "--oop-range", pc.SRP_OOP, "--ip-range", pc.SRP_IP,
            "--targets", ",".join(c["targets"])]
    if warm:
        cmd += ["--max-iters", str(c["warmup_iters"]), "--check-every", str(c["warmup_iters"]), "--fine-ratio", "0"]
    else:
        cmd += ["--max-iters", str(c["max_iters"]), "--check-every", str(c["check_every"]),
                "--fine-ratio", c["fine_ratio"]]
    if c["ours_threads"]:
        cmd += ["--threads", c["ours_threads"]]
    return cmd + c["solve_args"] + c["solve_args_backend"].get(backend, []), None


def pfs_cmd(c, spot, flop, compress, warm):
    s = pc.SPOTS[spot]
    e = dict(os.environ)
    e.update({"FLOP": flop, "FLOP_BET": s["flop_bet"], "FLOP_RAISE": s["flop_raise"] or "none",
              "LATER_BET": s["later_bet"], "LATER_RAISE": s["later_raise"] or "none",
              "POT": str(pc.POT), "STACK": str(pc.STACK), "COMPRESS": str(compress),
              "TARGETS": ",".join(c["targets"]), "RAYON_NUM_THREADS": str(c["pfs_threads"])})
    if warm:
        e.update({"MAX_ITERS": str(c["warmup_iters"]), "CHECK_EVERY": str(c["warmup_iters"]), "FINE_RATIO": "0"})
    else:
        e.update({"MAX_ITERS": str(c["max_iters"]), "CHECK_EVERY": str(c["check_every"]),
                  "FINE_RATIO": c["fine_ratio"]})
    return [c["pfs_bin"]], e


def command(c, spot, flop, name, warm):
    d = pc.CONTENDERS[name]
    if d["kind"] == "pfs":
        return pfs_cmd(c, spot, flop, d["compress"], warm)
    return ours_cmd(c, spot, flop, d["backend"], warm)


def execute(cmd, env_, log_base, timeout):
    """Runs cmd under /usr/bin/time -l in its own process group. Returns (status, exit_code, wall_s, out, err)."""
    with open(log_base + ".cmd", "w") as f:
        f.write(" ".join(shlex.quote(a) for a in cmd) + "\n")
    t0 = time.time()
    with open(log_base + ".out", "w") as fo, open(log_base + ".err", "w") as fe:
        p = subprocess.Popen(["/usr/bin/time", "-l"] + cmd, stdout=fo, stderr=fe, env=env_, start_new_session=True)
        status = None
        try:
            p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            status = "timeout"
        except KeyboardInterrupt:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
            raise
        if status == "timeout":
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
    wall = time.time() - t0
    out = pc.read_text(log_base + ".out")
    err = pc.read_text(log_base + ".err")
    if status is None:
        status = "ok" if p.returncode == 0 else "fail"
    return status, p.returncode, wall, out, err


def check_result(c, res, name, flop):
    """Validates a RESULT dict against the request. Returns an error string or ''."""
    d = pc.CONTENDERS[name]
    req = (pc.REQUIRED_PFS if d["kind"] == "pfs" else pc.REQUIRED_OURS) + pc.target_keys(c["targets"])
    missing = [k for k in req if k not in res]
    if missing:
        return "RESULT lacks " + " ".join(missing)
    if res["flop"] != flop:
        return "RESULT flop=%s, asked %s" % (res["flop"], flop)
    if int(res["check_every"]) != c["check_every"] or abs(float(res["fine_ratio"]) - float(c["fine_ratio"])) > 1e-9:
        return "RESULT check rule every%s+fine%s, asked every%d+fine%s" % (
            res["check_every"], res["fine_ratio"], c["check_every"], c["fine_ratio"])
    if d["kind"] == "pfs":
        if int(res["compress"]) != d["compress"]:
            return "RESULT compress=%s, asked %d" % (res["compress"], d["compress"])
    else:
        if res["backend"] != d["backend"]:
            return "RESULT backend=%s, asked %s" % (res["backend"], d["backend"])
        if pc.as_bool(res["iso"]) != c["iso"]:
            return "RESULT iso=%s, asked %d" % (res["iso"], c["iso"])
    for k in ("iters", "solve_s", "final_pct"):
        if pc.to_float(res[k]) is None:
            return "RESULT %s=%s is not a number" % (k, res[k])
    return ""


# ---------------------------------------------------------------------------------------------- main
def make_plan(c):
    """[(run, spot, flop, contender)], interleaved: all configs per run; contender order rotated per run."""
    plan = []
    n = len(c["contenders"])
    for run in range(1, c["runs"] + 1):
        rot = (run - 1) % n if n else 0
        order = c["contenders"][rot:] + c["contenders"][:rot]
        for spot in c["spots"]:
            for flop in c["flops"]:
                for name in order:
                    plan.append((run, spot, flop, name))
    return plan


def preflight(c):
    """Returns a list of fatal errors; logs warnings."""
    errs = []
    kinds = {pc.CONTENDERS[k]["kind"] for k in c["contenders"]}
    if "ours" in kinds and not os.access(c["solve_bin"], os.X_OK):
        errs.append("SOLVE_BIN %s is not an executable (build bench/solve, or set SOLVE_BIN)" % c["solve_bin"])
    if "pfs" in kinds and not os.access(c["pfs_bin"] or "", os.X_OK):
        errs.append("PFS_BIN %r is not an executable (run_poc.sh builds it from PFS_DIR)" % c["pfs_bin"])
    power, _ = power_source()
    if power == "battery":
        if c["allow_battery"]:
            log("WARNING: running on battery power (ALLOW_BATTERY=1); timings are not authoritative")
        else:
            errs.append("on battery power: connect AC power (or ALLOW_BATTERY=1 for a non-authoritative run)")
    elif power != "AC":
        log("WARNING: power source unknown")
    if power_mode().get("powermode") == "1" or power_mode().get("lowpowermode") == "1":
        log("WARNING: low power mode is on; timings are not authoritative")
    return errs


def main(argv):
    ap = argparse.ArgumentParser(description="PoC benchmark driver (configuration: environment variables, "
                                 "see tools/poc/README.md)")
    ap.add_argument("--quick", action="store_true", help="S3 only, 1 run, 1%% target (unless set in the env)")
    ap.add_argument("--dry-run", action="store_true", help="print the timed-run commands and exit")
    ap.add_argument("--resume", metavar="DIR", help="finish an interrupted run in DIR (reuses its meta.json)")
    a = ap.parse_args(argv)
    quick, dry = a.quick, a.dry_run
    resume = os.path.abspath(a.resume) if a.resume else None

    done_keys = set()
    try:
        if resume:
            meta = pc.read_json(os.path.join(resume, "meta.json"))
            c = meta["config"]
            out = resume
            rows = pc.read_csv(os.path.join(out, "raw.csv"))
            keep = [r for r in rows if r["status"].startswith("ok")]
            done_keys = {(int(r["run"]), r["spot"], r["flop"], r["contender"]) for r in keep}
            meta.setdefault("resumed", []).append(machine_state())
        else:
            c = load_config(quick)
            stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
            out = os.path.abspath(env("OUT", os.path.join(ROOT, "results", ("poc_quick_" if quick else "poc_") + stamp)))
            meta = {"config": c, "machine": machine_state(), "git": git_info(ROOT),
                    "solve_bin": file_info(c["solve_bin"]), "pfs_bin": file_info(c["pfs_bin"]),
                    "pfs_git": pfs_git_info(c["pfs_dir"], c["pfs_bin"])}
            keep = []
            if os.path.exists(os.path.join(out, "raw.csv")):
                raise ValueError("%s already holds a run (use --resume, or another OUT)" % out)
    except (ValueError, OSError, KeyError) as e:
        log("configuration error: %s" % e)
        return 1

    plan = make_plan(c)
    todo = [p for p in plan if p not in done_keys]
    log("%d timed runs (%d configs x %d runs)%s; output %s" % (
        len(plan), len(plan) // c["runs"], c["runs"], ", %d left" % len(todo) if resume else "", out))
    if dry:
        for run, spot, flop, name in todo:
            cmd, e = command(c, spot, flop, name, False)
            envs = "" if e is None else " ".join("%s=%s" % (k, shlex.quote(e[k])) for k in (
                "FLOP", "FLOP_BET", "FLOP_RAISE", "LATER_BET", "LATER_RAISE", "COMPRESS", "TARGETS", "MAX_ITERS",
                "CHECK_EVERY", "FINE_RATIO", "RAYON_NUM_THREADS")) + " "
            print("run %d %s %s %-8s %s%s" % (run, spot, flop, name, envs, " ".join(shlex.quote(a) for a in cmd)))
        return 0

    errs = preflight(c)
    if errs:
        for e in errs:
            log("ERROR: " + e)
        return 1
    if not resume:
        g = meta["git"]
        if g.get("dirty"):
            log("WARNING: the gpusolver checkout has uncommitted changes (recorded in meta.json)")
        sb = meta["solve_bin"]
        if sb.get("exists") and g.get("commit_time") and os.stat(c["solve_bin"]).st_mtime < int(g["commit_time"]):
            log("WARNING: SOLVE_BIN is older than the checked-out commit; rebuild it?")

    os.makedirs(os.path.join(out, "logs"), exist_ok=True)
    with open(os.path.join(out, "meta.json"), "w") as f:
        json.dump(meta, f, indent=2)
    cols = raw_columns(c["targets"])
    raw_path = os.path.join(out, "raw.csv")
    with open(raw_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        w.writerows(keep)

    warmed = set()
    n_fail = 0
    t_start = time.time()
    for k, (run, spot, flop, name) in enumerate(todo, 1):
        d = pc.CONTENDERS[name]
        cfg_key = (spot, flop, name)
        tag = "%s_%s_%s" % (spot, flop, name)
        if cfg_key not in warmed:
            warmed.add(cfg_key)
            for wi in range(1, c["warmup"] + 1):
                log("warm-up %d/%d %s %s %s (%d iterations, discarded)" % (wi, c["warmup"], spot, flop, name,
                                                                         c["warmup_iters"]))
                cmd, e = command(c, spot, flop, name, True)
                st, code, _, _, _ = execute(cmd, e, os.path.join(out, "logs", "%s_warmup%d" % (tag, wi)),
                                            c["run_timeout"])
                if st != "ok":
                    log("WARNING: warm-up %s exited with %s (code %s); see logs/%s_warmup%d.err" % (
                        tag, st, code, tag, wi))
        load1, waited, load_to = wait_for_load(c["load_max"], c["load_timeout"], c["cooldown"])
        power, _ = power_source()
        therm = thermal_state()
        if power == "battery" and not c["allow_battery"]:
            log("ERROR: switched to battery power; stopping (rerun with --resume %s)" % out)
            return 1
        log("[%d/%d] run %d/%d %s %s %s (load %.2f, %s, therm %s)" % (
            k, len(todo), run, c["runs"], spot, flop, name, load1, power, therm))
        cmd, e = command(c, spot, flop, name, False)
        base = os.path.join(out, "logs", "%s_run%d" % (tag, run))
        status, code, wall, so, se = execute(cmd, e, base, c["run_timeout"])
        res = pc.parse_result_line(so) if status == "ok" else None
        if status == "ok" and res is None:
            status = "noresult"
        elif status == "ok":
            err = check_result(c, res, name, flop)
            if err:
                status = "badresult"
                log("ERROR: %s: %s" % (tag, err))
        res = res or {}
        rss, foot = pc.parse_time_l(se)
        row = {"spot": spot, "flop": flop, "contender": name, "kind": d["kind"], "backend": d.get("backend", "pfs"),
               "compress": d.get("compress", 0), "iso": res.get("iso", "1" if d["kind"] == "pfs" else int(c["iso"])),
               "run": run, "status": status + ("+loadtimeout" if (load_to and status == "ok") else ""),
               "exit_code": code, "wall_s": "%.3f" % wall, "load1": "%.2f" % load1, "load_wait_s": "%.1f" % waited,
               "power": power, "therm": therm, "max_rss_bytes": rss, "peak_footprint_bytes": foot,
               "log": os.path.relpath(base, out)}
        for col in cols:
            if col not in row and col != "mem_bytes":
                row[col] = res.get(col, "")
        row["mem_bytes"] = res.get("mem_bytes", res.get("mem_est_bytes", ""))
        with open(raw_path, "a", newline="") as f:
            csv.DictWriter(f, fieldnames=cols).writerow(row)
        if not status.startswith("ok"):
            n_fail += 1
            tail = (se.strip().splitlines() or [""])[-1]
            log("FAILED %s run %d: %s (exit %s) %s; logs in %s.{out,err}" % (tag, run, status, code, tail, base))
            continue
        hits = " ".join("%s%%:%s" % (t, ("%.2fs@%s" % (float(res["t_" + t]), res["it_" + t]))
                                    if float(res["t_" + t]) >= 0 else "n/r") for t in c["targets"])
        log("  %s iters, %s ms/iter, final %s%% pot, %s | wall %.1f s, elapsed %.0f s" % (
            res["iters"], res["ms_per_iter"], res["final_pct"], hits, wall, time.time() - t_start))

    try:
        n_bad = poc_report.generate(out)
    except Exception as e:  # report problems must not hide the raw data
        log("ERROR: report generation failed: %r (raw data in %s)" % (e, raw_path))
        return 3
    sys.stdout.write(pc.read_text(os.path.join(out, "report.md")))
    log("report: %s" % os.path.join(out, "report.md"))
    if n_fail:
        log("%d run(s) failed" % n_fail)
        return 3
    if n_bad:
        log("%d correctness check(s) FAILED (see the report)" % n_bad)
        return 4
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
