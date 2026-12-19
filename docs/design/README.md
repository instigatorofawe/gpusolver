# Design notes: index

Each package's note records its design, results and open issues; the plans and scopes hold the roadmap tables
(current roadmap: [PLAN.md](../PLAN.md) §10, "Roadmap"). Package ids: M = PoC milestones, P = platforms,
E / W / U / L / S = GUI and v0.2 (gui.md), MC = MCCFR (preflop_scope.md §8), UA = unified app
(unified_app.md §4), PL = PLO (plo_scope.md §8.2).

## Plans and scopes

- [PLAN.md](../PLAN.md): gpusolver: background, design, and plan
- [multiplatform.md](multiplatform.md): Multi-platform solvers and a CUDA hybrid backend: scope
- [gui.md](gui.md): iSolver: GUI design (PioSolver UX, suite-ready)
- [ui_layout_plan.md](ui_layout_plan.md): iSolver layout plan: PioSolver-familiar screens (L1–L4) and the revised v0.2 UI packages
- [preflop_scope.md](preflop_scope.md): Preflop and full-game MCCFR: scope and design (2 → 6 → 9-10 players)
- [unified_app.md](unified_app.md): One app for preflop, postflop and (later) PLO: scope
- [trainer.md](trainer.md): TR: a trainer (play against the solver: postflop and preflop drills, end-to-end 6-max, multiway; actual and luck-adjusted results): scope
- [plo_scope.md](plo_scope.md): Pot-limit Omaha (PLO): scope and design (abstracted MCCFR first, exact HU subgames as reference)
- [plo_ui.md](plo_ui.md): PLO in iSolver: the UI design for PL7
- [pl7e.md](pl7e.md): PL7e: Key cards, PLO runouts with group focus, and Compare with Blueprint for PLO (design, decisions accepted)

## Contracts and file formats

- [gui_contracts.md](gui_contracts.md): GUI contracts C3′ and C10′ (S0–S3a, 2026-12-06; UX-2a tokens, 2026-12-07); v0.2 contracts (W1; status after wave A, wave B, E10 and E8b / E10b, 2026-12-07)
- [gui_presentation.md](gui_presentation.md): Presentation spec: palette, buckets, numbers, cell anatomy, band order (contract C6)
- [jobcore.md](jobcore.md): JobCore: worker, state machine, queues, watermark, value pass, save hook (contract C8)
- [node_paths.md](node_paths.md): Node paths, Pio ids, runout templates, links and ViewState (contract C4)
- [nodeview.md](nodeview.md): NodeView semantics (contract C5, text part)
- [spot_v2.md](spot_v2.md): gs.spot/2: the spot format for 2 to 10 seats (contract C2, version 2)
- [gsol_format.md](gsol_format.md): gs.sol: the solution file format (contract C9)
- [gsabs_format.md](gsabs_format.md): gs.abs/1: the card-abstraction file
- [mccfr.md](mccfr.md): MCCFR engine contract (nlhe_mccfr, pushfold_exact, nlhe_mccfr_stub)
- [plo.md](plo.md): PLO contracts (package PL0)
- [rake.md](rake.md): Rake (E15)
- [spot_adapter.md](spot_adapter.md): Spot adapter, Pio tree options and Pio configuration text (E4, E4b)

## HU postflop engine: milestones and PoC

- [m1.md](m1.md): M1: combos, ranges, private hands, suit isomorphism
- [m2.md](m2.md): M2: bet-tree config, template action tree, arena layout, memory estimator
- [m3.md](m3.md): M3: reference CPU solver (`cpu_ref`): Discounted CFR, best response, exploitability
- [m4.md](m4.md): M4: multithreaded CPU backend (`cpu`)
- [m6.md](m6.md): M6: `hybrid`, the CPU + GPU backend
- [kernels.md](kernels.md): Terminal kernels: GPU row-to-board indirection and CPU kernel tuning
- [threading.md](threading.md): Threading layer for M4 (multithreaded CPU backend) and M6 (hybrid)
- [gpu_pipeline.md](gpu_pipeline.md): GPU terminal pipeline (GPU side of M6)
- [poc_bench.md](poc_bench.md): PoC benchmark driver (tools/poc)
- [pfs_ref.md](pfs_ref.md): postflop-solver reference data and PoC timing harness
- [pfs_semantics.md](pfs_semantics.md): postflop-solver (pfs) solver semantics: independent specification

