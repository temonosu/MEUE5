// Minimal parallel-for on a shared thread pool. Nested calls run inline.
#pragma once
#include <cstdint>
#include <functional>

namespace vfx {

// Calls fn(chunkBegin, chunkEnd) over [begin, end) split into chunks of at least `grain` items.
// Blocks until all chunks finish. Exceptions thrown by fn are rethrown on the calling thread.
void parallelFor(int64_t begin, int64_t end, int64_t grain, const std::function<void(int64_t, int64_t)>& fn);

// Number of worker threads used by parallelFor (>= 1).
int parallelThreadCount();
// Force single-threaded execution (used by determinism tests). 0 restores the default.
void setParallelThreadLimit(int n);

} // namespace vfx
