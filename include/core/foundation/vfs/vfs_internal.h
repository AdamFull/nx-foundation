#pragma once

#include "core/foundation/containers/small_vector.h"
#include "core/foundation/containers/string_set.h"
#include "core/foundation/vfs/vfs.h"

#include <cstring>

namespace nx::vfs::detail {

struct NativeReadFile {
  nx::string path;
  FileInfo info;
};

/// Resolves the first existing provider for a virtual path. A lower-priority
/// native mount is deliberately not selected when a higher-priority memory or
/// archive device owns the entry; this preserves normal VFS shadowing rules.
/// Only native devices are asked: false as soon as the next candidate is
/// another kind, whose stat may block.
[[nodiscard]] bool resolve_native_read(path_view vpath, NativeReadFile &out);

[[nodiscard]] constexpr char ascii_lower(const char c) noexcept {
  return c >= 'A' && c <= 'Z' ? nx::cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool ascii_iequals(const nx::string_view a,
                                           const nx::string_view b) noexcept {
  if (a.size() != b.size())
    return false;
  for (usize i = 0; i < a.size(); ++i)
    if (ascii_lower(a[i]) != ascii_lower(b[i]))
      return false;
  return true;
}

/// Windows opens a device for these names, whatever the extension.
[[nodiscard]] constexpr bool
windows_device_name(const nx::string_view seg) noexcept {
  const nx::string_view base = seg.substr(0, seg.find('.'));
  for (const nx::string_view name : {"con", "prn", "aux", "nul"})
    if (ascii_iequals(base, name))
      return true;
  return base.size() == 4 && base[3] >= '1' && base[3] <= '9' &&
         (ascii_iequals(base.substr(0, 3), "com") ||
          ascii_iequals(base.substr(0, 3), "lpt"));
}

/// A virtual path segment names an entry under its parent and nothing else: a
/// ':' would let a host device read it as a drive ("C:") or a Windows stream,
/// and Windows drops a trailing '.' or ' ', so two spellings would name one
/// file.
[[nodiscard]] constexpr bool
valid_vsegment(const nx::string_view seg) noexcept {
  for (const char c : seg)
    if (c == ':' || c == '\0')
      return false;
  if (!seg.empty() && (seg.back() == '.' || seg.back() == ' '))
    return false;
  return !windows_device_name(seg);
}

/// "/a/b" for any spelling of a virtual path, '\\' as well as '/' separating;
/// empty when it climbs above the root or holds an invalid segment.
[[nodiscard]] inline nx::string canon_vpath(const path_view v) {
  const nx::string_view p = v.native();
  nx::small_vector<nx::string_view, 16> segs;
  usize i = 0;
  while (i < p.size()) {
    while (i < p.size() && nx::fs::path::is_separator(p[i]))
      ++i;
    const usize start = i;
    while (i < p.size() && !nx::fs::path::is_separator(p[i]))
      ++i;
    const nx::string_view seg = p.substr(start, i - start);
    if (seg.empty() || seg == ".")
      continue;
    if (seg == "..") {
      if (segs.empty())
        return {};
      segs.pop_back();
      continue;
    }
    if (!valid_vsegment(seg))
      return {};
    segs.push_back(seg);
  }
  nx::string out("/");
  for (usize k = 0; k < segs.size(); ++k) {
    if (k)
      out.push_back('/');
    out.append(segs[k]);
  }
  return out;
}

[[nodiscard]] inline nx::string canon_rel(const path_view rel) {
  nx::string s = canon_vpath(rel);
  if (!s.empty() && s.front() == '/')
    s.erase(0, 1);
  return s;
}

/// Read-only stream that owns its bytes, so it survives the source entry being
/// replaced or removed - unlike nx::fs::open_memory, which only aliases.
class BlobStream final : public nx::fs::stream {
public:
  explicit BlobStream(nx::blob<u8> data) : m_data(std::move(data)) {}

  usize read(void *dst, usize bytes) override {
    const usize n = nx::min(bytes, m_data.size() - m_cursor);
    if (n)
      std::memcpy(dst, m_data.data() + m_cursor, n);
    m_cursor += n;
    return n;
  }

  bool seek(i64 offset, nx::fs::seek_origin origin) override {
    const i64 base = origin == nx::fs::seek_origin::begin ? 0
                     : origin == nx::fs::seek_origin::current
                         ? nx::cast<i64>(m_cursor)
                         : nx::cast<i64>(m_data.size());
    const i64 pos = base + offset;
    if (pos < 0 || pos > nx::cast<i64>(m_data.size()))
      return false;
    m_cursor = nx::cast<usize>(pos);
    return true;
  }

  [[nodiscard]] i64 tell() const override { return nx::cast<i64>(m_cursor); }
  [[nodiscard]] i64 size() const override {
    return nx::cast<i64>(m_data.size());
  }
  [[nodiscard]] bool eof() const override { return m_cursor >= m_data.size(); }

private:
  nx::blob<u8> m_data;
  usize m_cursor = 0;
};

/// Dedups directory children: the flat-key devices (memory, zip) rediscover a
/// subdirectory once per file under it. Keyed by name, not by hash - a
/// collision would silently drop a file, and listing is not a hot path.
class ChildSet {
public:
  [[nodiscard]] bool insert(const nx::string_view name) {
    return m_seen.insert(nx::string(name)).second;
  }

private:
  nx::string_set m_seen;
};

} // namespace nx::vfs::detail
