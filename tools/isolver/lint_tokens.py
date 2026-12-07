#!/usr/bin/env python3
"""iSolver Slint design-token linter (CTest: isolver_token_lint).

Checks apps/isolver/ui/**/*.slint against the UX-2a token rules
(docs/design/ux_tokens.md §2.6):

  color         Raw colour literals (#rgb[a], #rrggbb[aa], rgb/rgba/hsv(),
                Colors.<name> except transparent). Hard error for any file
                without a legacy baseline entry; legacy entries may only
                decrease (and reach 0 in step 2b).
  font          Raw font-size (px/pt/rem), numeric font-weight, or string
                font-family literals. Hard error for any file without a
                legacy baseline entry; legacy entries may only decrease.
  layout_px     Raw non-zero px/pt/rem literals in layout/style properties
                (spacing, padding, radius, border/stroke widths, geometry).
                Enforced as a per-file ratchet against
                tools/isolver/token_lint_baseline.json (counts may only go
                down; new files default to 0).
  color_scheme  Direct `Palette.color-scheme =` outside ui/tokens/theme.slint.

Only Layer 1 (apps/isolver/ui/tokens/primitives.slint) may hold raw colour,
font, or px literals; Layer 2 (ui/tokens/theme.slint) may write
Palette.color-scheme. All other files under ui/tokens/ are linted strictly
with zero baseline allowance.

Escape hatch: add `// token-lint: allow(<reason>)` on the line. Hatches are
counted and reported so they stay visible.

Updating the baseline after migrating a file or reducing raw layout px:
  python3 -I tools/isolver/lint_tokens.py --update-baseline
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys
from typing import Dict, List, Tuple

RULES = ("color", "font", "layout_px", "color_scheme")

PRIMITIVES_REL = "apps/isolver/ui/tokens/primitives.slint"
THEME_REL = "apps/isolver/ui/tokens/theme.slint"
DEFAULT_BASELINE_REL = "tools/isolver/token_lint_baseline.json"

RE_ALLOW = re.compile(r"//\s*token-lint:\s*allow\(([^)]+)\)")
RE_STRING = re.compile(r'"(?:\\.|[^"\\])*"')

# T1: raw colours (outside strings/comments)
RE_HEX_COLOR = re.compile(
    r"(?<![A-Za-z0-9_])#(?:[0-9A-Fa-f]{8}|[0-9A-Fa-f]{6}|[0-9A-Fa-f]{4}|[0-9A-Fa-f]{3})(?![0-9A-Za-z_])"
)
RE_COLOR_FUNC = re.compile(r"\b(?:rgba?|hsv)\s*\(")
RE_NAMED_COLOR = re.compile(r"\bColors\.(?!transparent\b)[A-Za-z_][A-Za-z0-9_-]*")

# T2-font / T3: raw font-size lengths, numeric font-weight, string font-family
RE_FONT_SIZE_STMT = re.compile(r"\bfont-size\s*:([^;{}]+)")
RE_LENGTH_LITERAL = re.compile(r"(?<![A-Za-z0-9_.])([0-9]+(?:\.[0-9]+)?)(px|pt|rem)\b")
RE_FONT_WEIGHT_NUM = re.compile(r"\bfont-weight\s*:\s*[0-9]+\b")
RE_FONT_FAMILY_STR = re.compile(r'\bfont-family\s*:\s*"(?:\\.|[^"\\])*"')

# T5: Palette.color-scheme assignment
RE_COLOR_SCHEME = re.compile(r"\bPalette\.color-scheme\s*=")


def strip_block_comments_preserve_lines(src: str) -> str:
    """Replace /* ... */ with spaces while preserving every newline."""
    out: List[str] = []
    i = 0
    n = len(src)
    in_str = False
    while i < n:
        ch = src[i]
        if in_str:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(src[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == "/" and i + 1 < n and src[i + 1] == "/":
            # Line comment: copy through end of line untouched (handled per line)
            j = src.find("\n", i)
            if j == -1:
                out.append(src[i:])
                break
            out.append(src[i:j])
            i = j
            continue
        if ch == "/" and i + 1 < n and src[i + 1] == "*":
            j = src.find("*/", i + 2)
            end = n if j == -1 else j + 2
            for c in src[i:end]:
                out.append("\n" if c == "\n" else " ")
            i = end
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def strip_line_comment(line: str) -> str:
    """Strip // comment from a single line, respecting string literals."""
    in_str = False
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            i += 1
            continue
        if ch == "/" and i + 1 < n and line[i + 1] == "/":
            return line[:i]
        i += 1
    return line


