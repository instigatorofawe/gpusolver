# pushfold_ref: exact push/fold references (MC5)

Design and results: `docs/design/mc5.md`. Library: `gs_pushfold` (`include/gpusolver/pushfold/`).

| File | What |
|---|---|
| `main.cpp` | the `pushfold_ref` tool (below) |
| `make_refs.sh` | regenerates `tests/data/pushfold_ref/*.pfref` (and, with options, the portfolio files and the M1a charts) |
| `check_pfref.py` | checks `.pfref` files without the C++ reader (format, invariants, the V1 table, portfolio vs ours) |
| `portfolio_run.sh` | runs the portfolio's push/fold CFR+ solvers in a scratch clone pinned at e5e558b, one JSON per configuration |
| `portfolio/*.rs` | the two drivers `portfolio_run.sh` copies into the clone's `examples/` (public API calls only) |

## Commands

```
pushfold_ref solve   --seats 2|3 (--stack S | --stacks a,b[,c] | --stacks BTN=8,SB=5,BB=3) [--ante A] [--sb 0.5]
                     [--bb-chips C] [--model true_game|independent_classes] [tables] [solver] [--out F.pfref]
pushfold_ref chart   --seats 2|3 --depths FROM:TO[:STEP] [--ante A] [--model M] [tables] [solver]
                     --out-dir D [--name N] [--pfref-dir P]
pushfold_ref check   F.pfref ... [tables] [--max-nash-conv X] [--resolve [solver] [--value-tol 1e-6] [--range-tol 0.05]]
pushfold_ref sampled F.pfref [--pad K] [--select N] [--evaluate N] [--seed S] [--threads T] [--z 4]
                     [--chi-tol 0.1] [--ucb-alpha 0.05] [--expect-mismatch]
pushfold_ref import-portfolio J.json [tables] [--out F.pfref]
pushfold_ref compare A.pfref B.pfref [--gap-tol X]
```

* **Stacks** are big blinds *excluding* the ante (a seat with stack S and ante a starts with S + a; the
  portfolio's and the usual chart convention), in gs.spot/2 seat order (heads-up BB, SB; 3-handed SB, BB, BTN)
  or by position name. Blinds 0.5/1; 100 chips per bb, or 1,000 when the ante needs it (0.125 bb).
* **Tables:** `--tables DIR` (files checked against the manifest sha256), `--portfolio-tables G` (the
  portfolio's generated Rust tables, `<clone>/pushfold/shared/src/generated`; three seats only with
  `independent_classes`, the portfolio has no E2 table), otherwise the gs_equity cache (`$GPUSOLVER_EQUITY_DIR`
  or the per-user cache, mc2t.md §5) without generating (`--generate` allows it; `--skip-missing` turns a missing
  table into exit 77, the CTest skip code).
* **Solver:** `--algo dcfr|cfr+` (DCFR(1.5, 0, 2) default; `--alpha --beta --gamma`), `--iterations N`,
  `--target X` (stop at the first check at or below X bb NashConv), `--check-every N`, `--threads T`.
* `check` re-evaluates the stored profile exactly: NashConv as stored (to rounding) and at most
  `--max-nash-conv`, values as stored within 1e-7 bb and summing to zero, rows summing to 1, range % as stored;
  `--resolve` solves again and compares.
* `sampled` runs the sampled N-seat evaluator on the stored profile, with `--pad K` extra seats in the earliest
  positions that always fold (the reduction test: with no antes the folders' cards are uniform dead cards, so the
  original seats' values and gains are those of the stored exact true-game reference). It prints per seat the
  value, the gain's lower estimate, the plug-in and a joint (1 - ucb-alpha) upper confidence bound. For
  true-game files of our solver it checks values within z standard errors, the lower gain estimate at most z
  standard errors above the exact gain, the exact gain under the upper bound, and every action value per
  (decision, class) against the file's `ev` rows: z = (sampled - exact) / SE per cell, mean z^2 at most
  1 + chi-tol (cells without variance must match to the file's rounding); exit 1 otherwise.
  `--expect-mismatch` takes any file with `ev` rows as the reference and exits 0 only if the action values
  reject it (the negative control: an independent-classes file is not the true game).
* `--only-if-env VAR` makes any command exit 77 unless VAR is set (opt-in CTests).

## .pfref

Text, `gs.pfref/1` (format in `include/gpusolver/pushfold/pfref.hpp`): the game (seats, blinds and antes in
chips, positions, stacks in chips before blinds and antes), the terminal model, the tables by sha256, the solver
and its iteration count, the source (`gpusolver` or `portfolio@<commit>`), the unit (bb per hand), NashConv,
per-seat gains and values, then per decision its path, actor, actions, range % and 169 probabilities and 169
action values (bb per dealt hand of the class) per action.

## Regenerating

```
cmake --build build --target pushfold_ref
GPUSOLVER_EQUITY_DIR=<dir with the four verified tables> \
  tools/pushfold_ref/make_refs.sh build/pushfold_ref --threads 8 \
    [--portfolio <scratch clone of the portfolio at e5e558b>] [--charts docs/charts/pushfold]
```

The portfolio is only ever built and run in a scratch clone (`git clone <portfolio> <scratch>; git -C <scratch>
checkout e5e558b`); nothing of it is copied into gpusolver, only its class-level outputs (strategies) are
compared.
