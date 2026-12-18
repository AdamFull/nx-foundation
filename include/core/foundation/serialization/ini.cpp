#include "core/foundation/serialization/ini.h"

#include "core/foundation/serialization/asset_policy.h"
#include "core/foundation/serialization/async_documents.h"
#include "core/foundation/serialization/nva.h"
#include "core/foundation/vfs/vfs.h"

namespace nx::ini {
namespace {

[[nodiscard]] constexpr bool ascii_space(const char c) noexcept {
  return c == ' ' || c == '\t' || c == '\v' || c == '\f';
}

[[nodiscard]] constexpr nx::string_view trim(nx::string_view text) noexcept {
  while (!text.empty() && ascii_space(text.front()))
    text.remove_prefix(1);
  while (!text.empty() && ascii_space(text.back()))
    text.remove_suffix(1);
  return text;
}

[[nodiscard]] constexpr bool valid_section(const nx::string_view section) {
  for (const char c : section)
    if (c == '[' || c == ']' || c == '\r' || c == '\n')
      return false;
  return true;
}

[[nodiscard]] constexpr usize bom_length(const nx::string_view text) {
  return text.size() >= 3 && nx::cast<u8>(text[0]) == 0xefu &&
                 nx::cast<u8>(text[1]) == 0xbbu &&
                 nx::cast<u8>(text[2]) == 0xbfu
             ? 3
             : 0;
}

[[nodiscard]] constexpr bool valid_key(const nx::string_view key) {
  if (key.empty() || trim(key) != key || key.front() == ';' ||
      key.front() == '#')
    return false;
  for (const char c : key)
    if (c == '=' || c == '[' || c == ']' || c == '\r' || c == '\n')
      return false;
  return true;
}

[[nodiscard]] constexpr bool needs_quotes(const nx::string_view value) {
  if (value.empty())
    return false;
  if (trim(value) != value)
    return true;
  for (const char c : value)
    if (c == ';' || c == '#' || c == '"' || c == '\r' || c == '\n' ||
        c == '\t')
      return true;
  return false;
}

void append_value(nx::string &out, const nx::string_view value) {
  if (!needs_quotes(value)) {
    out.append(value);
    return;
  }

  out.push_back(u8'"');
  for (const char c : value) {
    switch (c) {
    case '\\':
      out.append("\\\\");
      break;
    case '"':
      out.append("\\\"");
      break;
    case '\n':
      out.append("\\n");
      break;
    case '\r':
      out.append("\\r");
      break;
    case '\t':
      out.append("\\t");
      break;
    default:
      out.push_back(c);
      break;
    }
  }
  out.push_back(u8'"');
}

[[nodiscard]] nx::result<nx::string, ParseError>
parse_value(const nx::string_view source, const usize line,
            const usize value_column) {
  const nx::string_view value = trim(source);
  const usize leading = nx::cast<usize>(value.data() - source.data());
  if (value.empty() || value.front() != '"') {
    usize comment = nx::string_view::npos;
    for (usize i = 0; i < value.size(); ++i) {
      if ((value[i] == ';' || value[i] == '#') &&
          (i == 0 || ascii_space(value[i - 1]))) {
        comment = i;
        break;
      }
    }
    return nx::string(trim(value.substr(0, comment)));
  }

  nx::string decoded;
  for (usize i = 1; i < value.size(); ++i) {
    const char c = value[i];
    if (c == '"') {
      const nx::string_view trailing = trim(value.substr(i + 1));
      if (!trailing.empty() && trailing.front() != ';' &&
          trailing.front() != '#') {
        return nx::err(ParseError{ParseErrorKind::TrailingCharacters, line,
                                  value_column + leading + i + 1});
      }
      return decoded;
    }
    if (c != '\\') {
      decoded.push_back(c);
      continue;
    }
    if (++i >= value.size()) {
      return nx::err(ParseError{ParseErrorKind::UnterminatedString, line,
                                value_column + leading + i});
    }
    switch (value[i]) {
    case '\\':
      decoded.push_back(u8'\\');
      break;
    case '"':
      decoded.push_back(u8'"');
      break;
    case 'n':
      decoded.push_back(u8'\n');
      break;
    case 'r':
      decoded.push_back(u8'\r');
      break;
    case 't':
      decoded.push_back(u8'\t');
      break;
    default:
      return nx::err(ParseError{ParseErrorKind::InvalidEscape, line,
                                value_column + leading + i + 1});
    }
  }

  return nx::err(ParseError{ParseErrorKind::UnterminatedString, line,
                            value_column + leading + value.size()});
}

/// Where a comment at the end of an assignment starts in @p after, the text
/// after its '=', or npos when it has none. The text parses.
[[nodiscard]] usize comment_start(const nx::string_view after) noexcept {
  const nx::string_view value = trim(after);
  const usize leading = nx::cast<usize>(value.data() - after.data());
  usize from = 0;
  if (!value.empty() && value.front() == '"') {
    for (usize i = 1; i < value.size(); ++i) {
      if (value[i] == '\\') {
        ++i;
      } else if (value[i] == '"') {
        from = i + 1;
        break;
      }
    }
  }
  for (usize i = from; i < value.size(); ++i)
    if ((value[i] == ';' || value[i] == '#') &&
        (i == 0 || ascii_space(value[i - 1])))
      return leading + i;
  return nx::string_view::npos;
}

} // namespace

nx::string_view ParseError::message() const noexcept {
  switch (kind) {
  case ParseErrorKind::InvalidSection:
    return "invalid section header";
  case ParseErrorKind::MissingAssignment:
    return "expected a key/value assignment";
  case ParseErrorKind::InvalidKey:
    return "invalid key";
  case ParseErrorKind::UnterminatedString:
    return "unterminated quoted value";
  case ParseErrorKind::InvalidEscape:
    return "invalid escape sequence";
  case ParseErrorKind::TrailingCharacters:
    return "unexpected characters after quoted value";
  }
  return "invalid INI document";
}

const nx::string *Document::find(const nx::string_view section,
                                 const nx::string_view key) const noexcept {
  for (const Entry &entry : m_entries)
    if (entry.section == section && entry.key == key)
      return &entry.value;
  return nullptr;
}

nx::string *Document::find(const nx::string_view section,
                           const nx::string_view key) noexcept {
  for (Entry &entry : m_entries)
    if (entry.section == section && entry.key == key)
      return &entry.value;
  return nullptr;
}

bool Document::set(const nx::string_view section, const nx::string_view key,
                   const nx::string_view value) {
  if (!valid_section(section) || !valid_key(key))
    return false;
  if (nx::string *const existing = find(section, key)) {
    *existing = nx::string(value);
    return true;
  }
  m_entries.push_back(
      Entry{nx::string(section), nx::string(key), nx::string(value)});
  return true;
}

bool Document::erase(const nx::string_view section,
                     const nx::string_view key) noexcept {
  for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
    if (it->section == section && it->key == key) {
      m_entries.erase(it);
      return true;
    }
  }
  return false;
}

