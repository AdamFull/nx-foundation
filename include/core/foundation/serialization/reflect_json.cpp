#include "core/foundation/serialization/reflect_json.h"

#include "core/foundation/serialization/json_util.h"
#include "core/foundation/strings/utf8_string.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace nx::json {
namespace {

using reflect::field_info;
using reflect::type_info;
using reflect::type_kind;

[[nodiscard]] const std::byte *at(const void *p, const usize offset) noexcept {
  return static_cast<const std::byte *>(p) + offset;
}
[[nodiscard]] std::byte *at(void *p, const usize offset) noexcept {
  return static_cast<std::byte *>(p) + offset;
}

// Through memcpy rather than a cast: a field is a byte offset into a struct
// this code knows nothing about, so it is not reliably aligned for its type.

[[nodiscard]] i64 load_signed(const void *p, const u32 size) noexcept {
  u64 raw = 0;
  std::memcpy(&raw, p, size);
  if (size < sizeof(u64) && ((raw >> (size * 8 - 1)) & 1) != 0)
    return static_cast<i64>(raw | (~u64{0} << (size * 8)));
  return static_cast<i64>(raw);
}

[[nodiscard]] u64 load_unsigned(const void *p, const u32 size) noexcept {
  u64 raw = 0;
  std::memcpy(&raw, p, size);
  return raw;
}

void store_integer(void *p, const u32 size, const u64 value) noexcept {
  std::memcpy(p, &value, size);
}

[[nodiscard]] f64 load_real(const void *p, const u32 size) noexcept {
  if (size == sizeof(f32)) {
    f32 v;
    std::memcpy(&v, p, sizeof(f32));
    return v;
  }
  f64 v;
  std::memcpy(&v, p, sizeof(f64));
  return v;
}

[[nodiscard]] bool fits_real(const f64 value, const u32 size) noexcept {
  if (!std::isfinite(value))
    return false;
  return size != sizeof(f32) ||
         std::fabs(value) <= std::numeric_limits<f32>::max();
}

void store_real(void *p, const u32 size, const f64 value) noexcept {
  if (size == sizeof(f32)) {
    const auto v = static_cast<f32>(value);
    std::memcpy(p, &v, sizeof(f32));
    return;
  }
  std::memcpy(p, &value, sizeof(f64));
}

[[nodiscard]] value real_value(const void *p, const u32 size) noexcept {
  if (size == sizeof(f32)) {
    f32 v;
    std::memcpy(&v, p, sizeof(f32));
    return value(v);
  }
  return value(load_real(p, size));
}

[[nodiscard]] i64 load_enum(const type_info &t, const void *p) noexcept {
  return t.enumeration->is_signed ? load_signed(p, t.size)
                                  : static_cast<i64>(load_unsigned(p, t.size));
}

} // namespace

[[nodiscard]] static bool same_as(const type_info &t, const void *a,
                                  const void *b) {
  switch (t.kind) {
  case type_kind::string:
    return *static_cast<const string *>(a) == *static_cast<const string *>(b);
  case type_kind::id:
    return static_cast<const id_string *>(a)->id() ==
           static_cast<const id_string *>(b)->id();
  case type_kind::aggregate:
    for (const field_info &f : t.fields)
      if (!same_as(*f.type, at(a, f.offset), at(b, f.offset)))
        return false;
    return true;
  case type_kind::sequence: {
    const auto &seq = *t.sequence;
    const usize n = seq.size(a);
    if (n != seq.size(b))
      return false;
    for (usize i = 0; i < n; ++i)
      if (!same_as(*seq.element, seq.const_at(a, i), seq.const_at(b, i)))
        return false;
    return true;
  }
  case type_kind::opaque:
    return true;
  default:
    return std::memcmp(a, b, t.size) == 0;
  }
}