def mask_strings(code: str) -> str:
    """Replace string literal contents with spaces so text/urls don't trigger hex/px rules."""
    return RE_STRING.sub(lambda m: '"' + (" " * (len(m.group(0)) - 2)) + '"', code)


def is_nonzero_length(match: re.Match[str]) -> bool:
    return float(match.group(1)) != 0.0


def lint_source(rel_path: str, src: str) -> Tuple[Dict[str, int], List[Tuple[int, str, str]], int]:
    """Lint one .slint source string.

    Returns (counts_by_rule, findings[(lineno, rule, snippet)], escape_hatch_count).
    """
    counts: Dict[str, int] = {r: 0 for r in RULES}
    findings: List[Tuple[int, str, str]] = []
    hatches = 0

    if rel_path == PRIMITIVES_REL:
        return counts, findings, hatches

    cleaned = strip_block_comments_preserve_lines(src)
    for lineno, raw_line in enumerate(cleaned.splitlines(), start=1):
        if RE_ALLOW.search(raw_line):
            hatches += 1
            continue

        code = strip_line_comment(raw_line)
        if not code.strip():
            continue

        # Check font-family string literals before masking strings.
        for m in RE_FONT_FAMILY_STR.finditer(code):
            counts["font"] += 1
            findings.append((lineno, "font", m.group(0)))

        masked = mask_strings(code)

        # T1: colours
        for pat in (RE_HEX_COLOR, RE_COLOR_FUNC, RE_NAMED_COLOR):
            for m in pat.finditer(masked):
                counts["color"] += 1
                findings.append((lineno, "color", m.group(0)))

        # T2-font: non-zero px/pt/rem inside font-size expressions (track spans so layout_px doesn't double-count)
        font_len_spans: List[Tuple[int, int]] = []
        for fs in RE_FONT_SIZE_STMT.finditer(masked):
            expr_start = fs.start(1)
            for lm in RE_LENGTH_LITERAL.finditer(fs.group(1)):
                if is_nonzero_length(lm):
                    counts["font"] += 1
                    findings.append((lineno, "font", f"font-size: {lm.group(0)}"))
                    font_len_spans.append((expr_start + lm.start(), expr_start + lm.end()))

        # T3: numeric font-weight
        for m in RE_FONT_WEIGHT_NUM.finditer(masked):
            counts["font"] += 1
            findings.append((lineno, "font", m.group(0)))

        # T4 / T2-style: any remaining non-zero px/pt/rem literal
        for lm in RE_LENGTH_LITERAL.finditer(masked):
            if not is_nonzero_length(lm):
                continue
            s, e = lm.start(), lm.end()
            if any(fs <= s and e <= fe for fs, fe in font_len_spans):
                continue
            counts["layout_px"] += 1
            findings.append((lineno, "layout_px", lm.group(0)))

        # T5: Palette.color-scheme outside tokens/theme.slint
        if rel_path != THEME_REL:
            for m in RE_COLOR_SCHEME.finditer(masked):
                counts["color_scheme"] += 1
                findings.append((lineno, "color_scheme", m.group(0)))

    return counts, findings, hatches


def collect_slint_files(root: pathlib.Path) -> List[pathlib.Path]:
    ui_dir = root / "apps" / "isolver" / "ui"
    if not ui_dir.is_dir():
        raise FileNotFoundError(f"UI directory not found: {ui_dir}")
    return sorted(p for p in ui_dir.rglob("*.slint") if p.is_file())


def scan_tree(root: pathlib.Path) -> Tuple[Dict[str, Dict[str, int]], Dict[str, List[Tuple[int, str, str]]], int]:
    all_counts: Dict[str, Dict[str, int]] = {}
    all_findings: Dict[str, List[Tuple[int, str, str]]] = {}
    total_hatches = 0
    for path in collect_slint_files(root):
        rel = path.relative_to(root).as_posix()
        src = path.read_text(encoding="utf-8")
        counts, findings, hatches = lint_source(rel, src)
        all_counts[rel] = counts
        all_findings[rel] = findings
        total_hatches += hatches
    return all_counts, all_findings, total_hatches


