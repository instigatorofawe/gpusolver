#!/usr/bin/env python3
"""Apply profiling instrumentation to a postflop-solver checkout (commit 9d1509f).

Usage: instrument.py <path-to-postflop-solver-checkout>

Edits (attribution only; measured timing impact ~0.3%):
  * #[inline(never)] on slice ops, regret matching, apply_swap, encode_* so samples attribute to phases.
  * Terminal evaluation split into distinct prof_eval_fold / prof_eval_showdown wrappers (black_box keeps
    LLVM's function merging from folding them into one symbol).
  * Optional counters (enable with env PROF_COUNT=1) of terminal evaluations, exposed as prof_counters().
"""
import re, sys, pathlib

root = pathlib.Path(sys.argv[1])

def edit(rel, pat, rep, expect_min=1):
    p = root / rel
    s = p.read_text()
    s2, n = re.subn(pat, rep, s)
    if n < expect_min:
        sys.exit(f"{rel}: pattern not found: {pat[:60]}")
    p.write_text(s2)
    print(f"{rel}: {n} edit(s)")

edit('src/sliceop.rs', r'#\[inline\]\n(pub\(crate\) fn (?!row)[a-z_0-9]+)', r'#[inline(never)]\n\1')
edit('src/solver.rs', r'#\[inline\]\n(fn regret_matching)', r'#[inline(never)]\n\1')
edit('src/utility.rs', r'#\[inline\]\n(pub\(crate\) fn (apply_swap|encode_signed_slice|encode_unsigned_slice))',
     r'#[inline(never)]\n\1')
edit('src/game/mod.rs', r'(?m)^mod evaluation;', 'pub(crate) mod evaluation;')
edit('src/game/evaluation.rs', r'use std::mem::MaybeUninit;\n', '''use std::mem::MaybeUninit;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
pub static PROF_SD: AtomicU64 = AtomicU64::new(0);
pub static PROF_FO: AtomicU64 = AtomicU64::new(0);
pub static PROF_SDH: AtomicU64 = AtomicU64::new(0);
pub static PROF_FOH: AtomicU64 = AtomicU64::new(0);
pub static PROF_ON: once_cell::sync::Lazy<bool> =
    once_cell::sync::Lazy::new(|| std::env::var("PROF_COUNT").is_ok());
''')
edit('src/game/evaluation.rs', r'impl PostFlopGame \{\n    pub\(super\) fn evaluate_internal\(', '''impl PostFlopGame {
    #[inline(never)]
    pub(super) fn prof_eval_fold(&self, result: &mut [MaybeUninit<f32>], node: &PostFlopNode, player: usize, cfreach: &[f32]) {
        std::hint::black_box(0x51u32);
        if *PROF_ON { PROF_FO.fetch_add(1, Relaxed); PROF_FOH.fetch_add(result.len() as u64, Relaxed); }
        self.evaluate_internal(result, node, player, cfreach)
    }
    #[inline(never)]
    pub(super) fn prof_eval_showdown(&self, result: &mut [MaybeUninit<f32>], node: &PostFlopNode, player: usize, cfreach: &[f32]) {
        std::hint::black_box(0x5Du32);
        if *PROF_ON { PROF_SD.fetch_add(1, Relaxed); PROF_SDH.fetch_add(result.len() as u64, Relaxed); }
        self.evaluate_internal(result, node, player, cfreach)
    }
    #[inline(always)]
    pub(super) fn evaluate_internal(''')
edit('src/game/base.rs', r'self\.evaluate_internal\(result, node, player, cfreach\);', '''if node.player & PLAYER_FOLD_FLAG == PLAYER_FOLD_FLAG {
                self.prof_eval_fold(result, node, player, cfreach);
            } else {
                self.prof_eval_showdown(result, node, player, cfreach);
            }''')
p = root / 'src/lib.rs'
p.write_text(p.read_text() + '''
/// Profiling counters: (showdown evals, fold evals, showdown hand-sum, fold hand-sum).
pub fn prof_counters() -> (u64, u64, u64, u64) {
    use crate::game::evaluation::*;
    use std::sync::atomic::Ordering::Relaxed;
    (PROF_SD.load(Relaxed), PROF_FO.load(Relaxed), PROF_SDH.load(Relaxed), PROF_FOH.load(Relaxed))
}
''')
print("src/lib.rs: prof_counters added")