## Platforms and GPU (P-phases, engine packages)

- [mp_p2b.md](mp_p2b.md): P2b: SIMD lane width of the CPU kernels (results, 2026-12-06)
- [mp_p3.md](mp_p3.md): P3 results: `HybridSolver<Device>` and the `GpuDevice` concept (2026-12-06)
- [mp_p4a.md](mp_p4a.md): P4a: CUDA kernels, standalone (results, 2026-12-06)
- [mp_p4b.md](mp_p4b.md): P4b: CudaDevice, the CUDA hybrid backend (results, 2026-12-06)
- [mp_p4b_tuning.md](mp_p4b_tuning.md): P4b tuning: the CUDA hybrid on the RTX 5070 (results, 2026-12-06)
- [eng_followups.md](eng_followups.md): Engine follow-ups after P4b (package eng/followups)
- [eng_gpu_br.md](eng_gpu_br.md): GPU best response (results, 2026-12-06)
- [eng_cpu_x86.md](eng_cpu_x86.md): x86 CPU path: why `cpu` is slow on the Linux box (results, 2026-12-06)
- [eng_hybrid_query_copy.md](eng_hybrid_query_copy.md): Hybrid live queries copy only what they read (eng/hybrid-query-copy, 2026-12-07)
- [eng_gpu_resident.md](eng_gpu_resident.md): gpures: a device-resident exact HU postflop engine on CUDA with CUDA Graph replay (prototype)
- [pfs_box.md](pfs_box.md): postflop-solver against cpu and CUDA hybrid on the Linux box (results, 2026-12-06)
- [e14_canon.md](e14_canon.md): E14: Waugh Canonicalizer, Board Textures, 1,755-Flop Weights, and `spot_key` v2
- [fix_rake_expl.md](fix_rake_expl.md): Fix: exploitability with rake (progress, summary/root, saved metrics)

## v0.2 engine

- [v02_w1.md](v02_w1.md): W1: v0.2 contracts (results, 2026-12-06)
- [v02_wave_a.md](v02_wave_a.md): v0.2 engine wave A: integration (results, 2026-12-06)
- [v02_e6.md](v02_e6.md): E6: hand categories (results, 2026-12-06)
- [v02_e7b.md](v02_e7b.md): E7b: Full saves, optional sections, browse-only, the Store (results, 2026-12-06)
- [v02_e9.md](v02_e9.md): E9: runouts, outline, line frequency (results, 2026-12-06)
- [v02_wave_b.md](v02_wave_b.md): v0.2 engine wave B: integration (results, 2026-12-07)
- [v02_e7c.md](v02_e7c.md): E7c: E7b's follow-ups — hybrid continuation, Save As, build errors, queries before the check (results, 2026-12-07)
- [v02_e8.md](v02_e8.md): E8: tree edits, `describe_tree`, and stored-tree `.isol` load (results, 2026-12-06)
- [v02_e2b.md](v02_e2b.md): v0.2 E2b: values v0.2 (`kMatchups`, EQR fields, automatic in-run value refresh) (results, 2026-12-06)
- [v02_e10.md](v02_e10.md): E10: node locking (v0.2) — design and results
- [v02_e10_integration.md](v02_e10_integration.md): v0.2 E10 integration: node locking onto wave B (results, 2026-12-07)
- [v02_e8b_e10b.md](v02_e8b_e10b.md): v0.2 Engine Follow-Ups: E8b (Bet-Size Provenance) and E10b (Unlocked Strategy Writes, Exact Symmetry, Review Minors)

## GUI v0.1 (S-waves)

