#include "core/foundation/core/aes128.h"

#include <bit>
#include <cstdlib>

#if NX_ARCH_X64
#include <immintrin.h>
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#elif NX_ARCH_AARCH64
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif
#if defined(NX_PLATFORM_WINDOWS)
#include <windows.h>
#elif defined(NX_PLATFORM_LINUX) || defined(NX_PLATFORM_ANDROID)
#include <sys/auxv.h>
#endif
#endif

namespace nx {
namespace {

constexpr usize ROUNDS = 10;
/// Blocks enciphered together, so each round's latency hides behind the
/// others'.
constexpr usize LANES = 8;

using RoundKeys = std::array<u8, (ROUNDS + 1) * AES_BLOCK_BYTES>;

constexpr u8 SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b,
    0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
    0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26,
    0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
    0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed,
    0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f,
    0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14,
    0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
    0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f,
    0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
    0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f,
    0xb0, 0x54, 0xbb, 0x16};

/// FIPS 197's key expansion, in software: ARMv8 has no instruction for it,
/// and it runs once a call.
[[nodiscard]] RoundKeys
expand(const std::array<u8, AES128_KEY_BYTES> &key) noexcept {
  RoundKeys keys{};
  for (usize i = 0; i < AES128_KEY_BYTES; ++i)
    keys[i] = key[i];
  u8 rcon = 1;
  for (usize i = AES128_KEY_BYTES; i < keys.size(); i += 4) {
    u8 word[4] = {keys[i - 4], keys[i - 3], keys[i - 2], keys[i - 1]};
    if (i % AES128_KEY_BYTES == 0) {
      const u8 first = word[0];
      word[0] = nx::cast<u8>(SBOX[word[1]] ^ rcon);
      word[1] = SBOX[word[2]];
      word[2] = SBOX[word[3]];
      word[3] = SBOX[first];
      rcon = nx::cast<u8>((rcon << 1) ^ ((rcon >> 7) * 0x1b));
    }
    for (usize j = 0; j < 4; ++j)
      keys[i + j] = nx::cast<u8>(keys[i + j - AES128_KEY_BYTES] ^ word[j]);
  }
  return keys;
}

[[nodiscard]] u64 swap_bytes(const u64 v) noexcept {
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
  return _byteswap_uint64(v);
#else
  return __builtin_bswap64(v);
#endif
}

static_assert(std::endian::native == std::endian::little,
              "a counter block is put together from byte-swapped halves");

struct Counter {
  u64 high = 0;
  u64 low = 0;