def build_baseline_dict(all_counts: Dict[str, Dict[str, int]]) -> Dict[str, Dict[str, int]]:
    out: Dict[str, Dict[str, int]] = {}
    for rel in sorted(all_counts):
        nonzero = {r: all_counts[rel][r] for r in RULES if all_counts[rel][r] > 0}
        if nonzero:
            out[rel] = nonzero
    return out


def check_against_baseline(
    all_counts: Dict[str, Dict[str, int]],
    all_findings: Dict[str, List[Tuple[int, str, str]]],
    baseline: Dict[str, Dict[str, int]],
    strict_hard_rules: bool = False,
) -> Tuple[List[str], List[str]]:
    """Compare scanned counts against baseline.

    Returns (errors, reductions).
    """
    errors: List[str] = []
    reductions: List[str] = []

    for rel in sorted(all_counts):
        is_token_file = rel.startswith("apps/isolver/ui/tokens/")
        base_entry = {} if is_token_file else baseline.get(rel, {})
        for rule in RULES:
            actual = all_counts[rel][rule]
            if strict_hard_rules and rule in ("color", "font", "color_scheme"):
                allowed = 0
            else:
                allowed = int(base_entry.get(rule, 0))
            if actual > allowed:
                samples = [f"L{ln}:{snip}" for ln, r, snip in all_findings[rel] if r == rule][:5]
                more = f" (+{actual - len(samples)} more)" if actual > len(samples) else ""
                errors.append(
                    f"{rel}: rule '{rule}' has {actual} violation(s) (baseline allows {allowed}): "
                    + ", ".join(samples)
                    + more
                )
            elif actual < allowed:
                reductions.append(f"{rel}: rule '{rule}' dropped from {allowed} to {actual}")

    for rel in sorted(baseline):
        if rel not in all_counts:
            reductions.append(f"{rel}: removed from tree (stale baseline entry)")

    return errors, reductions


def run_self_tests() -> None:
    """Self-test every lint rule (positive + negative) and ratchet semantics."""
    # T1 colours: hex, rgb(), Colors.red rejected; transparent & tokens allowed.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Rectangle { background: #1e1e1e; border-color: rgb(1,2,3); color: Colors.red; }")
    assert c["color"] == 3, f"expected 3 color hits, got {c}"
    c, _, _ = lint_source("apps/isolver/ui/x.slint", 'Rectangle { background: Surface.base; border-color: transparent; text: "#123456"; }')
    assert c["color"] == 0, f"expected 0 color hits, got {c}"

    # T2/T3 font: font-size px, numeric font-weight, string font-family rejected; tokens allowed.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", 'Text { font-size: 14px; font-weight: 700; font-family: "Arial"; }')
    assert c["font"] == 3 and c["layout_px"] == 0, f"expected 3 font hits & 0 layout_px, got {c}"
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Text { font-size: clamp(ch * 0.3, 9px, 18px); }")
    assert c["font"] == 2 and c["layout_px"] == 0, f"expected 2 clamp font hits, got {c}"
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Text { font-size: Type.body; font-weight: Type.semibold; font-family: Type.family-mono; }")
    assert c["font"] == 0, f"expected 0 font hits, got {c}"

    # T4 layout_px: non-zero px rejected; 0px and tokens allowed.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Rectangle { padding: 8px; border-radius: 4px; width: 0px; height: Size.row-h; }")
    assert c["layout_px"] == 2, f"expected 2 layout_px hits, got {c}"

    # T5 color_scheme: rejected outside theme.slint, allowed in theme.slint.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "init => { Palette.color-scheme = ColorScheme.dark; }")
    assert c["color_scheme"] == 1, f"expected 1 color_scheme hit, got {c}"
    c, _, _ = lint_source(THEME_REL, "changed id => { Palette.color-scheme = root.color-scheme; }")
    assert c["color_scheme"] == 0, f"expected 0 color_scheme hits in theme.slint, got {c}"

    # Layer 1 primitives.slint exempt from literals.
    c, _, _ = lint_source(PRIMITIVES_REL, 'export global Prim { out property <color> n0: #ffffff; out property <length> s: 12px; }')
    assert sum(c.values()) == 0, f"expected primitives exempt, got {c}"

    # Escape hatch exempts line and increments hatch count.
    c, _, h = lint_source("apps/isolver/ui/x.slint", "Rectangle { width: 120px; // token-lint: allow(fixed-preview)\n}")
    assert c["layout_px"] == 0 and h == 1, f"expected hatch to exempt line, got {c}, hatches={h}"

    # Comments don't trigger false positives.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "/* #ffffff 12px font-weight: 700 */\n// #000000 8px\nRectangle {}")
    assert sum(c.values()) == 0, f"expected comments ignored, got {c}"

    # Ratchet: higher count fails, equal passes, lower passes with reduction note, new file fails.
    counts = {"apps/isolver/ui/a.slint": {"color": 0, "font": 0, "layout_px": 5, "color_scheme": 0}}
    finds = {"apps/isolver/ui/a.slint": [(1, "layout_px", "8px")] * 5}
    errs, reds = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 5}})
    assert not errs and not reds
    errs, reds = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 4}})
    assert len(errs) == 1
    errs, reds = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 6}})
    assert not errs and len(reds) == 1
    errs, _ = check_against_baseline(counts, finds, {})
    assert len(errs) == 1


