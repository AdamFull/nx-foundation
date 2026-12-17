#pragma once

#include "core/foundation/containers/hash_map.h"
#include "core/foundation/core/foundation.h"
#include "core/foundation/core/hash.h"
#include "core/foundation/strings/utf8_string.h"
#include "core/foundation/strings/utf8_string_view.h"
#include "core/foundation/threading/sync.h"

#include <atomic>
#include <compare>
#include <cstdio>
#include <cstring>
#include <format>

namespace nx {

namespace detail {

void report_id_string_collision(u64 id, string_view kept, string_view refused,
                                u64 count) noexcept;

[[nodiscard]] constexpr u64 id_string_hash(string_view s) noexcept {
  if (s.empty())
    return 0;
  const u64 h = hash_fnv1a64(s.data(), s.size());
  return h == 0 ? ~u64{0} : h;
}

/// Bytes live in an append-only arena of fixed-size pages, never moved or freed, so a const char*
/// from a lookup stays valid for the life of the program.
class id_string_pool {
public:
  struct entry {
    const char *data;
    u32 length;
  };

  struct stats {
    usize count;
    usize bytes_used;
    usize page_count;
    u64 collisions;
  };

  id_string_pool() = default;
  id_string_pool(const id_string_pool &) = delete;
  id_string_pool &operator=(const id_string_pool &) = delete;
  ~id_string_pool() {
    for (const page &p : m_pages)
      mem_free(p.base);
  }

  void register_bytes(u64 id, string_view s) {
    if (id == 0)
      return;
    entry kept;
    if (!lookup(id, kept)) {
      scoped_lock write(m_mutex);
      const auto it = m_map.find(id);
      if (it == m_map.end()) {
        m_map.emplace(id, store(s));
        return;
      }
      kept = it->second;
    }
    const string_view kept_text(kept.data, kept.length);
    if (kept_text != s)
      report_id_string_collision(
          id, kept_text, s,
          m_collisions.fetch_add(1, std::memory_order_relaxed) + 1);
  }

  [[nodiscard]] u64 intern(string_view s) {
    const u64 id = id_string_hash(s);
    register_bytes(id, s);
    return id;
  }

  [[nodiscard]] bool lookup(u64 id, entry &out) const noexcept {
    if (id == 0) {
      out = entry{"", 0};
      return true;
    }
    scoped_shared_lock read(m_mutex);
    const auto it = m_map.find(id);
    if (it == m_map.end())
      return false;
    out = it->second;
    return true;
  }

  [[nodiscard]] stats snapshot() const noexcept {
    scoped_shared_lock read(m_mutex);
    usize used = 0;
    for (const page &p : m_pages)
      used += p.used;
    return stats{m_map.size(), used, m_pages.size(),
                 m_collisions.load(std::memory_order_relaxed)};
  }

private:
  static constexpr usize kPageSize = 64 * 1024;

  struct page {
    char *base;
    usize used;
    usize capacity;
  };

  entry store(string_view s) {
    const usize need = s.size() + 1;
    if (m_pages.empty() ||
        m_pages.back().capacity - m_pages.back().used < need) {
      const usize capacity = nx::max(kPageSize, need);
      char *base = static_cast<char *>(mem_alloc(capacity));
      m_pages.push_back(page{base, 0, capacity});
    }
    page &p = m_pages.back();
    char *dst = p.base + p.used;
    std::memcpy(dst, s.data(), s.size());
    dst[s.size()] = '\0';
    p.used += need;
    return entry{dst, nx::cast<u32>(s.size())};
  }

  mutable rw_lock m_mutex;
  std::atomic<u64> m_collisions{0};
  hash_map<u64, entry> m_map;
  vector<page> m_pages;
};

[[nodiscard]] inline id_string_pool &id_string_intern_pool() noexcept {
  static id_string_pool *pool = new id_string_pool();
  return *pool;
}

}

/// Interned string identified by a 64-bit hash; see the file header. The empty
/// id_string has id 0. Run-time construction interns the bytes so the text is
/// recoverable; from_literal computes the id only.
class id_string {
public:
  using id_type = u64;

  constexpr id_string() noexcept = default;

  constexpr id_string(string_view s) noexcept
      : m_id(detail::id_string_hash(s)) {
    if (!std::is_constant_evaluated() && !s.empty())
      detail::id_string_intern_pool().register_bytes(m_id, s);
  }

