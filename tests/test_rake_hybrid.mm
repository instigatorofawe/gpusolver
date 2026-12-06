// Rake (E15, docs/design/rake.md) in the hybrid backend on Metal: the device-independent bodies of
// tests/hybrid_suite.hpp (the GPU river kernel's raked showdowns against CpuSolver, reproducibility, the raked
// postflop-solver turn reference R2); the CUDA build runs the same in tests/cuda/test_cuda_hybrid.cpp.
#include "hybrid_suite.hpp"

using namespace gs;
using namespace gs::test::hybrid_suite;

TEST(rake_hybrid_first_iteration_matches_cpu) { rake_first_iteration_matches_cpu<HybridSolver>(); }

TEST(rake_hybrid_reproducible_and_converges_like_cpu) { rake_reproducible_and_converges_like_cpu<HybridSolver>(); }

TEST(rake_hybrid_matches_pfs_R2_turn) { rake_matches_pfs_R2<HybridSolver>(); }
