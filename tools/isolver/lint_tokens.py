#!/usr/bin/env python3
"""iSolver Slint design-token linter (CTest: isolver_token_lint).

Checks apps/isolver/ui/**/*.slint against the UX-2a token rules
(docs/design/ux_tokens.md §2.6):

  color         Raw colour literals (#rgb[a], #rrggbb[aa], rgb/rgba/hsv/
                oklch(), Colors.<name> and bare CSS colour names such as
                `red`, except transparent). Hard error for any file without a
                legacy baseline entry; legacy entries may only decrease (and
                reach 0 in step 2b).
  font          Raw font-size lengths, integer literals in a font-weight
                expression, or string font-family literals (statements may
                span lines). Hard error for any file without a legacy
                baseline entry; legacy entries may only decrease.
  layout_px     Raw non-zero px/phx/rem literals in layout/style properties
                (spacing, padding, radius, border/stroke widths, geometry).
                Enforced as a per-file ratchet against
                tools/isolver/token_lint_baseline.json (counts may only go
                down; new files default to 0).
  color_scheme  Direct `Palette.color-scheme =` outside ui/tokens/theme.slint.

Only Layer 1 (apps/isolver/ui/tokens/primitives.slint) may hold raw colour,
font, or px literals; Layer 2 (ui/tokens/theme.slint) may write
Palette.color-scheme. All other files under ui/tokens/ are linted strictly
with zero baseline allowance.

Escape hatch: add `// token-lint: allow(<reason>)` in the line comment of the
line. Hatches are counted per file in the baseline (key "allow") and ratchet
like the rules, so a new hatch needs an explicit baseline change.

Baseline semantics: the check fails when a count rises above the baseline and
also when it falls below it (stale baseline), so the ratchet stays tight.
After migrating a file or removing literals:
  python3 -I tools/isolver/lint_tokens.py --update-baseline
which only lowers counts; raising one (a deliberate, reviewed exception, e.g.
when merging a branch that predates the lint) needs --allow-increase.
"""

from __future__ import annotations

import argparse
import bisect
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
HATCH = "allow"  # baseline key for escape-hatch counts
RE_STRING = re.compile(r'"(?:\\.|[^"\\])*"')

# T1: raw colours (outside strings/comments)
RE_HEX_COLOR = re.compile(
    r"(?<![A-Za-z0-9_])#(?:[0-9A-Fa-f]{8}|[0-9A-Fa-f]{6}|[0-9A-Fa-f]{4}|[0-9A-Fa-f]{3})(?![0-9A-Za-z_])"
)
RE_COLOR_FUNC = re.compile(r"(?<![A-Za-z0-9_.-])(?:Colors\.)?(?:rgba?|hsv|hsl|oklch)\s*\(")
RE_NAMED_COLOR = re.compile(r"(?<![A-Za-z0-9_.-])Colors\.(?!transparent\b)(?!(?:rgba?|hsv|hsl|oklch)\s*\()[A-Za-z_][A-Za-z0-9_-]*")
# Bare CSS colour names (Slint resolves `background: red;` through the Colors namespace). Only counted in
# expression position (after `:`, `?`, `(`, `,`, `[`, `=`), not as a property or field name.
CSS_COLOR_NAMES = (
    "aliceblue", "antiquewhite", "aqua", "aquamarine", "azure", "beige", "bisque", "black", "blanchedalmond",
    "blue", "blueviolet", "brown", "burlywood", "cadetblue", "chartreuse", "chocolate", "coral",
    "cornflowerblue", "cornsilk", "crimson", "cyan", "darkblue", "darkcyan", "darkgoldenrod", "darkgray",
    "darkgreen", "darkgrey", "darkkhaki", "darkmagenta", "darkolivegreen", "darkorange", "darkorchid",
    "darkred", "darksalmon", "darkseagreen", "darkslateblue", "darkslategray", "darkslategrey", "darkturquoise",
    "darkviolet", "deeppink", "deepskyblue", "dimgray", "dimgrey", "dodgerblue", "firebrick", "floralwhite",
    "forestgreen", "fuchsia", "gainsboro", "ghostwhite", "gold", "goldenrod", "gray", "green", "greenyellow",
    "grey", "honeydew", "hotpink", "indianred", "indigo", "ivory", "khaki", "lavender", "lavenderblush",
    "lawngreen", "lemonchiffon", "lightblue", "lightcoral", "lightcyan", "lightgoldenrodyellow", "lightgray",
    "lightgreen", "lightgrey", "lightpink", "lightsalmon", "lightseagreen", "lightskyblue", "lightslategray",
    "lightslategrey", "lightsteelblue", "lightyellow", "lime", "limegreen", "linen", "magenta", "maroon",
    "mediumaquamarine", "mediumblue", "mediumorchid", "mediumpurple", "mediumseagreen", "mediumslateblue",
    "mediumspringgreen", "mediumturquoise", "mediumvioletred", "midnightblue", "mintcream", "mistyrose",
    "moccasin", "navajowhite", "navy", "oldlace", "olive", "olivedrab", "orange", "orangered", "orchid",
    "palegoldenrod", "palegreen", "paleturquoise", "palevioletred", "papayawhip", "peachpuff", "peru", "pink",
    "plum", "powderblue", "purple", "rebeccapurple", "red", "rosybrown", "royalblue", "saddlebrown", "salmon",
    "sandybrown", "seagreen", "seashell", "sienna", "silver", "skyblue", "slateblue", "slategray", "slategrey",
    "snow", "springgreen", "steelblue", "tan", "teal", "thistle", "tomato", "turquoise", "violet", "wheat",
    "white", "whitesmoke", "yellow", "yellowgreen",
)
RE_BARE_COLOR = re.compile(
    r"([:?(,\[=])\s*(" + "|".join(sorted(CSS_COLOR_NAMES, key=len, reverse=True)) + r")(?![A-Za-z0-9_.(-])"
)

