#include "framework/nxtest.h"

#include "core/foundation/core/time.h"
#include "core/foundation/threading/thread.h"
#include "core/foundation/threading/thread_pool.h"
#include "vfs_fixture.h"

#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/file_scan.h"

#include <atomic>

namespace vfs = nx::vfs;
using vfs_fixture::scoped_vfs;

namespace {

/// Two files whose times a test sets, 0 for a missing one. It counts the
/// looks the thread that made it takes.
class TimedDevice final : public vfs::Device {
public:
  std::atomic<u64> cooked{0};
  std::atomic<u64> authored{0};
  u32 own_looks = 0;

  [[nodiscard]] vfs::FileInfo stat(const vfs::path_view rel) override {
    if (nx::this_thread::id() == m_owner)
      ++own_looks;
    const u64 mtime = rel == "a.nxb"    ? cooked.load()
                      : rel == "a.json" ? authored.load()
                                        : 0u;
    return {.size = 1, .mtime_ns = mtime, .exists = mtime != 0};
  }
  [[nodiscard]] vfs::io_result<nx::blob<u8>> read(vfs::path_view) override {
    return nx::err(vfs::file_error{vfs::io_error::NotFound, 0});
  }
  [[nodiscard]] vfs::io_result<vfs::stream_ptr> open(vfs::path_view) override {
    return nx::err(vfs::file_error{vfs::io_error::NotFound, 0});
  }
  [[nodiscard]] vfs::io_result<void> list(vfs::path_view,
                                          const vfs::ListFn &) override {
    return nx::err(vfs::file_error{vfs::io_error::NotFound, 0});
  }
  [[nodiscard]] const char *name() const noexcept override { return "timed"; }

private:
  u64 m_owner = nx::this_thread::id();
};

struct Watch {
  scoped_vfs guard;
  TimedDevice *files = nx::allocate<TimedDevice>();
  nx::thread_pool workers{
      {.thread_count = 1, .name = "nx-test-scan", .blocking_threads = 2}};
  vfs::AsyncIoService io{workers};
  vfs::FileScan scan;
  vfs::SourceFile known{.path = nx::string("/a.nxb"), .mtime_ns = 5};

  Watch() { REQUIRE(vfs::mount("/", files, 0).valid()); }

  [[nodiscard]] std::optional<vfs::SourceFile> look() {
    return vfs::changed_source(&scan, "/a.nxb", "/a.json", known.path.view(),
                               known.mtime_ns);
  }

  /// Polls until a scan that started after now has answered.
  [[nodiscard]] std::optional<vfs::SourceFile> settled() {
    std::optional<vfs::SourceFile> found;
    const nx::timestamp deadline =
        nx::timestamp::now() + nx::duration::from_millis(10'000);
    for (u32 scans = 0; scans < 4u && nx::timestamp::now() < deadline;) {
      found = look();
      scan.start(io);
      ++scans;
      workers.wait_idle();
    }
    return found;
  }
};

} // namespace

TEST_CASE("file scan: an unchanged file is looked at by workers only") {
  Watch watch;
  watch.files->cooked = 5;
  CHECK(!watch.settled());
  CHECK(watch.files->own_looks == 0u);
}

TEST_CASE("file scan: a changed file is found, and named once it is known") {
  Watch watch;
  watch.files->cooked = 5;
  CHECK(!watch.settled());

  watch.files->cooked = 6;
  const std::optional<vfs::SourceFile> changed = watch.settled();
  REQUIRE(changed.has_value());
  CHECK(changed->path == "/a.nxb");
  CHECK(changed->mtime_ns == 6u);
  watch.known = *changed;
  CHECK(!watch.look());
}

TEST_CASE("file scan: the authored file answers once the cooked one is gone") {
  Watch watch;
  watch.files->authored = 7;
  const std::optional<vfs::SourceFile> changed = watch.settled();
  REQUIRE(changed.has_value());
  CHECK(changed->path == "/a.json");

  watch.files->authored = 0;
  CHECK(!watch.settled());
}

TEST_CASE("file scan: a change read since the scan looked is not one") {
  Watch watch;
  watch.files->cooked = 6;
  REQUIRE(watch.settled().has_value());
  watch.files->cooked = 5;
  CHECK(!watch.look());
}

TEST_CASE("file scan: without a scan the file is looked at there and then") {
  Watch watch;
  watch.files->cooked = 6;
  CHECK(vfs::changed_source(nullptr, "/a.nxb", "/a.json", "/a.nxb", 5));
  CHECK(!vfs::changed_source(nullptr, "/a.nxb", "/a.json", "/a.nxb", 6));
}

TEST_CASE("file scan: a path no longer asked for is forgotten") {
  Watch watch;
  watch.files->cooked = 5;
  (void)watch.scan.stat("/a.nxb");
  watch.scan.start(watch.io);
  watch.workers.wait_idle();
  CHECK(watch.scan.stat("/a.nxb").has_value());
  watch.scan.stop();
  CHECK(!watch.scan.stat("/a.nxb").has_value());
}
