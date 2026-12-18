#include "core/foundation/vfs/cooked_source.h"

#include "core/foundation/serialization/asset_policy.h"
#include "core/foundation/strings/format.h"
#include "core/foundation/vfs/async_io.h"

namespace nx::vfs {

FileInfo VfsSourceReader::stat(const path_view path) {
  return nx::vfs::stat(path);
}

std::optional<nx::blob<u8>> VfsSourceReader::read(const path_view path,
                                                  const u64 max_bytes) {
  const FileInfo info = nx::vfs::stat(path);
  if (!info.exists || info.is_directory || info.size > max_bytes)
    return std::nullopt;
  auto bytes = nx::vfs::read(path);
  if (!bytes || bytes->size() > max_bytes)
    return std::nullopt;
  return std::move(bytes.value());
}

FileInfo ContextSourceReader::stat(const path_view path) {
  return m_context.stat(path);
}

std::optional<nx::blob<u8>> ContextSourceReader::read(const path_view path,
                                                      const u64 max_bytes) {
  const FileInfo info = m_context.stat(path);
  if (!info.exists || info.is_directory || info.size > max_bytes)
    return std::nullopt;
  auto bytes = m_context.read(path, max_bytes);
  if (!bytes)
    return std::nullopt;
  return std::move(bytes.value());
}

CookedSibling cooked_sibling(const nx::string_view path) {
  constexpr nx::string_view suffix = ".nxb";
  if (path.ends_with(suffix))
    return {.cooked_path = nx::string(path),
            .authored_path =
                nx::string(path.substr(0, path.size() - suffix.size())),
            .cooked_only = true};
  return {.cooked_path = nx::format("{}{}", path, suffix),
          .authored_path = nx::string(path)};
}

CookedReadError read_cooked_or_authored(SourceReader &reader,
                                        const path_view cooked_path,
                                        const path_view authored_path,
                                        const CookedReadLimits limits,
                                        CookedOrAuthored &out) {
  out = {};
  const FileInfo cooked = reader.stat(cooked_path);
  if (cooked.exists) {
    if (cooked.is_directory || cooked.size > limits.cooked)
      return CookedReadError::CookedTooLarge;
    auto bytes = reader.read(cooked_path, limits.cooked);
    if (!bytes)
      return CookedReadError::CookedUnreadable;
    out.bytes = std::move(*bytes);
    out.cooked = true;
    return CookedReadError::None;
  }
  if (authored_path.empty() ||
      !nx::asset_policy::can_fallback_to_authored_source(cooked.exists))
    return CookedReadError::NoCooked;
  auto bytes = reader.read(authored_path, limits.authored);
  if (!bytes || bytes->empty())
    return CookedReadError::NoAuthored;
  out.bytes = std::move(*bytes);
  return CookedReadError::None;
}

CookedReadError read_cooked_or_authored(SourceReader &reader,
                                        const CookedSibling &paths,
                                        const CookedReadLimits limits,
                                        CookedOrAuthored &out) {
  return read_cooked_or_authored(reader, paths.cooked_path,
                                 paths.cooked_only ? nx::string_view{}
                                                   : paths.authored_path.view(),
                                 limits, out);
}

nx::string describe(const CookedReadError error,
                    const nx::string_view cooked_path,
                    const nx::string_view authored_path,
                    const nx::string_view noun) {
  switch (error) {
  case CookedReadError::None:
    break;
  case CookedReadError::CookedTooLarge:
    return nx::format("cooked {} '{}' exceeds its size limit", noun,
                      cooked_path);
  case CookedReadError::CookedUnreadable:
    return nx::format("cooked {} '{}' cannot be read", noun, cooked_path);
  case CookedReadError::NoCooked:
    return nx::format("no cooked {} at '{}'", noun, cooked_path);
  case CookedReadError::NoAuthored:
    return nx::format("no bounded {} at '{}'", noun, authored_path);
  }
  return {};
}

} // namespace nx::vfs