- [gui_s0.md](gui_s0.md): GUI wave S0: Slint integration, contracts, prototype, feature gate (2026-12-06)
- [gui_s1_core.md](gui_s1_core.md): GUI wave S1, package s1/core: the app core (2026-12-06)
- [gui_s1_shell.md](gui_s1_shell.md): GUI wave S1, package s1/shell: the application shell (2026-12-06)
- [gui_s1_components.md](gui_s1_components.md): GUI S1: components (PokerUI port to Slint, 2026-12-06)
- [gui_s1_integration.md](gui_s1_integration.md): S1 integration: core + components + shell
- [gui_s2_u3.md](gui_s2_u3.md): S2 U3: Tab 1, "Tree building & calculation" (results)
- [gui_s2_u4a.md](gui_s2_u4a.md): S2 U4a: browser frame and navigation (+ E5 remainder)
- [gui_s2_u4b.md](gui_s2_u4b.md): S2 U4b: browser content (views)
- [gui_s2_integration.md](gui_s2_integration.md): S2 integration: U3 + U4a + U4b + engine follow-ups
- [gui_s3a.md](gui_s3a.md): S3a: error paths, About dialog, packaging, and Slint timer bug report
- [gui_s3b.md](gui_s3b.md): S3b: the v0.1 measurements on macOS (I1)
- [slint_timer_bug.md](slint_timer_bug.md): Slint timer bug: upstream report draft (shelved)

## GUI v0.2 (tokens, layouts, U-packages)

- [ux_tokens.md](ux_tokens.md): iSolver design tokens
- [ui_l1.md](ui_l1.md): L1: shell and chrome (results)
- [ui_l3.md](ui_l3.md): L3: Postflop Tree Building and Calculations tab (results)
- [ui_l1_l3_integration.md](ui_l1_l3_integration.md): L1 + L3 integration (ui/integrate-l1-l3)
- [ui_l2.md](ui_l2.md): L2: Browser layout (results)
- [ui_l4.md](ui_l4.md): L4: dialogs and the end of the token migration (results)
- [ui_l2_l4_integration.md](ui_l2_l4_integration.md): L2 + L4 integration (ui/integrate-l2-l4)
- [ui_browser_followup.md](ui_browser_followup.md): Browser follow-up (ui/browser-followup)
- [ui_hide_unbuilt.md](ui_hide_unbuilt.md): UIHIDE: Hide Unbuilt Features (Results)
- [ui_u5.md](ui_u5.md): U5: library, Save Full, favorites (results)
- [ui_u6.md](ui_u6.md): U6: Full Range Editor (results)
- [ui_u7.md](ui_u7.md): U7: the graph and the Range Explorer (results)
- [ui_u8.md](ui_u8.md): U8: layouts (results)
- [ui_u9.md](ui_u9.md): U9: tree editor (results)
- [ui_u10.md](ui_u10.md): U10: runouts (results)
- [ui_u11.md](ui_u11.md): U11: Node Locking, Compare Nodes, Browser Lock Marks, and Stop-on-Gain (results)
- [ui_u15.md](ui_u15.md): U15: browser extras (results)
- [ui_v02_integration.md](ui_v02_integration.md): v0.2 UI Integration (`ui/int-v02`)

## NLHE preflop and MCCFR (MC-packages)