value write_value(const type_info &t, const void *p, const write_mode mode) {
  switch (t.kind) {
  case type_kind::boolean:
    return value(*static_cast<const bool *>(p));
  case type_kind::integer:
    return value(load_signed(p, t.size));
  case type_kind::unsigned_integer:
    return value(load_unsigned(p, t.size));
  case type_kind::floating:
    return real_value(p, t.size);
  case type_kind::string:
    return value(*static_cast<const string *>(p));
  case type_kind::id:
    return value(static_cast<const id_string *>(p)->view());
  case type_kind::floats: {
    const auto *in = static_cast<const f32 *>(p);
    value a = value::make_array();
    for (u32 i = 0; i < t.components(); ++i)
      a.push_back(value(in[i]));
    return a;
  }
  case type_kind::enumeration: {
    const i64 v = load_enum(t, p);
    // A value the table does not name goes out as its number, which at least
    // round-trips rather than writing an empty string nothing reads back.
    const string_view text = t.enumeration->text(v);
    return text.empty() ? value(v) : value(text);
  }
  case type_kind::aggregate:
    return write_fields(t, p, mode);
  case type_kind::sequence: {
    const auto &seq = *t.sequence;
    value a = value::make_array();
    for (usize i = 0; i < seq.size(p); ++i)
      a.push_back(write_value(*seq.element, seq.const_at(p, i), mode));
    return a;
  }
  case type_kind::opaque:
    break;
  }
  return value();
}

namespace {

/// Where a value sits, as a chain up the reader's stack; spelled out only
/// when there is a problem to name.
struct where {
  const where *parent = nullptr;
  string_view key;
  usize index = 0;
};

void append_path(string &out, const where *w) {
  if (w == nullptr)
    return;
  append_path(out, w->parent);
  if (w->parent != nullptr)
    out.push_back('/');
  if (!w->key.empty())
    out.append(w->key.data(), w->key.size());
  else
    out += nx::format("{}", w->index);
}

void note(read_report &report, const read_issue issue, const where *w) {
  string path;
  append_path(path, w);
  report.add(issue, std::move(path));
}

void read_at(const type_info &t, const value &v, void *p, const where *w,
             read_report &report);

/// get_i64/get_u64 give their fallback for a fraction or a value past 64
/// bits, so two fallbacks that disagree mean @p v is not one.
[[nodiscard]] bool whole_number(const value &v, const bool is_signed,
                                u64 &out) noexcept {
  if (is_signed) {
    const i64 got = v.get_i64(0);
    out = static_cast<u64>(got);
    return got == v.get_i64(1);
  }
  out = v.get_u64(0);
  return out == v.get_u64(1);
}

[[nodiscard]] bool reads_key(const type_info &type, const string_view key) {
  return std::any_of(
      type.fields.begin(), type.fields.end(), [key](const field_info &f) {
        return f.serialised() && f.type->kind != type_kind::opaque &&
               f.key() == key;
      });
}

void read_object(const type_info &type, const value &in, void *object,
                 const where *w, read_report &report) {
  if (in.is_null())
    return;
  if (!in.is_object()) {
    note(report, read_issue::wrong_type, w);
    return;
  }
  for (const field_info &f : type.fields) {
    if (!f.serialised() || f.type->kind == type_kind::opaque)
      continue;
    const value *const field = in.find(f.key());
    if (field == nullptr)
      continue;
    const where at_field{w, f.key()};
    read_at(*f.type, *field, at(object, f.offset), &at_field, report);
  }
  for (const member &m : in.as_object())
    if (!reads_key(type, m.key.view())) {
      const where at_key{w, m.key.view()};
      note(report, read_issue::unknown_key, &at_key);
    }
}

void read_at(const type_info &t, const value &v, void *p, const where *w,
             read_report &report) {
  if (v.is_null())
    return;
  switch (t.kind) {
  case type_kind::boolean:
    if (v.is_bool())
      *static_cast<bool *>(p) = v.get_bool();
    else
      note(report, read_issue::wrong_type, w);
    break;
  case type_kind::integer:
  case type_kind::unsigned_integer: {
    if (!v.is_number()) {
      note(report, read_issue::wrong_type, w);
      break;
    }
    const bool is_signed = t.kind == type_kind::integer;
    u64 got = 0;
    if (whole_number(v, is_signed, got) &&
        reflect::integer_fits(got, t.size, is_signed))
      store_integer(p, t.size, got);
    else
      note(report, read_issue::out_of_range, w);
    break;
  }
  case type_kind::floating: {
    if (!v.is_number()) {
      note(report, read_issue::wrong_type, w);
      break;
    }
    const f64 got = v.get_double();
    if (fits_real(got, t.size))
      store_real(p, t.size, got);
    else
      note(report, read_issue::out_of_range, w);
    break;
  }
  case type_kind::string:
    if (v.is_string())
      *static_cast<string *>(p) = string(v.get_string({}));
    else
      note(report, read_issue::wrong_type, w);
    break;
  case type_kind::id:
    if (v.is_string())
      *static_cast<id_string *>(p) = id_string(v.get_string({}));
    else
      note(report, read_issue::wrong_type, w);
    break;
  case type_kind::floats: {
    if (!v.is_array()) {
      note(report, read_issue::wrong_type, w);
      break;
    }
    // A shorter array leaves the components it does not reach as they were.
    auto *out = static_cast<f32 *>(p);
    const usize n = nx::min<usize>(v.size(), t.components());
    for (usize i = 0; i < n; ++i) {
      const where at_index{w, {}, i};
      if (!v[i].is_number())
        note(report, read_issue::wrong_type, &at_index);
      else if (const f64 got = v[i].get_double(); fits_real(got, sizeof(f32)))
        out[i] = static_cast<f32>(got);
      else
        note(report, read_issue::out_of_range, &at_index);
    }
    if (v.size() > t.components())
      note(report, read_issue::too_long, w);
    break;
  }
  case type_kind::enumeration:
    if (v.is_string()) {
      i64 out = 0;
      if (t.enumeration->value(v.get_string({}), out))
        store_integer(p, t.size, static_cast<u64>(out));
      else
        note(report, read_issue::unknown_name, w);
    } else if (v.is_number()) {
      const bool is_signed = t.enumeration->is_signed;
      u64 got = 0;
      if (whole_number(v, is_signed, got) &&
          reflect::integer_fits(got, t.size, is_signed))
        store_integer(p, t.size, got);
      else
        note(report, read_issue::out_of_range, w);
    } else {
      note(report, read_issue::wrong_type, w);
    }
    break;
  case type_kind::aggregate:
    read_object(t, v, p, w, report);
    break;
  case type_kind::sequence: {
    if (!v.is_array()) {
      note(report, read_issue::wrong_type, w);
      break;
    }
    const auto &seq = *t.sequence;
    seq.resize(p, v.size());
    const usize n = nx::min(v.size(), seq.size(p));
    for (usize i = 0; i < n; ++i) {
      const where at_index{w, {}, i};
      read_at(*seq.element, v[i], seq.at(p, i), &at_index, report);
    }
    if (n < v.size())
      note(report, read_issue::too_long, w);
    break;
  }
  case type_kind::opaque:
    break;
  }
}

} // namespace