  /// The next block's halves as a little-endian load of it reads them, and
  /// a step on.
  void next(u64 &first, u64 &second) noexcept {
    first = swap_bytes(high);
    second = swap_bytes(low);
    if (++low == 0)
      ++high;
  }
};

[[nodiscard]] Counter
counter_of(const std::array<u8, AES_BLOCK_BYTES> &counter) noexcept {
  Counter out;
  for (usize i = 0; i < 8; ++i) {
    out.high = (out.high << 8) | counter[i];
    out.low = (out.low << 8) | counter[8 + i];
  }
  return out;
}

using ctr_fn = void (*)(const RoundKeys &, Counter, u8 *, usize) noexcept;

#if NX_ARCH_X64
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
#define NX_AES_TARGET
#else
#define NX_AES_TARGET __attribute__((target("aes,sse2")))
#endif

[[nodiscard]] __m128i next_block(Counter &counter) noexcept {
  u64 first = 0, second = 0;
  counter.next(first, second);
  return _mm_set_epi64x(nx::cast<i64>(second), nx::cast<i64>(first));
}

/// Enciphers the first @p lanes of @p block in place.
NX_AES_TARGET void encipher_aesni(const __m128i (&round)[ROUNDS + 1],
                                  __m128i *const block,
                                  const usize lanes) noexcept {
  for (usize i = 0; i < lanes; ++i)
    block[i] = _mm_xor_si128(block[i], round[0]);
  for (usize r = 1; r < ROUNDS; ++r)
    for (usize i = 0; i < lanes; ++i)
      block[i] = _mm_aesenc_si128(block[i], round[r]);
  for (usize i = 0; i < lanes; ++i)
    block[i] = _mm_aesenclast_si128(block[i], round[ROUNDS]);
}

NX_AES_TARGET void ctr_aesni(const RoundKeys &keys, Counter counter, u8 *data,
                             usize size) noexcept {
  __m128i round[ROUNDS + 1];
  for (usize r = 0; r <= ROUNDS; ++r)
    round[r] = _mm_loadu_si128(
        reinterpret_cast<const __m128i *>(keys.data() + r * AES_BLOCK_BYTES));
  __m128i block[LANES];
  for (; size >= LANES * AES_BLOCK_BYTES;
       size -= LANES * AES_BLOCK_BYTES, data += LANES * AES_BLOCK_BYTES) {
    for (usize i = 0; i < LANES; ++i)
      block[i] = next_block(counter);
    encipher_aesni(round, block, LANES);
    for (usize i = 0; i < LANES; ++i) {
      auto *const at = reinterpret_cast<__m128i *>(data + i * AES_BLOCK_BYTES);
      _mm_storeu_si128(at, _mm_xor_si128(_mm_loadu_si128(at), block[i]));
    }
  }
  const usize lanes = (size + AES_BLOCK_BYTES - 1) / AES_BLOCK_BYTES;
  for (usize i = 0; i < lanes; ++i)
    block[i] = next_block(counter);
  encipher_aesni(round, block, lanes);
  alignas(16) u8 stream[LANES * AES_BLOCK_BYTES];
  for (usize i = 0; i < lanes; ++i)
    _mm_store_si128(reinterpret_cast<__m128i *>(stream + i * AES_BLOCK_BYTES),
                    block[i]);
  for (usize i = 0; i < size; ++i)
    data[i] ^= stream[i];
}

[[nodiscard]] bool cpu_has_aes() noexcept {
  unsigned r[4] = {};
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
  __cpuid(reinterpret_cast<int *>(r), 1);
#else
  if (__get_cpuid(1, &r[0], &r[1], &r[2], &r[3]) == 0)
    return false;
#endif
  return ((r[2] >> 25) & 1) != 0;
}
#endif

#if NX_ARCH_AARCH64
#if defined(NX_COMPILER_MSVC) && !defined(NX_COMPILER_CLANG)
#define NX_AES_TARGET
#elif defined(NX_COMPILER_CLANG)
#define NX_AES_TARGET __attribute__((target("aes")))
#else
#define NX_AES_TARGET __attribute__((target("+aes")))
#endif

[[nodiscard]] uint8x16_t next_block(Counter &counter) noexcept {
  u64 first = 0, second = 0;
  counter.next(first, second);
  return vcombine_u8(vcreate_u8(first), vcreate_u8(second));
}

/// Enciphers the first @p lanes of @p block in place. AESE adds the round
/// key before it substitutes, so the last key is added on its own.
NX_AES_TARGET void encipher_armv8(const uint8x16_t (&round)[ROUNDS + 1],
                                  uint8x16_t *const block,
                                  const usize lanes) noexcept {
  for (usize r = 0; r + 1 < ROUNDS; ++r)
    for (usize i = 0; i < lanes; ++i)
      block[i] = vaesmcq_u8(vaeseq_u8(block[i], round[r]));
  for (usize i = 0; i < lanes; ++i)
    block[i] = veorq_u8(vaeseq_u8(block[i], round[ROUNDS - 1]), round[ROUNDS]);
}

NX_AES_TARGET void ctr_armv8(const RoundKeys &keys, Counter counter, u8 *data,
                             usize size) noexcept {
  uint8x16_t round[ROUNDS + 1];
  for (usize r = 0; r <= ROUNDS; ++r)
    round[r] = vld1q_u8(keys.data() + r * AES_BLOCK_BYTES);
  uint8x16_t block[LANES];
  for (; size >= LANES * AES_BLOCK_BYTES;
       size -= LANES * AES_BLOCK_BYTES, data += LANES * AES_BLOCK_BYTES) {
    for (usize i = 0; i < LANES; ++i)
      block[i] = next_block(counter);
    encipher_armv8(round, block, LANES);
    for (usize i = 0; i < LANES; ++i) {
      u8 *const at = data + i * AES_BLOCK_BYTES;
      vst1q_u8(at, veorq_u8(vld1q_u8(at), block[i]));
    }
  }
  const usize lanes = (size + AES_BLOCK_BYTES - 1) / AES_BLOCK_BYTES;
  for (usize i = 0; i < lanes; ++i)
    block[i] = next_block(counter);
  encipher_armv8(round, block, lanes);
  u8 stream[LANES * AES_BLOCK_BYTES];
  for (usize i = 0; i < lanes; ++i)
    vst1q_u8(stream + i * AES_BLOCK_BYTES, block[i]);
  for (usize i = 0; i < size; ++i)
    data[i] ^= stream[i];
}

[[nodiscard]] bool cpu_has_aes() noexcept {
#if defined(NX_PLATFORM_APPLE)
  return true;
#elif defined(NX_PLATFORM_WINDOWS)
  return IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE) !=
         0;
#elif defined(NX_PLATFORM_LINUX) || defined(NX_PLATFORM_ANDROID)
  constexpr unsigned long HWCAP_AES_BIT = 1ul << 3;
  return (getauxval(AT_HWCAP) & HWCAP_AES_BIT) != 0;
#else
  return false;
#endif
}
#endif

[[nodiscard]] ctr_fn best_ctr() noexcept {
#if NX_ARCH_X64
  static const ctr_fn chosen = cpu_has_aes() ? ctr_aesni : nullptr;
  return chosen;
#elif NX_ARCH_AARCH64
  static const ctr_fn chosen = cpu_has_aes() ? ctr_armv8 : nullptr;
  return chosen;
#else
  return nullptr;
#endif
}

} // namespace

bool aes128_ctr(const std::array<u8, AES128_KEY_BYTES> &key,
                const std::array<u8, AES_BLOCK_BYTES> &counter,
                const std::span<u8> bytes) noexcept {
  const ctr_fn run = best_ctr();
  if (run == nullptr)
    return false;
  if (!bytes.empty())
    run(expand(key), counter_of(counter), bytes.data(), bytes.size());
  return true;
}

bool aes128_accelerated() noexcept { return best_ctr() != nullptr; }

} // namespace nx
