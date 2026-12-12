#pragma once

#include "core/foundation/core/foundation.h"

#include <array>
#include <span>

namespace nx {

inline constexpr usize AES_BLOCK_BYTES = 16;
inline constexpr usize AES128_KEY_BYTES = 16;

/// XORs @p bytes with AES-128's counter-mode keystream (NIST SP 800-38A):
/// block i of the stream enciphers @p counter plus i, one 128-bit big-endian
/// number. It runs only on the processor's AES instructions.
/// @returns false, having changed nothing, where the processor has none.
[[nodiscard]] bool aes128_ctr(const std::array<u8, AES128_KEY_BYTES> &key,
                              const std::array<u8, AES_BLOCK_BYTES> &counter,
                              std::span<u8> bytes) noexcept;

/// Whether aes128_ctr runs on this processor.
[[nodiscard]] bool aes128_accelerated() noexcept;

} // namespace nx