string_view to_string(const read_issue issue) noexcept {
  switch (issue) {
  case read_issue::unknown_key:
    return "unknown key";
  case read_issue::wrong_type:
    return "wrong type";
  case read_issue::out_of_range:
    return "out of range";
  case read_issue::unknown_name:
    return "unknown name";
  case read_issue::too_long:
    return "too long";
  }
  return "unknown";
}

void read_report::add(const read_issue issue, string path) {
  if (m_problems.size() == MAX_PROBLEMS) {
    ++m_dropped;
    return;
  }
  m_problems.push_back({issue, std::move(path)});
}

void read_report::merge(const read_report &other) {
  for (const read_problem &p : other.m_problems)
    add(p.issue, p.path);
  m_dropped += other.m_dropped;
}

read_report &read_report::allow(const std::span<const string_view> keys) {
  std::erase_if(m_problems, [keys](const read_problem &p) {
    const string_view path = p.path.view();
    const string_view top = path.substr(0, path.find('/'));
    return std::find(keys.begin(), keys.end(), top) != keys.end();
  });
  return *this;
}

string read_report::describe() const {
  string out;
  for (const read_problem &p : m_problems) {
    if (!out.empty())
      out += "; ";
    out += p.path.empty()
               ? nx::format("{}", to_string(p.issue))
               : nx::format("{}: {}", p.path.view(), to_string(p.issue));
  }
  if (m_dropped != 0)
    out += nx::format("; {} more", m_dropped);
  return out;
}

read_report read_value(const type_info &t, const value &v, void *p) {
  read_report report;
  read_at(t, v, p, nullptr, report);
  return report;
}

