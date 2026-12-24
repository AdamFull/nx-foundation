#include "core/foundation/vfs/file_scan.h"

#include <utility>

namespace nx::vfs {

FileScan::~FileScan() { stop(); }

std::optional<FileInfo> FileScan::stat(const nx::string_view path) {
  take();
  auto found = m_entries.find(path);
  if (found == m_entries.end())
    found = m_entries.try_emplace(nx::string(path)).first;
  found->second.asked = true;
  return found->second.info;
}

void FileScan::take() {
  if (!m_scan.valid() || !m_scan.ready())
    return;
  if (!m_scan.failed() && !m_scan.cancelled())
    for (const Seen &seen : m_scan.get())
      if (const auto found = m_entries.find(seen.path.view());
          found != m_entries.end())
        found->second.info = seen.info;
  m_scan = {};
}

void FileScan::start(AsyncIoService &io) {
  take();
  if (m_scan.valid() || !io.valid())
    return;
  nx::erase_if(m_entries,
               [](const auto &entry) { return !entry.second.asked; });
  if (m_entries.empty())
    return;
  nx::vector<Seen> files;
  files.reserve(m_entries.size());
  for (auto &[path, entry] : m_entries) {
    entry.asked = false;
    files.push_back({.path = path});
  }
  m_scan =
      io.async({.priority = nx::task_priority::Background,
                .cancellation = m_cancel.token()},
               [files = std::move(files)](AsyncIoContext &context) mutable {
                 for (Seen &seen : files)
                   seen.info = context.stat(seen.path.view());
                 return std::move(files);
               });
}

void FileScan::stop() noexcept {
  if (m_scan.valid()) {
    (void)m_cancel.request_stop();
    m_scan.wait();
    m_scan = {};
    m_cancel.reset();
  }
  m_entries.clear();
}

namespace {

template <typename Stat>
std::optional<SourceFile> present(Stat &&stat, const nx::string_view cooked,
                                  const nx::string_view authored) {
  nx::string_view selected = cooked;
  std::optional<FileInfo> info = stat(cooked);
  if (info && !info->exists) {
    selected = authored;
    info = stat(authored);
  }
  if (!info || !info->exists || info->is_directory || info->mtime_ns == 0)
    return std::nullopt;
  return SourceFile{.path = nx::string(selected), .mtime_ns = info->mtime_ns};
}

} // namespace

std::optional<SourceFile> changed_source(FileScan *const scan,
                                         const nx::string_view cooked,
                                         const nx::string_view authored,
                                         const nx::string_view known,
                                         const u64 known_mtime_ns) {
  const auto changed = [&](const std::optional<SourceFile> &file) {
    return file && (file->path != known || file->mtime_ns != known_mtime_ns);
  };
  if (scan != nullptr &&
      !changed(present(
          [scan](const nx::string_view path) { return scan->stat(path); },
          cooked, authored)))
    return std::nullopt;
  // A scan may be older than a load that has read the file since.
  std::optional<SourceFile> now = present(
      [](const nx::string_view path) {
        return std::optional<FileInfo>(vfs::stat(path));
      },
      cooked, authored);
  if (!changed(now))
    return std::nullopt;
  return now;
}

} // namespace nx::vfs
