#pragma once

#include "core/foundation/core/foundation.h"
#include "core/foundation/core/time.h"
#include "core/foundation/threading/thread_pool.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <iterator>
#include <span>
#include <type_traits>
#include <utility>

namespace nx {

class compact_context {
public:
  static constexpr usize DEFAULT_CROSSOVER = 32 * 1024;
  static constexpr usize MIN_CROSSOVER = 4 * 1024;
  static constexpr usize MAX_CROSSOVER = 4 * 1024 * 1024;

  [[nodiscard]] usize crossover() const noexcept { return m_crossover; }
  void set_crossover(usize n) noexcept { m_crossover = n; }

  /// Serial compaction: keep in[i] where @p keep(in[i]), in order. Returns the
  /// survivor count. @p out must hold at least in.size() elements, and may be
  /// @p in itself or overlap it from before; one overlapping from after is
  /// refused.
  template <class T, class Keep>
  static usize compact_serial(std::span<const T> in, std::span<T> out,
                              Keep keep) {
    NX_ASSERT(out.size() >= in.size() && "compact: out is shorter than in");
    if (out.size() < in.size())
      return 0;
    const bool from_after =
        overlap(in, out) && std::less<const T *>{}(in.data(), out.data());
    NX_ASSERT(!from_after && "compact: out overlaps in from after it");
    if (from_after)
      return 0;
    usize j = 0;
    for (usize i = 0; i < in.size(); ++i)
      if (keep(in[i]))
        out[j++] = in[i];
    return j;
  }

  template <class T, class Keep>
  usize compact(std::span<const T> in, std::span<T> out, Keep keep,
                thread_pool &pool) {
    if (in.size() < m_crossover || pool.worker_count() == 0)
      return compact_serial(in, out, keep);
    return compact_parallel(in, out, keep, pool);
  }

  template <class T, class Keep>
  usize compact_parallel(std::span<const T> in, std::span<T> out, Keep keep,
                         thread_pool &pool) {
    const usize n = in.size();
    NX_ASSERT(out.size() >= n && "compact: out is shorter than in");
    if (out.size() < n)
      return 0;
    const u32 workers = pool.worker_count();
    if (n == 0 || workers == 0 || overlap(in, out))
      return compact_serial(in, out, keep);

    const u32 chunks = workers + 1;
    const usize per_chunk = (n + chunks - 1) / chunks;
    m_flags.resize(n);
    m_counts.resize(chunks);
    u8 *const flags = m_flags.data();
    usize *const counts = m_counts.data();
    const T *const src = in.data();
    T *const dst = out.data();

    const auto slice = [=](const usize c) {
      const usize begin = nx::min(c * per_chunk, n);
      return std::pair{begin, nx::min(begin + per_chunk, n)};
    };
    pool.parallel_for(0, chunks, 1, [&](const usize c) {
      const auto [begin, end] = slice(c);
      usize kept = 0;
      for (usize i = begin; i < end; ++i) {
        const bool k = keep(src[i]);
        flags[i] = k ? u8{1} : u8{0};
        kept += k ? 1u : 0u;
      }
      counts[c] = kept;
    });
    const usize total = exclusive_scan(counts, chunks);
    pool.parallel_for(0, chunks, 1, [&](const usize c) {
      const auto [begin, end] = slice(c);
      usize out_pos = counts[c];
      for (usize i = begin; i < end; ++i)
        if (flags[i])
          dst[out_pos++] = src[i];
    });
    return total;
  }

  template <class T>
  [[nodiscard]] static bool overlap(std::span<const T> in,
                                    std::span<T> out) noexcept {
    const std::less<const T *> before;
    return before(in.data(), out.data() + out.size()) &&
           before(out.data(), in.data() + in.size());
  }

  /// @p out holds at least @p count elements.
  template <class T, class Produce>
  static usize transform_compact_serial(usize count, std::span<T> out,
                                        Produce produce) {
    NX_ASSERT(out.size() >= count && "compact: out is shorter than count");
    if (out.size() < count)
      return 0;
    usize j = 0;
    for (usize i = 0; i < count; ++i)
      if (produce(i, out[j]))
        ++j;
    return j;
  }