value write_fields(const type_info &type, const void *object,
                   const write_mode mode) {
  value out = value::make_object();
  for (const field_info &f : type.fields) {
    if (!f.serialised() || f.type->kind == type_kind::opaque)
      continue;
    const void *p = at(object, f.offset);
    if (mode == write_mode::elide_defaults && type.defaults != nullptr &&
        same_as(*f.type, p, at(type.defaults, f.offset)))
      continue;
    out[f.key()] = write_value(*f.type, p, mode);
  }
  return out;
}

read_report read_fields(const type_info &type, const value &in, void *object) {
  read_report report;
  read_object(type, in, object, nullptr, report);
  return report;
}

namespace {

[[nodiscard]] string_view kind_name(const type_kind k) {
  switch (k) {
  case type_kind::opaque:
    return "opaque";
  case type_kind::boolean:
    return "boolean";
  case type_kind::integer:
    return "integer";
  case type_kind::unsigned_integer:
    return "unsigned";
  case type_kind::floating:
    return "float";
  case type_kind::string:
    return "string";
  case type_kind::id:
    return "id";
  case type_kind::floats:
    return "floats";
  case type_kind::enumeration:
    return "enum";
  case type_kind::aggregate:
    return "aggregate";
  case type_kind::sequence:
    return "sequence";
  }
  return "opaque";
}

/// Nested aggregates and sequences are described this deep, no deeper.
constexpr u32 MAX_SCHEMA_DEPTH = 8;

[[nodiscard]] value fields_schema(const type_info &type,
                                  const std::byte *defaults, u32 depth);

/// What @p t is, with what it holds: an aggregate's fields, a sequence's
/// element, an enum's spellings.
void describe_type(value &out, const type_info &t, const std::byte *defaults,
                   const u32 depth) {
  out.insert("kind", value(kind_name(t.kind)));
  if (t.kind == type_kind::floats)
    out.insert("count", value(nx::cast<i64>(t.components())));
  if (t.kind == type_kind::enumeration && t.enumeration != nullptr) {
    value values = value::make_array();
    for (const reflect::enum_spelling &e : t.enumeration->entries)
      values.push_back(value(e.name));
    out.insert("values", std::move(values));
  }
  if (depth >= MAX_SCHEMA_DEPTH)
    return;
  if (t.kind == type_kind::aggregate)
    out.insert("fields", fields_schema(t, defaults, depth + 1));
  if (t.kind == type_kind::sequence && t.sequence != nullptr &&
      t.sequence->element != nullptr) {
    const type_info &element = *t.sequence->element;
    value of = value::make_object();
    of.insert("name", value(element.name));
    describe_type(of, element, static_cast<const std::byte *>(element.defaults),
                  depth + 1);
    out.insert("element", std::move(of));
    if (t.sequence->fixed)
      out.insert("fixed", value(true));
  }
}

[[nodiscard]] value field_schema(const field_info &f, const std::byte *defaults,
                                 const u32 depth) {
  const type_info &t = *f.type;
  const std::byte *held = defaults != nullptr ? defaults + f.offset : nullptr;
  value out = value::make_object();
  out.insert("name", value(f.name));
  out.insert("key", value(f.key()));
  describe_type(out, t, held, depth);
  if (held != nullptr && t.kind != type_kind::opaque)
    out.insert("default", write_value(t, held));
  if (f.has(reflect::field_flag::transient))
    out.insert("transient", value(true));
  if (f.has(reflect::field_flag::read_only))
    out.insert("readOnly", value(true));
  if (f.has(reflect::field_flag::hidden))
    out.insert("hidden", value(true));
  if (f.attributes.min != 0.0 || f.attributes.max != 0.0) {
    out.insert("min", value(f.attributes.min));
    out.insert("max", value(f.attributes.max));
  }
#if NX_REFLECT_EDITOR
  if (!f.attributes.label.empty())
    out.insert("label", value(f.attributes.label));
#endif
  return out;
}

value fields_schema(const type_info &type, const std::byte *defaults,
                    const u32 depth) {
  value fields = value::make_array();
  for (const field_info &f : type.fields)
    fields.push_back(field_schema(f, defaults, depth));
  return fields;
}
}

value schema_of(const type_info &type) {
  value out = value::make_object();
  out.insert("name", value(type.name));
  describe_type(out, type, static_cast<const std::byte *>(type.defaults), 0);
  return out;
}

}