# T2-font / T3: raw font-size lengths, numeric font-weight, string font-family
RE_FONT_SIZE_STMT = re.compile(r"\bfont-size\s*:([^;{}]+)")
RE_LENGTH_LITERAL = re.compile(r"(?<![A-Za-z0-9_.])([0-9]+(?:\.[0-9]+)?)(px|phx|pt|rem)\b")
RE_FONT_WEIGHT_STMT = re.compile(r"\bfont-weight\s*:([^;{}]+)")
RE_INT_LITERAL = re.compile(r"(?<![A-Za-z0-9_.])[0-9]+(?![A-Za-z0-9_.])")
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

    Works on the whole file (comments stripped, strings masked) so statements that span lines are
    checked too. Returns (counts_by_rule, findings[(lineno, rule, snippet)], escape_hatch_count).
    """
    counts: Dict[str, int] = {r: 0 for r in RULES}
    findings: List[Tuple[int, str, str]] = []
    hatches = 0

    if rel_path == PRIMITIVES_REL:
        return counts, findings, hatches

    # Per line: drop // comments; a line whose // comment carries the hatch is blanked (newline kept).
    code_lines: List[str] = []
    for raw_line in strip_block_comments_preserve_lines(src).split("\n"):
        code = strip_line_comment(raw_line)
        if RE_ALLOW.search(raw_line[len(code):]):
            hatches += 1
            code = ""
        code_lines.append(code)
    code = "\n".join(code_lines)
    line_starts = [0] + [i + 1 for i, ch in enumerate(code) if ch == "\n"]

    def lineno(pos: int) -> int:
        return bisect.bisect_right(line_starts, pos)

    def hit(rule: str, pos: int, snippet: str) -> None:
        counts[rule] += 1
        findings.append((lineno(pos), rule, " ".join(snippet.split())))

    # Check font-family string literals before masking strings.
    for m in RE_FONT_FAMILY_STR.finditer(code):
        hit("font", m.start(), m.group(0))

    masked = mask_strings(code)

    # T1: colours
    func_spans: List[Tuple[int, int]] = []
    for m in RE_COLOR_FUNC.finditer(masked):
        func_spans.append((m.start(), m.end()))
        hit("color", m.start(), m.group(0))
    for pat in (RE_HEX_COLOR, RE_NAMED_COLOR):
        for m in pat.finditer(masked):
            hit("color", m.start(), m.group(0))
    for m in RE_BARE_COLOR.finditer(masked):
        hit("color", m.start(2), m.group(2))

    # T2-font: non-zero lengths inside font-size expressions (spans recorded so layout_px doesn't double-count)
    font_len_spans: List[Tuple[int, int]] = []
    for fs in RE_FONT_SIZE_STMT.finditer(masked):
        expr_start = fs.start(1)
        for lm in RE_LENGTH_LITERAL.finditer(fs.group(1)):
            if is_nonzero_length(lm):
                hit("font", expr_start + lm.start(), f"font-size: {lm.group(0)}")
                font_len_spans.append((expr_start + lm.start(), expr_start + lm.end()))

    # T3: integer literals in a font-weight expression (`font-weight: 700`, `sel ? 600 : 400`)
    for fw in RE_FONT_WEIGHT_STMT.finditer(masked):
        for im in RE_INT_LITERAL.finditer(fw.group(1)):
            hit("font", fw.start(1) + im.start(), f"font-weight: {im.group(0)}")

    # T4 / T2-style: any remaining non-zero length literal
    for lm in RE_LENGTH_LITERAL.finditer(masked):
        if not is_nonzero_length(lm):
            continue
        s, e = lm.start(), lm.end()
        if any(fs <= s and e <= fe for fs, fe in font_len_spans):
            continue
        hit("layout_px", s, lm.group(0))

    # T5: Palette.color-scheme outside tokens/theme.slint
    if rel_path != THEME_REL:
        for m in RE_COLOR_SCHEME.finditer(masked):
            hit("color_scheme", m.start(), m.group(0))

    findings.sort()
    return counts, findings, hatches


def collect_slint_files(root: pathlib.Path) -> List[pathlib.Path]:
    ui_dir = root / "apps" / "isolver" / "ui"
    if not ui_dir.is_dir():
        raise FileNotFoundError(f"UI directory not found: {ui_dir}")
    return sorted(p for p in ui_dir.rglob("*.slint") if p.is_file())


def scan_tree(root: pathlib.Path) -> Tuple[Dict[str, Dict[str, int]], Dict[str, List[Tuple[int, str, str]]], int]:
    """Counts per file (the RULES plus HATCH, the number of escape hatches), findings, total hatches."""
    all_counts: Dict[str, Dict[str, int]] = {}
    all_findings: Dict[str, List[Tuple[int, str, str]]] = {}
    total_hatches = 0
    for path in collect_slint_files(root):
        rel = path.relative_to(root).as_posix()
        src = path.read_text(encoding="utf-8")
        counts, findings, hatches = lint_source(rel, src)
        counts[HATCH] = hatches
        all_counts[rel] = counts
        all_findings[rel] = findings
        total_hatches += hatches
    return all_counts, all_findings, total_hatches


RATCHETED = RULES + (HATCH,)


def build_baseline_dict(all_counts: Dict[str, Dict[str, int]]) -> Dict[str, Dict[str, int]]:
    out: Dict[str, Dict[str, int]] = {}
    for rel in sorted(all_counts):
        nonzero = {r: all_counts[rel].get(r, 0) for r in RATCHETED if all_counts[rel].get(r, 0) > 0}
        if nonzero:
            out[rel] = nonzero
    return out


def allowed_count(rel: str, rule: str, baseline: Dict[str, Dict[str, int]], strict_hard_rules: bool) -> int:
    # Token files get no allowance for the rules (only hatches can be baselined there); --strict gives
    # none for the hard rules anywhere.
    if rule != HATCH and (rel.startswith("apps/isolver/ui/tokens/") or
                          (strict_hard_rules and rule in ("color", "font", "color_scheme"))):
        return 0
    return int(baseline.get(rel, {}).get(rule, 0))


def check_against_baseline(
    all_counts: Dict[str, Dict[str, int]],
    all_findings: Dict[str, List[Tuple[int, str, str]]],
    baseline: Dict[str, Dict[str, int]],
    strict_hard_rules: bool = False,
) -> Tuple[List[str], List[str]]:
    """Compare scanned counts against the baseline.

    Returns (errors, stale). A count above the baseline is an error; a count below it (or a baseline
    entry for a file that no longer exists) is "stale" and also fails the check, so the baseline is
    always tight and a removed literal cannot silently come back.
    """
    errors: List[str] = []
    stale: List[str] = []

    for rel in sorted(all_counts):
        for rule in RATCHETED:
            actual = all_counts[rel].get(rule, 0)
            allowed = allowed_count(rel, rule, baseline, strict_hard_rules)
            if actual > allowed:
                what = "escape hatch(es)" if rule == HATCH else "violation(s)"
                samples = [f"L{ln}:{snip}" for ln, r, snip in all_findings.get(rel, []) if r == rule][:5]
                more = f" (+{actual - len(samples)} more)" if samples and actual > len(samples) else ""
                errors.append(f"{rel}: rule '{rule}' has {actual} {what} (baseline allows {allowed})"
                              + (": " + ", ".join(samples) + more if samples else ""))
            elif actual < int(baseline.get(rel, {}).get(rule, 0)):
                stale.append(f"{rel}: rule '{rule}' dropped from {baseline[rel][rule]} to {actual}")

    for rel in sorted(baseline):
        if rel not in all_counts:
            stale.append(f"{rel}: removed from tree (stale baseline entry)")

    return errors, stale


def baseline_increases(old: Dict[str, Dict[str, int]], new: Dict[str, Dict[str, int]]) -> List[str]:
    """(file, rule) pairs whose count would rise when `old` is replaced by `new`."""
    out: List[str] = []
    for rel in sorted(new):
        for rule, n in sorted(new[rel].items()):
            before = int(old.get(rel, {}).get(rule, 0))
            if n > before:
                out.append(f"{rel}: rule '{rule}' {before} -> {n}")
    return out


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

    # Wider literal forms: phx, oklch(), Colors.rgb() counted once, bare colour names in expressions only.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Rectangle { width: 3phx; background: oklch(0.5, 0.1, 30); }")
    assert c["layout_px"] == 1 and c["color"] == 1, f"expected phx + oklch hits, got {c}"
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Rectangle { background: Colors.rgb(1, 2, 3); }")
    assert c["color"] == 1, f"expected Colors.rgb() counted once, got {c}"
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Rectangle { background: red; border-color: x ? white : Surface.base; }")
    assert c["color"] == 2, f"expected 2 bare colour names, got {c}"
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Rectangle { in property <color> red: Prim.red; x: root.red; }")
    assert c["color"] == 0, f"expected property/field names named like colours to pass, got {c}"

    # Statements spanning lines, and integer literals anywhere in a font-weight expression.
    c, _, _ = lint_source("apps/isolver/ui/x.slint", "Text {\n  font-size:\n    14px;\n  font-weight: sel ? 600 : 400;\n}")
    assert c["font"] == 3 and c["layout_px"] == 0, f"expected multi-line font-size + ternary weights, got {c}"

    # A hatch only counts in the line comment, not inside a string.
    c, _, h = lint_source("apps/isolver/ui/x.slint", 'Text { text: "// token-lint: allow(x)"; color: #ff0000; }')
    assert c["color"] == 1 and h == 0, f"expected hatch text in a string to be ignored, got {c}, hatches={h}"

    # Ratchet: higher count fails, equal passes, lower is stale (fails), new file fails, hatches ratchet.
    counts = {"apps/isolver/ui/a.slint": {"color": 0, "font": 0, "layout_px": 5, "color_scheme": 0, HATCH: 1}}
    finds = {"apps/isolver/ui/a.slint": [(1, "layout_px", "8px")] * 5}
    errs, stale = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 5, HATCH: 1}})
    assert not errs and not stale
    errs, stale = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 4, HATCH: 1}})
    assert len(errs) == 1 and not stale
    errs, stale = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 6, HATCH: 1}})
    assert not errs and len(stale) == 1
    errs, stale = check_against_baseline(counts, finds, {"apps/isolver/ui/a.slint": {"layout_px": 5}})
    assert len(errs) == 1, "a new escape hatch must need a baseline change"
    errs, _ = check_against_baseline(counts, finds, {})
    assert len(errs) == 2
    # Token files: no allowance for rules even with a baseline entry; hatches can be baselined.
    tok = {"apps/isolver/ui/tokens/t.slint": {"color": 1, "font": 0, "layout_px": 0, "color_scheme": 0, HATCH: 2}}
    errs, _ = check_against_baseline(tok, {}, {"apps/isolver/ui/tokens/t.slint": {"color": 1, HATCH: 2}})
    assert len(errs) == 1 and "'color'" in errs[0]
    # --update-baseline may only lower counts unless --allow-increase.
    assert baseline_increases({"a": {"layout_px": 5}}, {"a": {"layout_px": 4}}) == []
    assert len(baseline_increases({"a": {"layout_px": 5}}, {"a": {"layout_px": 6}, "b": {"color": 1}})) == 2


def main(argv: List[str]) -> int:
    ap = argparse.ArgumentParser(description="Lint iSolver Slint files for raw design-token literals.")
    ap.add_argument("--root", type=pathlib.Path, default=pathlib.Path(__file__).resolve().parents[2],
                    help="Repository root directory")
    ap.add_argument("--baseline", type=pathlib.Path, default=None,
                    help=f"Baseline JSON path (default: <root>/{DEFAULT_BASELINE_REL})")
    ap.add_argument("--update-baseline", action="store_true",
                    help="Rewrite the baseline file from the current tree (lowering counts only)")
    ap.add_argument("--allow-increase", action="store_true",
                    help="With --update-baseline: also accept higher counts (a reviewed exception)")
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
        old: Dict[str, Dict[str, int]] = {}
        if baseline_path.is_file():
            old = json.loads(baseline_path.read_text(encoding="utf-8")).get("files", {})
        new = build_baseline_dict(all_counts)
        rises = baseline_increases(old, new)
        if rises and not args.allow_increase:
            print("Refusing to raise the baseline (fix the new literals, or pass --allow-increase for a reviewed "
                  "exception):", file=sys.stderr)
            for r in rises:
                print(f"  - {r}", file=sys.stderr)
            return 1
        data = {
            "_comment": "Per-file ratchet baseline for isolver_token_lint (rules plus 'allow' = escape hatches). "
                        "The check fails when a count rises or falls; run `python3 -I tools/isolver/lint_tokens.py "
                        "--update-baseline` after removing literals (it only lowers counts unless --allow-increase).",
            "files": new,
        }
        baseline_path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print(f"Updated {baseline_path} ({len(new)} files with nonzero counts; {total_hatches} escape hatches"
              + (f"; raised: {len(rises)}" if rises else "") + ")")
        for r in rises:
            print(f"  raised: {r}")
        return 0

    if not baseline_path.is_file():
        print(f"ERROR: baseline file missing: {baseline_path}", file=sys.stderr)
        print("Run: python3 -I tools/isolver/lint_tokens.py --update-baseline", file=sys.stderr)
        return 1

    raw = json.loads(baseline_path.read_text(encoding="utf-8"))
    baseline: Dict[str, Dict[str, int]] = raw.get("files", {})

    errors, stale = check_against_baseline(all_counts, all_findings, baseline, strict_hard_rules=args.strict)

    if args.print_summary:
        totals = {r: 0 for r in RATCHETED}
        print(f"{'File':55s} {'color':>6s} {'font':>6s} {'layout':>7s} {'scheme':>7s} {'allow':>6s}")
        for rel in sorted(all_counts):
            c = all_counts[rel]
            for r in RATCHETED:
                totals[r] += c.get(r, 0)
            print(f"{rel:55s} {c['color']:6d} {c['font']:6d} {c['layout_px']:7d} {c['color_scheme']:7d} {c[HATCH]:6d}")
        print(f"{'TOTAL':55s} {totals['color']:6d} {totals['font']:6d} {totals['layout_px']:7d} "
              f"{totals['color_scheme']:7d} {totals[HATCH]:6d}")

    if errors or stale:
        print(f"isolver_token_lint FAILED ({len(errors)} violation group(s), {len(stale)} stale baseline "
              "entr(y/ies)):", file=sys.stderr)
        for e in errors:
            print(f"  ERROR: {e}", file=sys.stderr)
        for r in stale:
            print(f"  STALE: {r} (run `python3 -I tools/isolver/lint_tokens.py --update-baseline`)", file=sys.stderr)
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