  constexpr id_string(const char *s) noexcept : id_string(string_view(s)) {}

  id_string(const string &s) noexcept : id_string(s.view()) {}

  /// Reconstruct from a previously serialized id without interning bytes.
  [[nodiscard]] static constexpr id_string from_id(id_type id) noexcept {
    id_string out;
    out.m_id = id;
    return out;
  }

  /// Compile-time construction. Computes the id only; bytes are not interned.
  [[nodiscard]] static consteval id_string
  from_literal(string_view s) noexcept {
    id_string out;
    out.m_id = detail::id_string_hash(s);
    return out;
  }

  [[nodiscard]] constexpr id_type id() const noexcept { return m_id; }
  [[nodiscard]] constexpr bool empty() const noexcept { return m_id == 0; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept {
    return m_id != 0;
  }

  /// True when the original bytes are present in the intern pool.
  [[nodiscard]] bool is_resolvable() const noexcept {
    detail::id_string_pool::entry e;
    return detail::id_string_intern_pool().lookup(m_id, e);
  }

  /// Original bytes if known, otherwise an empty view.
  [[nodiscard]] string_view view() const noexcept {
    detail::id_string_pool::entry e;
    if (detail::id_string_intern_pool().lookup(m_id, e))
      return string_view(e.data, e.length);
    return string_view{};
  }

  /// Null-terminated original bytes if known, otherwise "".
  [[nodiscard]] const char *c_str() const noexcept {
    detail::id_string_pool::entry e;
    if (detail::id_string_intern_pool().lookup(m_id, e))
      return e.data;
    return "";
  }

  [[nodiscard]] string to_string() const { return string(view()); }

  void swap(id_string &o) noexcept {
    const id_type t = m_id;
    m_id = o.m_id;
    o.m_id = t;
  }

  [[nodiscard]] friend constexpr bool operator==(id_string a,
                                                 id_string b) noexcept {
    return a.m_id == b.m_id;
  }
  [[nodiscard]] friend constexpr std::strong_ordering
  operator<=>(id_string a, id_string b) noexcept {
    return a.m_id <=> b.m_id;
  }

  [[nodiscard]] friend constexpr bool operator==(id_string a,
                                                 string_view b) noexcept {
    return a.m_id == detail::id_string_hash(b);
  }

  struct lexical_less {
    [[nodiscard]] bool operator()(id_string a, id_string b) const noexcept {
      return a.view() < b.view();
    }
  };

private:
  id_type m_id = 0;
};

static_assert(sizeof(id_string) == sizeof(u64));
static_assert(std::is_trivially_copyable_v<id_string>);

NX_FORCE_INLINE void swap(id_string &a, id_string &b) noexcept { a.swap(b); }

[[nodiscard]] inline detail::id_string_pool::stats id_string_stats() noexcept {
  return detail::id_string_intern_pool().snapshot();
}

inline namespace literals {
[[nodiscard]] inline id_string operator""_id(const char *s, usize n) {
  return id_string(string_view(s, n));
}
}

}

template <> struct std::hash<nx::id_string> {
  [[nodiscard]] std::size_t operator()(const nx::id_string &s) const noexcept {
    return nx::cast<std::size_t>(s.id());
  }
};

template <class CharT>
struct std::formatter<nx::id_string, CharT>
    : std::formatter<std::basic_string_view<CharT>, CharT> {
  template <class FormatContext>
  auto format(const nx::id_string &s, FormatContext &ctx) const {
    using Base = std::formatter<std::basic_string_view<CharT>, CharT>;
    if (s.empty())
      return Base::format({}, ctx);
    const nx::string_view v = s.view();
    if constexpr (std::is_same_v<CharT, char>) {
      if (!v.empty())
        return Base::format(v, ctx);
      char buf[24];
      const int len = std::snprintf(buf, sizeof(buf), "0x%016llx",
                                    nx::cast<unsigned long long>(s.id()));
      return Base::format(std::string_view(buf, nx::cast<std::size_t>(len)),
                          ctx);
    } else {
      std::basic_string<CharT> wide;
      if constexpr (sizeof(CharT) == sizeof(char16_t)) {
        const std::u16string units = s.to_string().u16string();
        wide.assign(units.begin(), units.end());
      } else {
        const std::u32string units = s.to_string().u32string();
        wide.assign(units.begin(), units.end());
      }
      return Base::format(std::basic_string_view<CharT>(wide), ctx);
    }
  }
};