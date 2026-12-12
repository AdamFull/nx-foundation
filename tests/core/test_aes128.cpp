#include "framework/nxtest.h"

#include "core/foundation/core/aes128.h"

#include <algorithm>

namespace {

using Block = std::array<u8, nx::AES_BLOCK_BYTES>;

template <usize N>
[[nodiscard]] std::array<u8, N> bytes_of(const char (&hex)[N * 2 + 1]) {
  const auto digit = [](const char c) {
    return nx::cast<u8>(c <= '9' ? c - '0' : c - 'a' + 10);
  };
  std::array<u8, N> out{};
  for (usize i = 0; i < N; ++i)
    out[i] = nx::cast<u8>(digit(hex[i * 2]) << 4 | digit(hex[i * 2 + 1]));
  return out;
}

void require_hardware() {
  if (!nx::aes128_accelerated())
    SKIP("this processor has no AES instructions");
}

/// What the keystream holds from @p counter on, one block a call.
[[nodiscard]] nx::vector<u8> stream_by_block(const Block &key, Block counter,
                                             const usize size) {
  nx::vector<u8> out(size, u8{0});
  for (usize at = 0; at < size; at += nx::AES_BLOCK_BYTES) {
    const usize n = std::min(nx::AES_BLOCK_BYTES, size - at);
    REQUIRE(nx::aes128_ctr(key, counter, {out.data() + at, n}));
    for (usize i = nx::AES_BLOCK_BYTES; i-- > 0;)
      if (++counter[i] != 0)
        break;
  }
  return out;
}

} // namespace

TEST_CASE("aes128: the FIPS 197 cipher example") {
  require_hardware();
  const auto key = bytes_of<16>("000102030405060708090a0b0c0d0e0f");
  const auto plain = bytes_of<16>("00112233445566778899aabbccddeeff");
  Block stream{};
  REQUIRE(nx::aes128_ctr(key, plain, stream));
  CHECK(stream == bytes_of<16>("69c4e0d86a7b0430d8cdb78070b4c55a"));
}

TEST_CASE("aes128: the SP 800-38A counter-mode example") {
  require_hardware();
  const auto key = bytes_of<16>("2b7e151628aed2a6abf7158809cf4f3c");
  const auto counter = bytes_of<16>("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
  auto text = bytes_of<64>("6bc1bee22e409f96e93d7e117393172a"
                           "ae2d8a571e03ac9c9eb76fac45af8e51"
                           "30c81c46a35ce411e5fbc1191a0a52ef"
                           "f69f2445df4f9b17ad2b417be66c3710");
  REQUIRE(nx::aes128_ctr(key, counter, text));
  CHECK(text == bytes_of<64>("874d6191b620e3261bef6864990db6ce"
                             "9806f66b7970fdff8617187bb9fffdff"
                             "5ae4df3edbd5d35e5b4f09020db03eab"
                             "1e031dda2fbe03d1792170a0f3009cee"));
  // Counter mode is its own inverse.
  REQUIRE(nx::aes128_ctr(key, counter, text));
  CHECK(text[0] == 0x6b);
  CHECK(text[63] == 0x10);
}

TEST_CASE("aes128: blocks enciphered together match blocks one at a time") {
  require_hardware();
  const auto key = bytes_of<16>("2b7e151628aed2a6abf7158809cf4f3c");
  const auto counter = bytes_of<16>("0123456789abcdeffffffffffffffff9");
  const nx::vector<u8> whole = stream_by_block(key, counter, 700);
  for (usize size = 0; size <= whole.size(); ++size) {
    nx::vector<u8> part(size, u8{0});
    REQUIRE(nx::aes128_ctr(key, counter, {part.data(), part.size()}));
    CHECK(std::equal(part.begin(), part.end(), whole.begin()));
  }
}

TEST_CASE("aes128: the counter carries across its low half") {
  require_hardware();
  const auto key = bytes_of<16>("000102030405060708090a0b0c0d0e0f");
  const auto counter = bytes_of<16>("00000000000000fffffffffffffffffe");
  nx::vector<u8> together(4 * nx::AES_BLOCK_BYTES, u8{0});
  REQUIRE(nx::aes128_ctr(key, counter, {together.data(), together.size()}));
  CHECK(together == stream_by_block(key, counter, together.size()));
  Block third{};
  REQUIRE(nx::aes128_ctr(key, bytes_of<16>("00000000000001000000000000000000"),
                         third));
  CHECK(std::equal(third.begin(), third.end(),
                   together.begin() + 2 * nx::AES_BLOCK_BYTES));
}