def main(argv: List[str]) -> int:
    ap = argparse.ArgumentParser(description="Lint iSolver Slint files for raw design-token literals.")
    ap.add_argument("--root", type=pathlib.Path, default=pathlib.Path(__file__).resolve().parents[2],
                    help="Repository root directory")
    ap.add_argument("--baseline", type=pathlib.Path, default=None,
                    help=f"Baseline JSON path (default: <root>/{DEFAULT_BASELINE_REL})")
    ap.add_argument("--update-baseline", action="store_true",
                    help="Rewrite the baseline file from the current tree and exit 0")
    ap.add_argument("--strict", action="store_true",
                    help="Reject all color, font, and color_scheme violations regardless of baseline")
    ap.add_argument("--run-self-tests", action="store_true",
                    help="Run built-in linter self-tests before checking the repository")
    ap.add_argument("--print-summary", action="store_true",
                    help="Print per-file counts table")
    args = ap.parse_args(argv)

    if args.run_self_tests:
        run_self_tests()

    root = args.root.resolve()
    baseline_path = (args.baseline or (root / DEFAULT_BASELINE_REL)).resolve()

    all_counts, all_findings, total_hatches = scan_tree(root)

    if args.update_baseline:
        data = {
            "_comment": "Per-file ratchet baseline for isolver_token_lint. Counts may only decrease; run `python3 -I tools/isolver/lint_tokens.py --update-baseline` after migrating or reducing raw literals.",
            "files": build_baseline_dict(all_counts),
        }
        baseline_path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print(f"Updated {baseline_path} ({len(data['files'])} files with nonzero counts; {total_hatches} escape hatches)")
        return 0

    if not baseline_path.is_file():
        print(f"ERROR: baseline file missing: {baseline_path}", file=sys.stderr)
        print("Run: python3 -I tools/isolver/lint_tokens.py --update-baseline", file=sys.stderr)
        return 1

    raw = json.loads(baseline_path.read_text(encoding="utf-8"))
    baseline: Dict[str, Dict[str, int]] = raw.get("files", {})

    errors, reductions = check_against_baseline(all_counts, all_findings, baseline, strict_hard_rules=args.strict)

    if args.print_summary:
        totals = {r: 0 for r in RULES}
        print(f"{'File':55s} {'color':>6s} {'font':>6s} {'layout':>7s} {'scheme':>7s}")
        for rel in sorted(all_counts):
            c = all_counts[rel]
            for r in RULES:
                totals[r] += c[r]
            print(f"{rel:55s} {c['color']:6d} {c['font']:6d} {c['layout_px']:7d} {c['color_scheme']:7d}")
        print(f"{'TOTAL':55s} {totals['color']:6d} {totals['font']:6d} {totals['layout_px']:7d} {totals['color_scheme']:7d}")

    if reductions:
        print("Ratchet reductions available (run `python3 -I tools/isolver/lint_tokens.py --update-baseline`):")
        for r in reductions:
            print(f"  - {r}")

    if errors:
        print(f"isolver_token_lint FAILED ({len(errors)} violation group(s)):", file=sys.stderr)
        for e in errors:
            print(f"  ERROR: {e}", file=sys.stderr)
        return 1

    totals = {r: sum(c[r] for c in all_counts.values()) for r in RULES}
    print(
        f"isolver_token_lint OK ({len(all_counts)} .slint files; "
        f"baseline totals: color={totals['color']}, font={totals['font']}, "
        f"layout_px={totals['layout_px']}, color_scheme={totals['color_scheme']}; "
        f"escape hatches={total_hatches})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