- [mc0.md](mc0.md): MC0 results: MCCFR contracts, gs.spot/2, the stub (2026-12-07)
- [mc0b.md](mc0b.md): MC0b: gs.spot/2 everywhere, gs.spot/1 deleted, HU solutions in gs.sol/2
- [mc1.md](mc1.md): MC1: shared poker core split (results, 2026-12-07)
- [mc2.md](mc2.md): MC2: poker core (results, 2026-12-07)
- [mc2t.md](mc2t.md): MC2t: exact equity tables (results, 2026-12-07)
- [mc3.md](mc3.md): MC3: the rule compiler (results, 2026-12-07)
- [mc4.md](mc4.md): MC4: the MCCFR core (results, 2026-12-07)
- [mc5.md](mc5.md): MC5: exact push/fold references (results, 2026-12-07)
- [mc6.md](mc6.md): MC6: the MCCFR preflop backend (results, 2026-12-07)
- [mc7.md](mc7.md): MC7: the GUI preflop browser (results, 2026-12-07)
- [mc7b.md](mc7b.md): MC7b: saved preflop and blueprint solutions in the GUI
- [mc8.md](mc8.md): MC8: EQR leaves and the three-way cap ablation
- [mc9.md](mc9.md): MC9: postflop card abstraction and gs.abs/1 (results, 2026-12-07)
- [mc10.md](mc10.md): MC10: postflop in the blueprint (results, 2026-12-08)
- [mc11.md](mc11.md): MC11: the heads-up bridge from a blueprint to exact solves
- [mc11b.md](mc11b.md): MC11b: T0, bucket-tied vector CFR in the exact heads-up engine, and the bucket ladder (2026-12-09)
- [mc11c.md](mc11c.md): MC11c: preflop convergence measures and the ES vs full-width harness
- [mc12a.md](mc12a.md): MC12a: local best response against heads-up blueprints
- [mc12b.md](mc12b.md): MC12b: AIVAT head-to-head evaluation and multiway local best response
- [mc14.md](mc14.md): MC14: three-way postflop, abstracted
- [mc15a.md](mc15a.md): MC15a: public chance sampling vs external sampling vs full width on HU postflop (results 2026-12-07, review fixes 2026-12-08)
- [mc15b.md](mc15b.md): MC15b: public chance sampling on the GPU, the GPU A/B and the many-flop question (2026-12-07/08, review fixes 2026-12-08)
- [mc18.md](mc18.md): MC18: preflop node locking (engine and validation)
- [mc19.md](mc19.md): MC19: trustworthy preflop EVs

## Unified app (UA-packages)

- [ua1.md](ua1.md): UA1: the unified browser
- [ua2.md](ua2.md): UA2: solve the flop exactly in the GUI
- [ua3.md](ua3.md): UA3: one way to start any solve
- [ua4.md](ua4.md): UA4: 3-way postflop in the app
- [ua5.md](ua5.md): UA5: custom rake structures in the app
- [ua6.md](ua6.md): UA6: stable layout while solving
- [ua7.md](ua7.md): UA7: configure and build postflop abstractions in the app

## PLO (PL-packages)

- [pl1.md](pl1.md): PL1: the Omaha core in gs_poker (with PL0, the PLO contracts)
- [pl1m.md](pl1m.md): PL1m: the flush-dead merged indexer for Omaha
- [pl2.md](pl2.md): PL2: PLO ranges, taxonomy and categories, equity
- [pl3.md](pl3.md): PL3: pot-limit betting in TreeConfig / ActionTree
- [pl3r.md](pl3r.md): PL3r: pot-limit rule compiler (MC3 extension)
- [pl4.md](pl4.md): PL4: Engine B made K-generic (exact heads-up postflop PLO), first slice
- [pl4v.md](pl4v.md): PL4v: validation of the exact PLO engine (PV2-PV4)
- [pl4k.md](pl4k.md): PL4k: CPU terminal kernels for the exact PLO engine
- [pl4g.md](pl4g.md): PL4g: the CUDA Omaha terminal kernel and its hybrid integration into the exact PLO engine
- [pl5.md](pl5.md): PL5: gs.sol/2 saves and browse-only opens of exact PLO solutions
- [pl6.md](pl6.md): PL6: PLO query layer and app core (`query_hands`, per-board caches, HandTableModel, FilterSet `hand_expr`)
- [pl8.md](pl8.md): PL8: MCCFR variant plumbing (K-card deals, Omaha showdown, 16,432-class preflop)
- [pl9.md](pl9.md): PL9: PLO card abstraction (features, hierarchical clustering, merged-index tables in gs.abs/1)

## Code health

- [health1.md](health1.md): Code-health sprint 1

## Other material

- [gui_research/](gui_research/): research notes behind gui.md
- [slint_timer_bug/](slint_timer_bug/): the repro for slint_timer_bug.md
- [ux_tokens_sheet.png](ux_tokens_sheet.png): the token sheet for ux_tokens.md