nx::string Document::serialize() const {
  nx::string out;
  const auto write_entries = [this, &out](const nx::string_view section) {
    for (const Entry &entry : m_entries) {
      if (entry.section != section)
        continue;
      out.append(entry.key.view());
      out.append(" = ");
      append_value(out, entry.value.view());
      out.push_back(u8'\n');
    }
  };

  write_entries({});
  for (usize i = 0; i < m_entries.size(); ++i) {
    const nx::string_view section = m_entries[i].section.view();
    if (section.empty())
      continue;
    bool seen = false;
    for (usize previous = 0; previous < i; ++previous) {
      if (m_entries[previous].section == section) {
        seen = true;
        break;
      }
    }
    if (seen)
      continue;
    if (!out.empty())
      out.push_back(u8'\n');
    out.push_back(u8'[');
    out.append(section);
    out.append("]\n");
    write_entries(section);
  }
  return out;
}

nx::result<Document, ParseError> parse(nx::string_view text) {
  Document document;
  nx::string section;
  usize line_number = 1;
  usize offset = bom_length(text);

  while (offset < text.size()) {
    const usize end = text.find('\n', offset);
    const usize count = end == nx::string_view::npos ? text.size() - offset
                                                      : end - offset;
    nx::string_view line = text.substr(offset, count);
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    const nx::string_view content = trim(line);
    const usize leading = nx::cast<usize>(content.data() - line.data());

    if (!content.empty() && content.front() != ';' &&
        content.front() != '#') {
      if (content.front() == '[') {
        const usize close = content.find(']');
        if (close == nx::string_view::npos) {
          return nx::err(ParseError{ParseErrorKind::InvalidSection,
                                    line_number, leading + 1});
        }
        const nx::string_view name = trim(content.substr(1, close - 1));
        const nx::string_view trailing = trim(content.substr(close + 1));
        if (name.empty() || !valid_section(name) ||
            (!trailing.empty() && trailing.front() != ';' &&
             trailing.front() != '#')) {
          return nx::err(ParseError{ParseErrorKind::InvalidSection,
                                    line_number, leading + 1});
        }
        section = nx::string(name);
      } else {
        const usize assignment = content.find('=');
        if (assignment == nx::string_view::npos) {
          return nx::err(ParseError{ParseErrorKind::MissingAssignment,
                                    line_number, leading + 1});
        }
        const nx::string_view key = trim(content.substr(0, assignment));
        if (!valid_key(key)) {
          return nx::err(ParseError{ParseErrorKind::InvalidKey, line_number,
                                    leading + 1});
        }
        auto value = parse_value(content.substr(assignment + 1), line_number,
                                 leading + assignment + 2);
        if (!value)
          return nx::err(value.error());
        (void)document.set(section.view(), key, value->view());
      }
    }

    if (end == nx::string_view::npos)
      break;
    offset = end + 1;
    ++line_number;
  }
  return document;
}

