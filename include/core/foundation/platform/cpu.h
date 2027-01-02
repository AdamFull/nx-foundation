#pragma once

namespace nx {

/// Whether this CPU, and the OS's saved registers, run AVX2 and FMA. False
/// on other architectures.
[[nodiscard]] bool cpu_has_avx2_fma() noexcept;

} // namespace nx
