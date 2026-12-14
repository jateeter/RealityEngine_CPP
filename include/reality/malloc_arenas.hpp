#pragma once

// glibc gives each thread that contends for the heap an arena of its own, up to
// 8 per core, and memory freed into one arena is not reusable by another. Under
// autopush the RE's request threads churn per-step buffers across many arenas,
// and RSS kept rising after the 250-step history had filled: ~105 KB/step on a
// release install (RealityEngine_CPP#204). Soaking the Linux image with the
// full corpus, 3000 steps: default arenas grew 2292 -> 2359 MiB after step 1200;
// with two arenas RSS held at 1864 MiB from step 1500 on, ~500 MiB lower.
//
// The cap is set here, not only in an image, so every launch path gets it. An
// explicit MALLOC_ARENA_MAX in the environment wins: glibc reads it at start-up
// and this does nothing. Elsewhere (macOS, musl) it is a no-op.

#include <cstdlib>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace reality {

inline constexpr int kDefaultMallocArenas = 2;

// The arena cap applied, or 0 when none was (non-glibc, or the environment set it).
inline int capMallocArenas(int arenas = kDefaultMallocArenas) {
#if defined(__GLIBC__)
  if (const char* e = std::getenv("MALLOC_ARENA_MAX"); e && *e) return 0;
  if (mallopt(M_ARENA_MAX, arenas) == 1) return arenas;
#endif
  (void)arenas;
  return 0;
}

}  // namespace reality
