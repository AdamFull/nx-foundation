#pragma once

#include "core/foundation/core/foundation.h"
#include "core/foundation/reflection/type.h"
#include "core/foundation/serialization/json.h"
#include "core/foundation/strings/utf8_string.h"

#include <initializer_list>
#include <span>

namespace nx::json {

enum class read_issue : u8 {
  unknown_key,
  wrong_type,
  out_of_range,
  unknown_name,
  too_long,
};

[[nodiscard]] string_view to_string(read_issue issue) noexcept;

struct read_problem {
  read_issue issue = read_issue::wrong_type;
  /// Keys and indices joined by '/', empty for the value itself.
  string path;
};

/// What a read could not take. The fields it could take are set either way,
/// and a field it could not take keeps its value.
class [[nodiscard]] read_report {
public:
  static constexpr usize MAX_PROBLEMS = 32;

  [[nodiscard]] bool ok() const noexcept {
    return m_problems.empty() && m_dropped == 0;
  }
  explicit operator bool() const noexcept { return ok(); }

  [[nodiscard]] std::span<const read_problem> problems() const noexcept {
    return {m_problems.data(), m_problems.size()};
  }
  /// Problems past MAX_PROBLEMS, counted but not kept.
  [[nodiscard]] usize dropped() const noexcept { return m_dropped; }

  /// Forgets every problem at or under the top-level @p keys, which the
  /// caller reads itself.
  read_report &allow(std::span<const string_view> keys);
  read_report &allow(std::initializer_list<string_view> keys) {
    return allow(std::span<const string_view>(keys.begin(), keys.size()));
  }

  /// "rate: wrong type; colour/4: too long"
  [[nodiscard]] string describe() const;

  void add(read_issue issue, string path);
  /// Adds @p other's problems after these, under the same bound.
  void merge(const read_report &other);

private:
  nx::vector<read_problem> m_problems;
  usize m_dropped = 0;
};

enum class write_mode : u8 {
  elide_defaults,
  every_field,
};

[[nodiscard]] value write_fields(const reflect::type_info &type,
                                 const void *object,
                                 write_mode mode = write_mode::elide_defaults);

/// Null or an absent key leaves a field as it was.
read_report read_fields(const reflect::type_info &type, const value &in,
                        void *object);

/// One value of any reflected type; read_value leaves what @p in omits as it
/// was.
[[nodiscard]] value write_value(const reflect::type_info &type,
                                const void *object,
                                write_mode mode = write_mode::every_field);
read_report read_value(const reflect::type_info &type, const value &in,
                       void *object);

/// What a reflected type holds, for a tool to build a form from: its kind,
/// an aggregate's fields with their keys, defaults and flags, a sequence's
/// element, an enum's spellings.
[[nodiscard]] value schema_of(const reflect::type_info &type);

template <class T>
[[nodiscard]] value
write_fields(const T &object,
             const write_mode mode = write_mode::elide_defaults) {
  return write_fields(reflect::type_of<T>(), &object, mode);
}

template <class T> read_report read_fields(const value &in, T &object) {
  return read_fields(reflect::type_of<T>(), in, &object);
}

}
