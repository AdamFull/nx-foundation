#pragma once

#include "core/foundation/containers/blob.h"
#include "core/foundation/strings/utf8_string.h"
#include "core/foundation/vfs/vfs.h"

#include <optional>

namespace nx::vfs {

class AsyncIoContext;

/// Whole, bounded reads through the VFS or through one async I/O request, so
/// a loader gathers its files the same way on either.
class SourceReader {
public:
  virtual ~SourceReader() = default;
  [[nodiscard]] virtual FileInfo stat(path_view path) = 0;
  /// Null when @p path is missing, a directory or larger than @p max_bytes.
  [[nodiscard]] virtual std::optional<nx::blob<u8>> read(path_view path,
                                                         u64 max_bytes) = 0;
};

class VfsSourceReader final : public SourceReader {
public:
  [[nodiscard]] FileInfo stat(path_view path) override;
  [[nodiscard]] std::optional<nx::blob<u8>> read(path_view path,
                                                 u64 max_bytes) override;
};

class ContextSourceReader final : public SourceReader {
public:
  explicit ContextSourceReader(AsyncIoContext &context) noexcept
      : m_context(context) {}

  [[nodiscard]] FileInfo stat(path_view path) override;
  [[nodiscard]] std::optional<nx::blob<u8>> read(path_view path,
                                                 u64 max_bytes) override;

private:
  AsyncIoContext &m_context;
};

/// A bundle cooked to `<path>.nxb`, and the authored file it was cooked from.
/// A path that names the bundle itself has only the cooked file.
struct CookedSibling {
  nx::string cooked_path;
  nx::string authored_path;
  bool cooked_only = false;
};

[[nodiscard]] CookedSibling cooked_sibling(nx::string_view path);

enum class CookedReadError : u8 {
  None,
  CookedTooLarge,
  CookedUnreadable,
  NoCooked,
  NoAuthored,
};

struct CookedReadLimits {
  u64 cooked = 0;
  u64 authored = 0;
};

struct CookedOrAuthored {
  nx::blob<u8> bytes;
  bool cooked = false;
};

/// Reads @p cooked_path, or @p authored_path when nothing is at @p cooked_path
/// and asset policy allows it; an empty @p authored_path never falls back. A
/// cooked file that is there but unreadable is an error, never hidden by its
/// source. An empty authored file counts as missing.
[[nodiscard]] CookedReadError read_cooked_or_authored(SourceReader &reader,
                                                      path_view cooked_path,
                                                      path_view authored_path,
                                                      CookedReadLimits limits,
                                                      CookedOrAuthored &out);

/// read_cooked_or_authored on @p paths, falling back only when they allow it.
[[nodiscard]] CookedReadError
read_cooked_or_authored(SourceReader &reader, const CookedSibling &paths,
                        CookedReadLimits limits, CookedOrAuthored &out);

/// "no cooked model at '/a.nxb'" and the like, @p noun naming the asset.
[[nodiscard]] nx::string describe(CookedReadError error,
                                  nx::string_view cooked_path,
                                  nx::string_view authored_path,
                                  nx::string_view noun);

} // namespace nx::vfs