nx::result<nx::string, ParseError> assign(const nx::string_view text,
                                          const nx::string_view section,
                                          const nx::string_view key,
                                          const nx::string_view value) {
  if (!valid_section(section) || trim(section) != section)
    return nx::err(ParseError{ParseErrorKind::InvalidSection, 0, 0});
  if (!valid_key(key))
    return nx::err(ParseError{ParseErrorKind::InvalidKey, 0, 0});
  if (auto parsed = parse(text); !parsed)
    return nx::err(parsed.error());

  const usize first_end = text.find('\n');
  const nx::string_view newline = first_end != nx::string_view::npos &&
                                          first_end > 0 &&
                                          text[first_end - 1] == '\r'
                                      ? "\r\n"
                                      : "\n";

  const usize bom = bom_length(text);
  nx::string out(text.substr(0, bom));
  nx::string current;
  bool assigned = false;
  // Where a missing key goes: after the section's last assignment, or its
  // header when it has none.
  usize insert_at = nx::string_view::npos;
  usize offset = bom;
  while (offset < text.size()) {
    const usize end = text.find('\n', offset);
    const usize next = end == nx::string_view::npos ? text.size() : end + 1;
    const nx::string_view line = text.substr(offset, next - offset);
    nx::string_view body = line;
    if (!body.empty() && body.back() == '\n')
      body.remove_suffix(1);
    if (!body.empty() && body.back() == '\r')
      body.remove_suffix(1);
    const nx::string_view content = trim(body);
    offset = next;

    if (content.empty() || content.front() == ';' || content.front() == '#') {
      out.append(line);
      continue;
    }
    if (content.front() == '[') {
      current = nx::string(trim(content.substr(1, content.find(']') - 1)));
      out.append(line);
      if (current == section && insert_at == nx::string_view::npos)
        insert_at = out.size();
      continue;
    }
    const usize equals = content.find('=');
    if (current != section || trim(content.substr(0, equals)) != key) {
      out.append(line);
      if (current == section)
        insert_at = out.size();
      continue;
    }
    // The key's own line: its indent as written, the new value, and any
    // comment it ended with.
    const nx::string_view after = content.substr(equals + 1);
    const usize comment = comment_start(after);
    out.append(body.substr(0, nx::cast<usize>(content.data() - body.data())));
    out.append(key);
    out.append(" = ");
    append_value(out, value);
    if (comment != nx::string_view::npos) {
      out.push_back(u8' ');
      out.append(after.substr(comment));
    }
    out.append(line.substr(body.size()));
    assigned = true;
    insert_at = out.size();
  }
  if (assigned)
    return out;

  nx::string added;
  added.append(key);
  added.append(" = ");
  append_value(added, value);
  added.append(newline);
  // Keys outside any section come before the first header.
  if (section.empty() && insert_at == nx::string_view::npos)
    insert_at = bom;
  if (insert_at != nx::string_view::npos) {
    if (insert_at > bom && out[insert_at - 1] != '\n')
      added.insert(0, newline);
    out.insert(insert_at, added.view());
    return out;
  }
  if (!out.empty() && out.back() != '\n')
    out.append(newline);
  if (!out.empty())
    out.append(newline);
  out.push_back(u8'[');
  out.append(section);
  out.push_back(u8']');
  out.append(newline);
  out.append(added.view());
  return out;
}

