#pragma once

#include "core/foundation/containers/string_map.h"
#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/vfs.h"

#include <optional>

namespace nx::vfs {

/// Looks at files on an I/O worker for an owner that polls many of them for
/// changes, so the poll itself never waits on a disk or a remote mount. All
/// calls come from the owner's thread.
class FileScan {
public:
  FileScan() = default;
  ~FileScan();
  FileScan(const FileScan &) = delete;
  FileScan &operator=(const FileScan &) = delete;

  /// What the last scan found at @p path, empty when it did not look there.
  /// The next scan does.
  [[nodiscard]] std::optional<FileInfo> stat(nx::string_view path);
  /// Looks again at every path asked for since the last scan started. Does
  /// nothing while that one runs.
  void start(AsyncIoService &io);
  /// Cancels a running scan and forgets what earlier ones found.
  void stop() noexcept;

private:
  struct Entry {
    std::optional<FileInfo> info;
    bool asked = false;
  };
  struct Seen {
    nx::string path;
    FileInfo info;
  };

  void take();

  nx::string_map<Entry> m_entries;
  nx::future<nx::vector<Seen>> m_scan;
  nx::cancellation_source m_cancel;
};

/// The file a source is read from, its cooked or its authored one, and when
/// that was written.
struct SourceFile {
  nx::string path;
  u64 mtime_ns = 0;
};

/// The file at @p cooked or, without one, @p authored, when it is not the one
/// at @p known written at @p known_mtime_ns. Empty as well when neither is
/// there. With @p scan the disk is read only once a scan found a change.
[[nodiscard]] std::optional<SourceFile>
changed_source(FileScan *scan, nx::string_view cooked, nx::string_view authored,
               nx::string_view known, u64 known_mtime_ns);

} // namespace nx::vfs