  template <class T, class Produce>
  usize transform_compact(usize count, std::span<T> scratch, std::span<T> out,
                          Produce produce, thread_pool &pool) {
    if (count < m_crossover || pool.worker_count() == 0)
      return transform_compact_serial(count, out, produce);
    return transform_compact_parallel(count, scratch, out, produce, pool);
  }

  template <class T, class Produce>
  usize transform_compact_parallel(usize count, std::span<T> scratch,
                                   std::span<T> out, Produce produce,
                                   thread_pool &pool) {
    NX_ASSERT(scratch.size() >= count && out.size() >= count &&
              "compact: scratch or out is shorter than count");
    if (scratch.size() < count || out.size() < count)
      return 0;
    const u32 workers = pool.worker_count();
    if (count == 0 || workers == 0)
      return transform_compact_serial(count, out, produce);

    const u32 chunks = workers + 1;
    const usize per_chunk = (count + chunks - 1) / chunks;
    m_flags.resize(count);
    m_counts.resize(chunks);
    u8 *const flags = m_flags.data();
    usize *const counts = m_counts.data();
    T *const scr = scratch.data();
    T *const dst = out.data();

    const auto slice = [=](const usize c) {
      const usize begin = nx::min(c * per_chunk, count);
      return std::pair{begin, nx::min(begin + per_chunk, count)};
    };
    pool.parallel_for(0, chunks, 1, [&](const usize c) {
      const auto [begin, end] = slice(c);
      usize kept = 0;
      for (usize i = begin; i < end; ++i) {
        const bool k = produce(i, scr[i]);
        flags[i] = k ? u8{1} : u8{0};
        kept += k ? 1u : 0u;
      }
      counts[c] = kept;
    });
    const usize total = exclusive_scan(counts, chunks);
    pool.parallel_for(0, chunks, 1, [&](const usize c) {
      const auto [begin, end] = slice(c);
      usize out_pos = counts[c];
      for (usize i = begin; i < end; ++i)
        if (flags[i])
          dst[out_pos++] = scr[i];
    });
    return total;
  }

  template <class GenElem, class Keep>
  void calibrate(thread_pool &pool, GenElem gen, Keep keep) {
    using T = std::decay_t<decltype(gen(usize{0}))>;
    if (pool.worker_count() == 0) {
      m_crossover = ~usize{0};
      return;
    }

    static constexpr usize probes[] = {8192,  16384, 24576, 32768,
                                       49152, 65536, 98304, 131072};
    constexpr usize N = 131072;
    nx::vector<T> in(N), out(N);
    for (usize i = 0; i < N; ++i)
      in[i] = gen(i);

    const auto best_us = [&](const usize n, bool parallel) {
      double best = 1e30;
      for (int r = 0; r < 3; ++r) {
        if (parallel)
          nx::this_thread::sleep_for(std::chrono::milliseconds(1));
        const nx::stopwatch watch;
        if (parallel)
          compact_parallel(std::span<const T>(in.data(), n),
                           std::span<T>(out.data(), n), keep, pool);
        else
          compact_serial(std::span<const T>(in.data(), n),
                         std::span<T>(out.data(), n), keep);
        const f64 us = watch.elapsed().micros_f();
        best = us < best ? us : best;
      }
      return best;
    };

    const usize *const first = std::partition_point(
        std::begin(probes), std::end(probes), [&](const usize n) {
          return best_us(n, true) >= 0.9 * best_us(n, false);
        });
    const usize cross = first != std::end(probes) ? *first : MAX_CROSSOVER;
    m_crossover = nx::min(nx::max(cross, MIN_CROSSOVER), MAX_CROSSOVER);
  }

private:
  /// Turns per-chunk counts into each chunk's first output slot.
  static usize exclusive_scan(usize *const counts, const u32 chunks) noexcept {
    usize total = 0;
    for (u32 c = 0; c < chunks; ++c) {
      const usize kept = counts[c];
      counts[c] = total;
      total += kept;
    }
    return total;
  }

  usize m_crossover = DEFAULT_CROSSOVER;
  nx::vector<u8> m_flags;
  nx::vector<usize> m_counts;
};

}
