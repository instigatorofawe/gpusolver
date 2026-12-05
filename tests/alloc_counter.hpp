// Counting allocator hook shared by all tests: tests/alloc_counter.cpp replaces the global operator new /
// delete for the whole test binary (there can be only one replacement). Allocations are counted only while
// g_count_allocs is set; libc++'s array / nothrow forms forward to the replaced scalar forms.
#pragma once

#include <atomic>

namespace gs::test {
extern std::atomic<bool> g_count_allocs;
extern std::atomic<long> g_allocs;
}  // namespace gs::test
