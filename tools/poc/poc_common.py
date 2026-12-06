"""Shared definitions for the PoC benchmark (tools/poc): spots, contenders, RESULT-line parsing.

Python 3 standard library only. See tools/poc/README.md and docs/design/poc_bench.md.
"""
import csv
import json
import math

# SRP ranges: tests/test_data.hpp kSrpOopRange / kSrpIpRange (= tools/pfs_baseline/poc_flop.rs SRP_OOP / SRP_IP;
# test_poc.py checks that all three agree).
SRP_OOP = ("99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,"
           "53s+,43s")
SRP_IP = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s"
POT = 55
STACK = 975
THRESHOLDS = "1.5,0.15,0.1"  # add-all-in, force-all-in, merging (poc_flop.rs hard-codes the same)

# PLAN section 0 spots. Sizes are the same for both players; "" = none. Turn and river share "later" sizes.
SPOTS = {
    "S3": {"desc": "small flop tree: flop 33%, no raise; turn/river 75% + 3x",
           "flop_bet": "33%", "flop_raise": "", "later_bet": "75%", "later_raise": "3x"},
    "S4": {"desc": "large flop tree: flop 33/75% + 3x; turn/river 50/100% + 3x",
           "flop_bet": "33%, 75%", "flop_raise": "3x", "later_bet": "50%, 100%", "later_raise": "3x"},
}
FLOP_DESC = {"QsJh2d": "rainbow, no isomorphism", "QsJh2h": "two-tone, isomorphism"}

# Contenders, in report order. pfs = tools/pfs_baseline/poc_flop (custom-alloc build); ours = bench/solve.
CONTENDERS = {
    "pfs-fp32": {"kind": "pfs", "compress": 0},
    "pfs-c16": {"kind": "pfs", "compress": 1},
    "cpu": {"kind": "ours", "backend": "cpu"},
    "hybrid": {"kind": "ours", "backend": "hybrid"},
    "ref": {"kind": "ours", "backend": "ref"},  # RefSolver, single-threaded: not in the default matrix
}
DEFAULT_CONTENDERS = ["pfs-fp32", "pfs-c16", "cpu", "hybrid"]

# RESULT keys every line must carry (besides t_/it_/gap_ per target token).
REQUIRED_OURS = ["flop", "backend", "threads", "iso", "iters", "solve_s", "ms_per_iter", "final_pct", "br_calls",
                 "br_ms_per_call", "mem_bytes", "build_s", "check_every", "fine_ratio"]
REQUIRED_PFS = ["flop", "compress", "alloc", "threads", "iters", "solve_s", "ms_per_iter", "final_pct", "br_calls",
                "br_ms_per_call", "mem_est_bytes", "build_s", "check_every", "fine_ratio"]
OPTIONAL_EV = ["ev_oop", "ev_ip"]  # root game values (chips, sum = pot); optional for ours


def target_keys(tokens):
    return [p + "_" + t for t in tokens for p in ("t", "it", "gap")]


def parse_targets(text):
    """'1, 0.5,0.3' -> ['1', '0.5', '0.3'] (tokens kept verbatim: they name the RESULT keys)."""
    toks = [t.strip() for t in text.split(",") if t.strip()]
    if not toks:
        raise ValueError("no targets")
    for t in toks:
        v = float(t)
        if not v > 0:
            raise ValueError("target must be > 0: " + t)
    return toks


def parse_result_line(stdout_text):
    """Returns the key=value dict of the LAST non-empty stdout line, or None if it is not a RESULT line."""
    lines = [ln for ln in stdout_text.splitlines() if ln.strip()]
    if not lines or not lines[-1].startswith("RESULT "):
        return None
    out = {}
    for tok in lines[-1].split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_time_l(stderr_text):
    """Peak memory from /usr/bin/time -l (macOS): (max_rss_bytes, peak_footprint_bytes), '' if absent."""
    rss = foot = ""
    for ln in stderr_text.splitlines():
        parts = ln.split()
        if len(parts) >= 2 and parts[0].isdigit():
            if "maximum resident set size" in ln:
                rss = parts[0]
            elif "peak memory footprint" in ln:
                foot = parts[0]
    return rss, foot


def parse_time_cpu(stderr_text):
    """CPU times from /usr/bin/time (macOS: '  16.49 real  180.05 user  1.06 sys'): (real, user, sys) floats,
    or None if absent. The last such line wins (the solver's own stderr comes first)."""
    found = None
    for ln in stderr_text.splitlines():
        p = ln.split()
        if len(p) == 6 and (p[1], p[3], p[5]) == ("real", "user", "sys"):
            try:
                found = (float(p[0]), float(p[2]), float(p[4]))
            except ValueError:
                pass
    return found


def as_bool(v):
    s = str(v).strip().lower()
    if s in ("1", "true", "on", "yes"):
        return True
    if s in ("0", "false", "off", "no"):
        return False
    raise ValueError("not a boolean: %r" % v)


def is_number(v):
    try:
        f = float(v)
    except (TypeError, ValueError):
        return False
    return math.isfinite(f)


def is_int(v):
    try:
        int(str(v))
    except ValueError:
        return False
    return True


def to_float(v):
    try:
        f = float(v)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def read_text(path):
    with open(path) as f:
        return f.read()


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def read_json(path):
    with open(path) as f:
        return json.load(f)
