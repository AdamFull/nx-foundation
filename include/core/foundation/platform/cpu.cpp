#include "core/foundation/platform/cpu.h"

#include "core/foundation/core/foundation.h"

#if NX_ARCH_X64
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace nx {

namespace {

bool detect_avx2_fma() noexcept {
#if NX_ARCH_X64
  unsigned r[4] = {};
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
  __cpuid(reinterpret_cast<int *>(r), 0);
  if (r[0] < 7)
    return false;
  __cpuid(reinterpret_cast<int *>(r), 1);
  const unsigned ecx = r[2];
  __cpuidex(reinterpret_cast<int *>(r), 7, 0);
  const unsigned ebx7 = r[1];
  const bool osxsave = (ecx >> 27) & 1;
  const unsigned long long xcr0 = osxsave ? _xgetbv(0) : 0;
#else
  if (__get_cpuid_max(0, nullptr) < 7)
    return false;
  __get_cpuid(1, &r[0], &r[1], &r[2], &r[3]);
  const unsigned ecx = r[2];
  __cpuid_count(7, 0, r[0], r[1], r[2], r[3]);
  const unsigned ebx7 = r[1];
  const bool osxsave = (ecx >> 27) & 1;
  unsigned lo = 0, hi = 0;
  if (osxsave)
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  const unsigned long long xcr0 =
      (static_cast<unsigned long long>(hi) << 32) | lo;
#endif
  const bool fma = (ecx >> 12) & 1, avx = (ecx >> 28) & 1;
  const bool avx2 = (ebx7 >> 5) & 1;
  // The OS saves the YMM registers.
  return fma && avx && avx2 && osxsave && (xcr0 & 6) == 6;
#else
  return false;
#endif
}

} // namespace

bool cpu_has_avx2_fma() noexcept {
  static const bool has = detect_avx2_fma();
  return has;
}

} // namespace nx
