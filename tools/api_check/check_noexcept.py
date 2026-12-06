#!/usr/bin/env python3
"""Checks that every function and method declared in the gs::api headers is noexcept (gui.md §3.3 rule 1).

Usage: check_noexcept.py <include/gpusolver/api>
A C++ exception reaching Swift aborts the process, so the facade must not let one escape. Exempt:
constructors and destructors (private / implicit), `= default` / `= delete`, and lines marked
`// noexcept-exempt`. Exit 1 with a list of offending declarations.
"""
import pathlib
import re
import sys


def declarations(text):
    # Strip comments and preprocessor lines, then split on ';' and '{' at depth 0 of parentheses.
    text = re.sub(r"//[^\n]*", "", text)
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))
    out, cur, depth = [], [], 0
    for ch in text:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if depth == 0 and ch in ";{}":
            s = " ".join("".join(cur).split())
            if s:
                out.append(s)
            cur = []
        else:
            cur.append(ch)
    return out


def main():
    root = pathlib.Path(sys.argv[1])
    bad = []
    for hdr in sorted(root.glob("*.hpp")):
        for d in declarations(hdr.read_text()):
            if "(" not in d or d.startswith(("using ", "struct ", "class ", "enum ", "namespace ", "template")):
                continue
            if "SWIFT_SHARED_REFERENCE" in d or d.startswith(("public:", "private:")):
                d = d.split(":", 1)[-1].strip() if d.startswith(("public:", "private:")) else d
                if "(" not in d or "SWIFT_SHARED_REFERENCE" in d:
                    continue
            if d.startswith("friend class"):
                continue
            name = d.split("(")[0].split()[-1] if d.split("(")[0].split() else ""
            if name.startswith("~") or re.fullmatch(r"(Job|Solution|Store)", name):
                continue  # destructors / private constructors
            if "= default" in d or "= delete" in d:
                continue
            if re.search(r"\)\s*(const\s*)?noexcept\b", d):
                continue
            bad.append(f"{hdr.name}: {d}")
    if bad:
        print("declarations without noexcept:")
        print("\n".join("  " + b for b in bad))
        return 1
    print(f"ok: every gs::api function in {root} is noexcept")
    return 0


if __name__ == "__main__":
    sys.exit(main())