namespace {

constexpr u32 COOKED_FORMAT = nx::nva::fourcc('N', 'X', 'I', 'N');
constexpr u32 COOKED_ENTRIES = nx::nva::fourcc('E', 'N', 'T', 'S');
constexpr u16 COOKED_VERSION = 1;

} // namespace

nx::vector<u8> encode(const Document &document) {
  nx::nva::Writer entries;
  entries.u32v(nx::cast<u32>(document.entries().size()));
  for (const Entry &entry : document.entries()) {
    entries.str(entry.section.view());
    entries.str(entry.key.view());
    entries.str(entry.value.view());
  }
  nx::nva::ChunkWriter container(COOKED_FORMAT, COOKED_VERSION);
  container.add(COOKED_ENTRIES, entries.span());
  return container.finish();
}

std::optional<Document> decode(const std::span<const u8> bytes) {
  const auto view = nx::nva::View::open(bytes, COOKED_FORMAT);
  if (!view || view->version() != COOKED_VERSION)
    return std::nullopt;
  nx::nva::Reader reader(view->chunk(COOKED_ENTRIES));
  const u32 count = reader.u32v();
  // Three empty strings are twelve bytes of lengths at least.
  if (!reader.require_items(count, 12))
    return std::nullopt;
  Document out;
  for (u32 i = 0; i < count; ++i) {
    const nx::string_view section = reader.str();
    const nx::string_view key = reader.str();
    const nx::string_view value = reader.str();
    if (!reader.ok() || !out.set(section, key, value))
      return std::nullopt;
  }
  if (!reader.ok() || reader.remaining() != 0)
    return std::nullopt;
  return out;
}

nx::string_view LoadError::message() const noexcept {
  switch (kind) {
  case LoadErrorKind::NotFound:
    return "not found";
  case LoadErrorKind::Unreadable:
    return "could not be read";
  case LoadErrorKind::Malformed:
    return "its cooked file is not a document of this version";
  case LoadErrorKind::Invalid:
    return parse.message();
  case LoadErrorKind::Busy:
    return "the I/O service is busy";
  }
  return "unknown error";
}

namespace {

// The one load path: blocking or as an I/O job, only the reads differ.
template <typename Stat, typename Read>
[[nodiscard]] nx::result<Document, LoadError>
load_with(const nx::string_view source, Stat &&stat, Read &&read) {
  nx::string cooked_path(source);
  cooked_path += ".nxb";
  const nx::vfs::FileInfo cooked_info = stat(cooked_path.view());
  if (cooked_info.exists) {
    const auto cooked = read(cooked_path.view());
    if (!cooked)
      return nx::err(LoadError{.kind = LoadErrorKind::Unreadable});
    std::optional<Document> decoded = decode({cooked->data(), cooked->size()});
    if (!decoded)
      return nx::err(LoadError{.kind = LoadErrorKind::Malformed});
    return std::move(*decoded);
  }
  if (!nx::asset_policy::can_fallback_to_authored_source(cooked_info.exists))
    return nx::err(LoadError{.kind = LoadErrorKind::NotFound});
  const auto bytes = read(source);
  if (!bytes)
    return nx::err(
        LoadError{.kind = bytes.error().kind == nx::fs::io_error::NotFound
                              ? LoadErrorKind::NotFound
                              : LoadErrorKind::Unreadable});
  auto parsed = parse(nx::string_view(
      reinterpret_cast<const char *>(bytes->data()), bytes->size()));
  if (!parsed)
    return nx::err(
        LoadError{.kind = LoadErrorKind::Invalid, .parse = parsed.error()});
  return std::move(parsed.value());
}

} // namespace

nx::result<Document, LoadError> load(const nx::string_view source) {
  return load_with(
      source, [](const nx::fs::path_view path) { return nx::vfs::stat(path); },
      [](const nx::fs::path_view path) { return nx::vfs::read(path); });
}

future<nx::result<Document, LoadError>> load(vfs::AsyncIoService &io,
                                             const nx::string_view source,
                                             vfs::AsyncIoRequest request) {
  auto loading = io.async(std::move(request), [path = nx::string(source)](
                                                 vfs::AsyncIoContext &context) {
    return load_with(
        path.view(),
        [&](const nx::fs::path_view at) { return context.stat(at); },
        [&](const nx::fs::path_view at) { return context.read(at); });
  });
  if (loading.valid())
    return loading;
  return io.completed(nx::result<Document, LoadError>(
      nx::err(LoadError{.kind = io.accepting() ? LoadErrorKind::Busy
                                               : LoadErrorKind::Unreadable})));
}

} // namespace nx::ini
