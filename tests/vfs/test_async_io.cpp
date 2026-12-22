#include "framework/nxtest.h"

#include "core/foundation/threading/thread.h"
#include "core/foundation/threading/thread_pool.h"
#include "vfs_fixture.h"

#include "core/foundation/serialization/async_documents.h"
#include "core/foundation/strings/format.h"
#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/native_async_io.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {

// More blocking-service threads than any test asks to use, so each gets its
// requested concurrency.
nx::thread_pool &io_workers() {
  static nx::thread_pool pool(
      {.thread_count = 2, .name = "nx-test-io", .blocking_threads = 5});
  return pool;
}

} // namespace

TEST_CASE("async vfs: whole and range reads share one service") {
  vfs_fixture::scoped_vfs guard;
  nx::vfs::MemoryDevice *mem = nx::vfs::make_memory_device();
  mem->add("asset.bin", nx::blob<u8>({0, 1, 2, 3, 4, 5, 6, 7}));
  REQUIRE(nx::vfs::mount("/", mem).valid());

  nx::vfs::AsyncIoService io(io_workers(),
                             {.max_concurrent_requests = 2, .byte_limit = 16});
  auto whole = io.read("/asset.bin");
  auto range = io.read_range("/asset.bin", 2, 4);
  REQUIRE(whole.valid());
  REQUIRE(range.valid());
  auto whole_result = whole.get();
  auto range_result = range.get();
  REQUIRE(whole_result);
  REQUIRE(range_result);
  CHECK(whole_result->size() == 8u);
  REQUIRE(range_result->size() == 4u);
  CHECK((*range_result)[0] == 2u);
  CHECK((*range_result)[3] == 5u);

  const nx::vfs::AsyncIoStatistics stats = io.statistics();
  CHECK(stats.whole_reads == 1u);
  CHECK(stats.range_reads == 1u);
  CHECK(stats.bytes_read == 12u);
  CHECK(stats.workload.submitted == 2u);
  CHECK(stats.workload.completed == 2u);
  CHECK(stats.bytes_in_flight == 0u);
  CHECK(stats.peak_bytes_in_flight <= 16u);
}

TEST_CASE("async vfs: cancellation interrupts a byte-budget wait") {
  vfs_fixture::scoped_vfs guard;
  nx::vfs::AsyncIoService io(io_workers(),
                             {.max_concurrent_requests = 2, .byte_limit = 4});
  std::atomic<bool> first_reserved{false};
  std::atomic<bool> release_first{false};
  std::atomic<u64> retained_reservation{0};
  auto first =
      io.async({.priority = nx::task_priority::Normal, .reservation_bytes = 4},
               [&](nx::vfs::AsyncIoContext &context) {
                 context.reserve(2);
                 retained_reservation.store(io.statistics().bytes_in_flight,
                                            std::memory_order_release);
                 first_reserved.store(true, std::memory_order_release);
                 while (!release_first.load(std::memory_order_acquire)) {
                   context.throw_if_cancelled();
                   nx::this_thread::sleep_for(std::chrono::milliseconds(1));
                 }
               });
  REQUIRE(first.valid());
  while (!first_reserved.load(std::memory_order_acquire))
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(retained_reservation.load(std::memory_order_acquire) == 4u);

  nx::cancellation_source cancellation;
  auto waiting = io.async({.priority = nx::task_priority::Critical,
                           .cancellation = cancellation.token(),
                           .reservation_bytes = 4},
                          [](nx::vfs::AsyncIoContext &) {});
  REQUIRE(waiting.valid());
  // Cancelled once it waits for bytes, not before it starts.
  for (u32 attempt = 0;
       attempt != 1000u && io.statistics().workload.active < 2u; ++attempt)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  REQUIRE(io.statistics().workload.active == 2u);
  nx::this_thread::sleep_for(std::chrono::milliseconds(20));
  const auto cancelled_at = std::chrono::steady_clock::now();
  (void)cancellation.request_stop();
  // Frees the bytes later, so a waiter the cancellation failed to wake
  // fails the timing check below instead of hanging the test.
  nx::thread release_later([&] {
    nx::this_thread::sleep_for(std::chrono::seconds(2));
    release_first.store(true, std::memory_order_release);
  });
  CHECK_THROWS_AS(waiting.get(), nx::task_cancelled);
  CHECK(std::chrono::steady_clock::now() - cancelled_at <
        std::chrono::seconds(1));
  release_first.store(true, std::memory_order_release);
  release_later.join();
  first.get();

  const nx::vfs::AsyncIoStatistics stats = io.statistics();
  CHECK(stats.workload.completed == 2u);
  CHECK(stats.workload.cancelled == 1u);
  CHECK(stats.bytes_in_flight == 0u);
  CHECK(stats.peak_bytes_in_flight == 4u);
}

TEST_CASE("async vfs: a transferred reservation remains in the byte budget") {
  vfs_fixture::scoped_vfs guard;
  nx::vfs::AsyncIoService io(io_workers(),
                             {.max_concurrent_requests = 2, .byte_limit = 4});
  std::atomic<bool> second_started{false};

  auto first =
      io.async({.reservation_bytes = 4}, [](nx::vfs::AsyncIoContext &context) {
        return context.take_reservation();
      });
  REQUIRE(first.valid());
  nx::vfs::AsyncIoReservation retained = first.get();
  REQUIRE(retained.bytes() == 4u);
  CHECK(io.statistics().bytes_in_flight == 4u);

  auto second =
      io.async({.reservation_bytes = 4}, [&](nx::vfs::AsyncIoContext &) {
        second_started.store(true, std::memory_order_release);
      });
  REQUIRE(second.valid());
  for (u32 attempt = 0;
       attempt != 1000u && io.statistics().workload.active == 0u; ++attempt)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  REQUIRE(io.statistics().workload.active == 1u);
  CHECK_FALSE(second_started.load(std::memory_order_acquire));

  retained.reset();
  second.get();
  CHECK(second_started.load(std::memory_order_acquire));
  CHECK(io.statistics().bytes_in_flight == 0u);
}

TEST_CASE("async vfs: critical work overtakes queued background work") {
  vfs_fixture::scoped_vfs guard;
  nx::vfs::AsyncIoService io(io_workers(),
                             {.max_concurrent_requests = 1, .byte_limit = 4});
  std::atomic<bool> gate_started{false};
  std::atomic<bool> release_gate{false};
  std::atomic<u32> sequence{0};
  std::atomic<u32> background_order{0};
  std::atomic<u32> critical_order{0};

  auto gate = io.async({}, [&](nx::vfs::AsyncIoContext &context) {
    gate_started.store(true, std::memory_order_release);
    while (!release_gate.load(std::memory_order_acquire)) {
      context.throw_if_cancelled();
      nx::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  REQUIRE(gate.valid());
  while (!gate_started.load(std::memory_order_acquire))
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));

  auto background =
      io.async({.priority = nx::task_priority::Background},
               [&](nx::vfs::AsyncIoContext &) {
                 background_order.store(sequence.fetch_add(1),
                                        std::memory_order_release);
               });
  auto critical = io.async({.priority = nx::task_priority::Critical},
                           [&](nx::vfs::AsyncIoContext &) {
                             critical_order.store(sequence.fetch_add(1),
                                                  std::memory_order_release);
                           });
  REQUIRE(background.valid());
  REQUIRE(critical.valid());
  release_gate.store(true, std::memory_order_release);
  gate.get();
  critical.get();
  background.get();

  CHECK(critical_order.load(std::memory_order_acquire) == 0u);
  CHECK(background_order.load(std::memory_order_acquire) == 1u);
}

TEST_CASE("async vfs: host files use the native kernel backend") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_native");
  nx::vector<u8> source(1024u * 1024u);
  for (usize i = 0; i < source.size(); ++i)
    source[i] = nx::cast<u8>((i * 31u) & 0xffu);
  REQUIRE(nx::fs::file_write(dir.file("asset.bin").view(), source));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  nx::vfs::AsyncIoService io(io_workers(), {.max_concurrent_requests = 4,
                                            .byte_limit = 2u * 1024u * 1024u});
  auto whole = io.read("/asset.bin");
  auto range = io.read_range("/asset.bin", 37, 8193);
  REQUIRE(whole.valid());
  REQUIRE(range.valid());
  auto whole_result = whole.get();
  auto range_result = range.get();
  auto acquired = io.async({}, [](nx::vfs::AsyncIoContext &context) {
    return context.read("/asset.bin");
  });
  REQUIRE(acquired.valid());
  auto acquired_result = acquired.get();
  REQUIRE(whole_result);
  REQUIRE(range_result);
  REQUIRE(acquired_result);
  REQUIRE(whole_result->size() == source.size());
  CHECK(std::memcmp(whole_result->data(), source.data(), source.size()) == 0);
  REQUIRE(range_result->size() == 8193u);
  CHECK(std::memcmp(range_result->data(), source.data() + 37, 8193) == 0);
  REQUIRE(acquired_result->size() == source.size());
  CHECK(std::memcmp(acquired_result->data(), source.data(), source.size()) ==
        0);

  const nx::vfs::AsyncIoStatistics stats = io.statistics();
#if defined(NX_PLATFORM_WINDOWS)
  CHECK(stats.backend == nx::vfs::AsyncIoBackend::Iocp);
#elif defined(NX_PLATFORM_ANDROID)
  // Android application sandboxes may kill the process with SIGSYS instead of
  // returning an error from io_uring_setup. Never probe that Linux backend.
  CHECK(stats.backend == nx::vfs::AsyncIoBackend::Blocking);
#endif
  if (stats.backend == nx::vfs::AsyncIoBackend::Blocking) {
    CHECK(stats.fallback_reads == 3u);
  } else {
    CHECK(stats.native_reads == 3u);
    CHECK(stats.fallback_reads == 0u);
  }
  CHECK(stats.bytes_read == source.size() * 2u + 8193u);
}

TEST_CASE("async vfs: emulated storage gives bytes no faster than its speed") {
  using clock = std::chrono::steady_clock;
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_slow");
  const nx::vector<u8> source(100'000u, u8{7});
  REQUIRE(nx::fs::file_write(dir.file("asset.bin").view(), source));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());
  nx::vfs::AsyncIoService io(io_workers(), {.max_concurrent_requests = 4,
                                            .byte_limit = 4u * 1024u * 1024u});

  // One megabyte a second between them: four of 100 KB at once take 0.4 s.
  io.emulate_storage(nx::vfs::StorageSpeed::of(1.0, 0.0));
  CHECK(io.emulated_storage().bytes_per_second == 1'000'000u);
  const auto started = clock::now();
  auto first = io.read("/asset.bin");
  auto second = io.read_range("/asset.bin", 0, source.size());
  auto third = io.async({}, [](nx::vfs::AsyncIoContext &context) {
    return context.read("/asset.bin");
  });
  auto fourth = io.async({}, [&](nx::vfs::AsyncIoContext &context) {
    return context.read_range("/asset.bin", 0, source.size());
  });
  for (auto *const each : {&first, &second, &third, &fourth}) {
    REQUIRE(each->valid());
    const auto read = each->get();
    REQUIRE(read);
    CHECK(read->size() == source.size());
  }
  CHECK(clock::now() - started >= std::chrono::milliseconds(395));
  CHECK(io.statistics().native_reads == 0u);

  // A read held back ends at once when it is cancelled or the emulation ends.
  io.emulate_storage(nx::vfs::StorageSpeed::of(0.001, 0.0));
  auto held = io.read("/asset.bin");
  nx::cancellation_source cancel;
  auto dropped = io.read("/asset.bin", {.cancellation = cancel.token()});
  nx::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK_FALSE(held.ready());
  const auto cancelled = clock::now();
  cancel.request_stop();
  CHECK_THROWS(dropped.get());
  io.emulate_storage({});
  const auto released = held.get();
  REQUIRE(released);
  CHECK(released->size() == source.size());
  CHECK(clock::now() - cancelled < std::chrono::seconds(10));
}

TEST_CASE("async vfs: a storage speed keeps to figures it can hold") {
  const auto none = nx::vfs::StorageSpeed::of(0.0, -3.0);
  CHECK(none.bytes_per_second == 0u);
  CHECK(none.latency.count() == 0);
  const auto odd = nx::vfs::StorageSpeed::of(
      std::nan(""), std::numeric_limits<f64>::infinity());
  CHECK(odd.bytes_per_second == 0u);
  CHECK(odd.latency == std::chrono::seconds(1));
  CHECK(nx::vfs::StorageSpeed::of(1e-9, 0.0).bytes_per_second == 1u);
}

TEST_CASE("async vfs: a host file past Windows' MAX_PATH reads natively") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_long");
  nx::string deep = dir.str();
  for (u32 i = 0; i < 6; ++i)
    deep = nx::fs::path::join(
        deep.view(), nx::format("{}{}", i, nx::string(59, 'd')).view());
  REQUIRE(nx::fs::create_directories(deep.view()).has_value());
  const nx::vector<u8> source{1, 2, 3, 4, 5};
  REQUIRE(nx::fs::file_write(nx::fs::path::join(deep.view(), "a.bin").view(),
                             source));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  nx::vfs::AsyncIoService io(io_workers(), {.max_concurrent_requests = 1});
  nx::string path;
  for (u32 i = 0; i < 6; ++i)
    path += nx::format("/{}{}", i, nx::string(59, 'd'));
  path += "/a.bin";
  auto read = io.read(path.view());
  REQUIRE(read.valid());
  auto result = read.get();
  REQUIRE(result);
  REQUIRE(result->size() == source.size());
  CHECK(std::memcmp(result->data(), source.data(), source.size()) == 0);
#if defined(NX_PLATFORM_WINDOWS)
  CHECK(io.statistics().backend == nx::vfs::AsyncIoBackend::Iocp);
  CHECK(io.statistics().native_reads == 1u);
#endif
}

TEST_CASE("async vfs: provider shadowing is preserved by native routing") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_shadow");
  REQUIRE(nx::fs::file_write(dir.file("same.bin").view(),
                             vfs_fixture::bytes_of("host")));
  REQUIRE(
      nx::vfs::mount("/", nx::vfs::make_host_device(dir.view()), 0).valid());
  nx::vfs::MemoryDevice *memory = nx::vfs::make_memory_device();
  memory->add("same.bin", vfs_fixture::blob_of("memory"));
  REQUIRE(nx::vfs::mount("/", memory, 10).valid());

  nx::vfs::AsyncIoService io(io_workers());
  auto read = io.read("/same.bin");
  REQUIRE(read.valid());
  auto result = read.get();
  REQUIRE(result);
  REQUIRE(result->size() == 6u);
  CHECK(std::memcmp(result->data(), "memory", 6) == 0);
  CHECK(io.statistics().fallback_reads == 1u);
  CHECK(io.statistics().native_reads == 0u);
}

namespace {

bool wait_for_flag(const std::atomic<bool> &flag) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!flag.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    nx::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return true;
}

} // namespace

TEST_CASE("async vfs: a blocking request leaves the pool's worker free") {
  nx::thread_pool pool({.thread_count = 1, .blocking_threads = 2});
  nx::vfs::AsyncIoService io(pool, {.max_concurrent_requests = 1});
  std::atomic<bool> blocking{false};
  std::atomic<bool> released{false};
  std::atomic<bool> on_worker{true};
  auto request = io.async({}, [&](nx::vfs::AsyncIoContext &) {
    on_worker.store(pool.is_worker_thread());
    blocking.store(true, std::memory_order_release);
    return wait_for_flag(released);
  });
  REQUIRE(request.valid());
  REQUIRE(wait_for_flag(blocking));

  pool.submit([&] { released.store(true, std::memory_order_release); });
  CHECK(request.get());
  CHECK_FALSE(on_worker.load());
  io.shutdown();
}

TEST_CASE("async vfs: requests leave one blocking-service thread for others") {
  nx::thread_pool pool({.thread_count = 2, .blocking_threads = 2});
  nx::vfs::AsyncIoService io(pool, {.max_concurrent_requests = 4});
  CHECK(io.concurrency_limit() == 1u);

  std::atomic<bool> blocking{false};
  std::atomic<bool> released{false};
  std::atomic<bool> second_started{false};
  auto first = io.async({}, [&](nx::vfs::AsyncIoContext &) {
    blocking.store(true, std::memory_order_release);
    return wait_for_flag(released);
  });
  auto second = io.async({}, [&](nx::vfs::AsyncIoContext &) {
    second_started.store(true, std::memory_order_release);
  });
  REQUIRE(wait_for_flag(blocking));

  // A present would take this path; it must not wait behind the reads.
  nx::task_group other;
  pool.submit(other, [&] {
    nx::fiber::run_blocking(
        [&] { released.store(true, std::memory_order_release); });
  });
  other.wait();
  CHECK(first.get());
  second.get();
  CHECK(second_started.load());
  io.shutdown();
}

namespace {

struct submit_gate {
  std::atomic<bool> entered{false};
  std::atomic<bool> open{false};
  std::atomic<bool> shut{false};
  std::atomic<bool> submit_outlived_backend{false};
};

class gated_backend final : public nx::vfs::detail::NativeAsyncIo {
public:
  explicit gated_backend(submit_gate &gate) : m_gate(&gate) {}

  bool submit(
      nx::vfs::detail::NativeAsyncReadRequest,
      nx::vfs::detail::NativeAsyncReadCompletion completion) noexcept override {
    submit_gate *gate = m_gate;
    gate->entered.store(true);
    while (!gate->open.load())
      nx::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (gate->shut.load())
      gate->submit_outlived_backend.store(true);
    completion(nx::err(nx::fs::file_error{nx::fs::io_error::Interrupted, 0}), true);
    return true;
  }
  nx::vfs::AsyncIoBackend backend() const noexcept override {
    return nx::vfs::AsyncIoBackend::Iocp;
  }
  void shutdown() noexcept override { m_gate->shut.store(true); }

private:
  submit_gate *m_gate;
};

class held_backend final : public nx::vfs::detail::NativeAsyncIo {
public:
  bool submit(nx::vfs::detail::NativeAsyncReadRequest request,
              nx::vfs::detail::NativeAsyncReadCompletion completion) noexcept
      override {
    nx::scoped_lock lock(m_lock);
    const nx::string_view path = request.path.view();
    m_order.push_back(nx::string(path.substr(path.find_last_of("/\\") + 1)));
    m_held.push_back(std::move(completion));
    return true;
  }
  nx::vfs::AsyncIoBackend backend() const noexcept override {
    return nx::vfs::AsyncIoBackend::Iocp;
  }
  void shutdown() noexcept override {
    while (complete_oldest(true)) {
    }
  }

  nx::string order() {
    nx::scoped_lock lock(m_lock);
    nx::string joined;
    for (const nx::string &name : m_order)
      joined += nx::format("{} ", name);
    return joined;
  }
  bool complete_oldest(const bool cancelled = false) {
    nx::vfs::detail::NativeAsyncReadCompletion completion;
    {
      nx::scoped_lock lock(m_lock);
      if (m_held.empty())
        return false;
      completion = std::move(m_held.front());
      m_held.erase(m_held.begin());
    }
    if (cancelled)
      completion(nx::err(nx::fs::file_error{nx::fs::io_error::Interrupted, 0}),
                 true);
    else
      completion(nx::blob<u8>{}, false);
    return true;
  }

private:
  nx::mutex m_lock;
  nx::vector<nx::string> m_order;
  nx::vector<nx::vfs::detail::NativeAsyncReadCompletion> m_held;
};

} // namespace

TEST_CASE("async vfs: a native read too big for the free bytes holds back "
          "smaller and later ones") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_native_fair");
  REQUIRE(nx::fs::file_write(dir.file("a.bin").view(), nx::vector<u8>(60u)));
  REQUIRE(nx::fs::file_write(dir.file("b.bin").view(), nx::vector<u8>(80u)));
  REQUIRE(nx::fs::file_write(dir.file("c.bin").view(), nx::vector<u8>(30u)));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  auto owned = nx::make_unique<held_backend>();
  held_backend &backend = *owned;
  nx::vfs::AsyncIoService io(io_workers(),
                             {.max_concurrent_requests = 4, .byte_limit = 100},
                             std::move(owned));
  // The file is found on the I/O lane, so each read is queued in turn.
  const auto queued = [&](const u64 reads) {
    for (u32 i = 0; i < 5000 && io.statistics().native_reads < reads; ++i)
      nx::this_thread::sleep_for(std::chrono::milliseconds(1));
    return io.statistics().native_reads >= reads;
  };
  using nx::task_priority;
  auto a = io.read("/a.bin", {.priority = task_priority::Background});
  REQUIRE(queued(1));
  auto b = io.read("/b.bin", {.priority = task_priority::Critical});
  REQUIRE(queued(2));
  auto c = io.read("/c.bin", {.priority = task_priority::Background});
  REQUIRE(queued(3));
  CHECK(backend.order() == "a.bin ");

  REQUIRE(backend.complete_oldest());
  CHECK(backend.order() == "a.bin b.bin ");
  REQUIRE(backend.complete_oldest());
  CHECK(backend.order() == "a.bin b.bin c.bin ");
  REQUIRE(backend.complete_oldest());
  CHECK(a.get().has_value());
  CHECK(b.get().has_value());
  CHECK(c.get().has_value());
}

TEST_CASE("async vfs: shutdown waits for a native submit in progress") {
  using clock = std::chrono::steady_clock;
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_native_submit");
  REQUIRE(
      nx::fs::file_write(dir.file("a.bin").view(), nx::vector<u8>(16u, 1u)));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  submit_gate gate;
  nx::vfs::AsyncIoService io(io_workers(), {},
                             nx::make_unique<gated_backend>(gate));
  nx::thread reader([&] { (void)io.read("/a.bin"); });
  const auto deadline = clock::now() + std::chrono::seconds(5);
  while (!gate.entered.load() && clock::now() < deadline)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(gate.entered.load());

  nx::thread stopper([&] { io.shutdown(); });
  const auto grace = clock::now() + std::chrono::milliseconds(200);
  while (!gate.shut.load() && clock::now() < grace)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK_FALSE(gate.shut.load());

  gate.open.store(true);
  reader.join();
  stopper.join();
  CHECK(gate.shut.load());
  CHECK_FALSE(gate.submit_outlived_backend.load());
}

TEST_CASE("async vfs: a request past the limit is refused as busy, and one "
          "inside an admitted request is not") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_busy");
  const nx::vector<u8> source{1, 2, 3, 4, 5, 6, 7, 8};
  REQUIRE(nx::fs::file_write(dir.file("asset.bin").view(), source));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  nx::vfs::AsyncIoService io(io_workers(),
                             {.max_concurrent_requests = 1, .max_requests = 2});
  std::atomic<bool> started{false};
  std::atomic<bool> open{false};
  const auto held = [&](nx::vfs::AsyncIoContext &context) {
    started.store(true, std::memory_order_release);
    (void)wait_for_flag(open);
    return context.read_range("/asset.bin", 2, 4);
  };
  auto first = io.async({}, held);
  auto second = io.async({}, held);
  REQUIRE(first.valid());
  REQUIRE(second.valid());
  REQUIRE(wait_for_flag(started));

  const auto busy = [](auto refused) {
    REQUIRE(refused.valid());
    auto result = refused.get();
    REQUIRE_FALSE(result);
    CHECK(result.error().kind == nx::fs::io_error::Busy);
  };
  busy(io.read("/asset.bin"));
  busy(io.read_range("/asset.bin", 0, 4));
  busy(io.list("/"));
  busy(io.write("/out.bin", nx::blob<u8>({1})));
  busy(io.remove("/asset.bin"));
  CHECK_FALSE(io.async({}, [](nx::vfs::AsyncIoContext &) {}).valid());
  auto json = nx::json::load_document(io, "/asset.json");
  REQUIRE(json.valid());
  const nx::json::Loaded json_result = json.get();
  REQUIRE_FALSE(json_result);
  CHECK(json_result.error() == nx::json::DocumentError::Busy);
  auto ini = nx::ini::load(io, "/asset.ini");
  REQUIRE(ini.valid());
  auto ini_result = ini.get();
  REQUIRE_FALSE(ini_result);
  CHECK(ini_result.error().kind == nx::ini::LoadErrorKind::Busy);
  nx::vfs::AsyncIoStatistics stats = io.statistics();
  CHECK(stats.request_limit == 2u);
  CHECK(stats.requests == 2u);
  CHECK(stats.busy_refusals == 8u);

  open.store(true, std::memory_order_release);
  for (auto *one : {&first, &second}) {
    auto result = one->get();
    REQUIRE(result);
    REQUIRE(result->size() == 4u);
    CHECK((*result)[0] == 3u);
  }
  auto again = io.read("/asset.bin");
  REQUIRE(again.valid());
  auto result = again.get();
  REQUIRE(result);
  CHECK(result->size() == source.size());
  stats = io.statistics();
  CHECK(stats.requests == 0u);
  CHECK(stats.peak_requests == 2u);
  CHECK(nx::fs::exists(dir.file("asset.bin").view()));
}

TEST_CASE("async vfs: shutdown cancels queued requests and waits for them") {
  nx::thread_pool pool({.thread_count = 2, .blocking_threads = 2});
  nx::vfs::AsyncIoService io(pool, {.max_concurrent_requests = 1});
  std::atomic<bool> blocking{false};
  std::atomic<u32> ran{0};
  auto gate = io.async({}, [&](nx::vfs::AsyncIoContext &context) {
    blocking.store(true, std::memory_order_release);
    for (;;) {
      context.throw_if_cancelled();
      nx::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  nx::vector<nx::future<void>> queued;
  for (u32 i = 0; i < 8; ++i)
    queued.push_back(
        io.async({}, [&](nx::vfs::AsyncIoContext &) { ran.fetch_add(1); }));
  REQUIRE(wait_for_flag(blocking));

  io.shutdown();
  CHECK_FALSE(io.valid());
  CHECK(io.statistics().workload.active == 0u);
  CHECK(ran.load() == 0u);
  CHECK_THROWS_AS(gate.get(), nx::task_cancelled);
  for (nx::future<void> &one : queued)
    CHECK_THROWS_AS(one.get(), nx::task_cancelled);
  CHECK_FALSE(io.async({}, [](nx::vfs::AsyncIoContext &) {}).valid());
}

TEST_CASE("async vfs: a request waiting on a native read lets the next one "
          "run, then waits for its slot back") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_native_wait");
  const nx::vector<u8> source(64u * 1024u * 1024u, 7u);
  REQUIRE(nx::fs::file_write(dir.file("big.bin").view(), source));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  nx::thread_pool pool({.thread_count = 2, .blocking_threads = 2});
  nx::vfs::AsyncIoService io(pool,
                             {.max_concurrent_requests = 1, .byte_limit = 0});
  if (io.statistics().backend == nx::vfs::AsyncIoBackend::Blocking)
    SKIP("no native backend on this platform");

  using clock = std::chrono::steady_clock;
  std::atomic<i64> read_done{0};
  std::atomic<i64> other_started{0};
  std::atomic<bool> other_running{false};
  std::atomic<bool> overlapped{false};
  const auto now = [] { return clock::now().time_since_epoch().count(); };

  auto reader = io.async({}, [&](nx::vfs::AsyncIoContext &context) {
    auto bytes = context.read("/big.bin");
    overlapped.store(other_running.load());
    read_done.store(now());
    return bytes ? bytes->size() : usize{0};
  });
  // Holds its slot until the reader's read has completed, and a little
  // longer, so a reader that went on without its slot back would see it.
  auto other = io.async({}, [&](nx::vfs::AsyncIoContext &) {
    other_started.store(now());
    other_running.store(true);
    const auto deadline = clock::now() + std::chrono::seconds(5);
    while (io.statistics().bytes_read < source.size() &&
           clock::now() < deadline)
      nx::this_thread::sleep_for(std::chrono::microseconds(200));
    nx::this_thread::sleep_for(std::chrono::milliseconds(20));
    other_running.store(false);
  });
  REQUIRE(reader.valid());
  REQUIRE(other.valid());
  CHECK(reader.get() == source.size());
  other.get();

  CHECK(other_started.load() < read_done.load());
  CHECK_FALSE(overlapped.load());
  io.shutdown();
}

// With one slot: the reader holds bytes and gives its slot up for the kernel
// read; the second request takes it and waits for bytes. The reader then needs
// a slot back, so a budget wait that kept its slot would deadlock the two.
TEST_CASE("async vfs: a request waiting for bytes does not keep the slot the "
          "holder of those bytes needs") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_budget_slot");
  const nx::vector<u8> source(40u * 1024u * 1024u, 3u);
  REQUIRE(nx::fs::file_write(dir.file("big.bin").view(), source));
  REQUIRE(nx::vfs::mount("/", nx::vfs::make_host_device(dir.view())).valid());

  nx::thread_pool pool({.thread_count = 2, .blocking_threads = 2});
  nx::vfs::AsyncIoService io(
      pool, {.max_concurrent_requests = 1, .byte_limit = 64u * 1024u * 1024u});
  if (io.statistics().backend == nx::vfs::AsyncIoBackend::Blocking)
    SKIP("no native backend on this platform");

  auto reader = io.async({}, [](nx::vfs::AsyncIoContext &context) {
    auto bytes = context.read("/big.bin");
    return bytes ? bytes->size() : usize{0};
  });
  auto waiter = io.async({.reservation_bytes = 40u * 1024u * 1024u},
                         [](nx::vfs::AsyncIoContext &) { return true; });
  REQUIRE(reader.valid());
  REQUIRE(waiter.valid());

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((!reader.ready() || !waiter.ready()) &&
         std::chrono::steady_clock::now() < deadline)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  const bool finished = reader.ready() && waiter.ready();
  CHECK(finished);
  // A deadlock is broken by shutdown, which cancels the waiter.
  io.shutdown();
  if (finished) {
    CHECK(reader.get() == source.size());
    CHECK(waiter.get());
  }
}

// Two slots and four blocking-service threads, and the whole byte budget held
// outside the service: each request gives its slot up to wait for bytes but
// keeps its thread. Admitting another for every slot given up filled all four
// threads with waiting requests and admitted two more with no thread to run
// on; the one the bytes then went to waited for a slot those two held.
TEST_CASE("async vfs: requests waiting for their slot back leave a thread "
          "for each request admitted") {
  vfs_fixture::scoped_vfs guard;
  nx::thread_pool pool({.thread_count = 2, .blocking_threads = 4});
  nx::vfs::AsyncIoService io(pool,
                             {.max_concurrent_requests = 2, .byte_limit = 4});
  REQUIRE(io.concurrency_limit() == 2u);
  auto holder =
      io.async({.reservation_bytes = 4}, [](nx::vfs::AsyncIoContext &context) {
        return context.take_reservation();
      });
  REQUIRE(holder.valid());
  nx::vfs::AsyncIoReservation held = holder.get();
  REQUIRE(held.bytes() == 4u);

  constexpr u32 REQUESTS = 8;
  std::atomic<u32> ran{0};
  nx::vector<nx::future<void>> waiting;
  for (u32 i = 0; i < REQUESTS; ++i)
    waiting.push_back(
        io.async({.reservation_bytes = 4}, [&](nx::vfs::AsyncIoContext &) {
          ran.fetch_add(1, std::memory_order_relaxed);
        }));
  // Every blocking-service thread holds a request waiting for bytes.
  for (u32 attempt = 0;
       attempt != 2000u && io.statistics().workload.active < 4u; ++attempt)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  REQUIRE(io.statistics().workload.active == 4u);
  CHECK(ran.load() == 0u);

  held.reset();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  const auto all_ready = [&] {
    return std::all_of(waiting.begin(), waiting.end(),
                       [](const nx::future<void> &w) { return w.ready(); });
  };
  while (!all_ready() && std::chrono::steady_clock::now() < deadline)
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (!all_ready()) {
    // Neither shutdown nor the pool's destructor can end a deadlocked
    // service: they wait for requests that wait for each other.
    std::fprintf(stderr, "async vfs: requests deadlocked waiting for slots "
                         "and threads\n");
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
  }
  for (nx::future<void> &w : waiting)
    w.get();
  CHECK(ran.load() == REQUESTS);
  CHECK(io.statistics().bytes_in_flight == 0u);
  io.shutdown();
}

namespace {

thread_local bool t_requesting = false;

/// Has nothing, and counts the stats made on the requesting thread.
class RemoteLikeDevice final : public nx::vfs::Device {
public:
  explicit RemoteLikeDevice(std::atomic<u32> &on_caller)
      : m_on_caller(on_caller) {}

  nx::vfs::io_result<nx::blob<u8>> read(nx::vfs::path_view) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  nx::vfs::io_result<nx::vfs::stream_ptr> open(nx::vfs::path_view) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  nx::vfs::FileInfo stat(nx::vfs::path_view) override {
    if (t_requesting)
      m_on_caller.fetch_add(1);
    return {};
  }
  nx::vfs::io_result<void> list(nx::vfs::path_view,
                                const nx::vfs::ListFn &) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  [[nodiscard]] const char *name() const noexcept override {
    return "remote-like";
  }

private:
  std::atomic<u32> &m_on_caller;
};

} // namespace

TEST_CASE("async vfs: a device that may block is not asked on the caller's "
          "thread") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_remote_first");
  REQUIRE(nx::fs::file_write(dir.file("asset.bin").view(),
                             vfs_fixture::bytes_of("host")));
  REQUIRE(
      nx::vfs::mount("/", nx::vfs::make_host_device(dir.view()), 0).valid());
  std::atomic<u32> on_caller{0};
  REQUIRE(nx::vfs::mount("/", nx::allocate<RemoteLikeDevice>(on_caller), 10)
              .valid());

  nx::vfs::AsyncIoService io(io_workers());
  t_requesting = true;
  auto read = io.read("/asset.bin");
  t_requesting = false;
  CHECK(on_caller.load() == 0u);
  REQUIRE(read.valid());
  auto result = read.get();
  REQUIRE(result);
  CHECK(std::memcmp(result->data(), "host", 4) == 0);
}

namespace {

/// A host directory that counts the stats made on the requesting thread.
class CountingHostDevice final : public nx::vfs::Device {
public:
  CountingHostDevice(const nx::fs::path_view root, std::atomic<u32> &on_caller)
      : m_host(nx::vfs::make_host_device(root)), m_on_caller(on_caller) {}
  ~CountingHostDevice() override { nx::release(m_host); }

  nx::vfs::io_result<nx::blob<u8>> read(const nx::vfs::path_view rel) override {
    return m_host->read(rel);
  }
  nx::vfs::io_result<nx::vfs::stream_ptr>
  open(const nx::vfs::path_view rel) override {
    return m_host->open(rel);
  }
  nx::vfs::FileInfo stat(const nx::vfs::path_view rel) override {
    if (t_requesting)
      m_on_caller.fetch_add(1);
    return m_host->stat(rel);
  }
  nx::vfs::io_result<void> list(const nx::vfs::path_view rel,
                                const nx::vfs::ListFn &fn) override {
    return m_host->list(rel, fn);
  }
  [[nodiscard]] bool native_read_path(const nx::vfs::path_view rel,
                                      nx::string &out) const override {
    return m_host->native_read_path(rel, out);
  }
  [[nodiscard]] const char *name() const noexcept override {
    return "counting-host";
  }

private:
  nx::vfs::Device *m_host;
  std::atomic<u32> &m_on_caller;
};

} // namespace

TEST_CASE("async vfs: a native read finds its file off the caller's thread") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_native_stat");
  REQUIRE(nx::fs::file_write(dir.file("asset.bin").view(),
                             vfs_fixture::bytes_of("host bytes")));
  std::atomic<u32> on_caller{0};
  REQUIRE(nx::vfs::mount(
              "/", nx::allocate<CountingHostDevice>(dir.view(), on_caller))
              .valid());

  nx::vfs::AsyncIoService io(io_workers());
  t_requesting = true;
  auto whole = io.read("/asset.bin");
  auto range = io.read_range("/asset.bin", 5, 5);
  auto missing = io.read("/absent.bin");
  t_requesting = false;
  CHECK(on_caller.load() == 0u);

  REQUIRE(whole.valid());
  auto bytes = whole.get();
  REQUIRE(bytes);
  CHECK(std::memcmp(bytes->data(), "host bytes", 10) == 0);
  REQUIRE(range.valid());
  auto part = range.get();
  REQUIRE(part);
  CHECK(std::memcmp(part->data(), "bytes", 5) == 0);
  REQUIRE(missing.valid());
  CHECK_FALSE(missing.get());
  if (io.statistics().backend != nx::vfs::AsyncIoBackend::Blocking)
    CHECK(io.statistics().native_reads == 2u);
}

namespace {

/// Gives three bytes, then fails, as a dropped connection would.
class FailingStream final : public nx::fs::stream {
public:
  explicit FailingStream(const bool known_size) : m_known_size(known_size) {}

  usize read(void *dst, const usize bytes) override {
    if (m_cursor >= 3) {
      m_failed = true;
      return 0;
    }
    const usize n = nx::min<usize>(bytes, 3 - m_cursor);
    std::memset(dst, 'x', n);
    m_cursor += n;
    return n;
  }
  bool seek(const i64 offset, nx::fs::seek_origin) override {
    m_cursor = nx::cast<usize>(offset);
    return true;
  }
  [[nodiscard]] i64 tell() const override { return nx::cast<i64>(m_cursor); }
  [[nodiscard]] i64 size() const override { return m_known_size ? 8 : -1; }
  [[nodiscard]] bool eof() const override { return false; }
  [[nodiscard]] nx::fs::io_result<void> status() const override {
    if (m_failed)
      return nx::err(nx::fs::file_error{nx::fs::io_error::ReadFailed, 42});
    return {};
  }

private:
  bool m_known_size;
  usize m_cursor = 0;
  bool m_failed = false;
};

class FailingDevice final : public nx::vfs::Device {
public:
  explicit FailingDevice(const bool known_size) : m_known_size(known_size) {}

  nx::vfs::io_result<nx::blob<u8>> read(nx::vfs::path_view) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  nx::vfs::io_result<nx::vfs::stream_ptr> open(nx::vfs::path_view) override {
    return nx::vfs::stream_ptr(nx::allocate<FailingStream>(m_known_size));
  }
  nx::vfs::FileInfo stat(nx::vfs::path_view) override {
    nx::vfs::FileInfo info;
    info.exists = true;
    return info;
  }
  nx::vfs::io_result<void> list(nx::vfs::path_view,
                                const nx::vfs::ListFn &) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  [[nodiscard]] const char *name() const noexcept override { return "failing"; }

private:
  bool m_known_size;
};

}

TEST_CASE("async vfs: a stream that fails part way fails the read") {
  for (const bool known_size : {false, true}) {
    vfs_fixture::scoped_vfs guard;
    REQUIRE(nx::vfs::mount("/", nx::allocate<FailingDevice>(known_size), 0)
                .valid());
    nx::vfs::AsyncIoService io(io_workers());
    auto read = io.read("/broken.bin");
    REQUIRE(read.valid());
    const auto result = read.get();
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().kind == nx::fs::io_error::ReadFailed);
    CHECK(result.error().native == 42);
  }
}

namespace {

/// Writable; records each write and removal as "w:<path>:<bytes>" or
/// "r:<path>", and holds the first write of "gated.bin" until released.
class GatedDevice final : public nx::vfs::Device {
public:
  nx::vfs::io_result<nx::blob<u8>> read(nx::vfs::path_view) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  nx::vfs::io_result<nx::vfs::stream_ptr> open(nx::vfs::path_view) override {
    return nx::err(nx::vfs::file_error{nx::vfs::io_error::NotFound, 0});
  }
  nx::vfs::FileInfo stat(nx::vfs::path_view) override { return {}; }
  nx::vfs::io_result<void> list(nx::vfs::path_view,
                                const nx::vfs::ListFn &) override {
    return {};
  }
  [[nodiscard]] bool writable() const noexcept override { return true; }
  nx::vfs::io_result<void> write(const nx::vfs::path_view rel,
                                 const std::span<const u8> data) override {
    if (rel.native() == "gated.bin" && !held.exchange(true)) {
      holding.store(true, std::memory_order_release);
      (void)wait_for_flag(release);
    }
    record(
        nx::format("w:{}:{}", rel.native(),
                   nx::string_view(reinterpret_cast<const char *>(data.data()),
                                   data.size())));
    return {};
  }
  nx::vfs::io_result<void> remove(const nx::vfs::path_view rel) override {
    record(nx::format("r:{}", rel.native()));
    return {};
  }
  [[nodiscard]] const char *name() const noexcept override { return "gated"; }

  [[nodiscard]] nx::vector<nx::string> log() {
    nx::scoped_lock lock(m_lock);
    return m_log;
  }

  std::atomic<bool> held{false};
  std::atomic<bool> holding{false};
  std::atomic<bool> release{false};

private:
  void record(nx::string entry) {
    nx::scoped_lock lock(m_lock);
    m_log.push_back(std::move(entry));
  }

  nx::mutex m_lock;
  nx::vector<nx::string> m_log;
};

[[nodiscard]] nx::blob<u8> text(const nx::string_view value) {
  return nx::blob<u8>(std::span<const u8>(
      reinterpret_cast<const u8 *>(value.data()), value.size()));
}

[[nodiscard]] usize count(const nx::vector<nx::string> &log,
                          const nx::string_view entry) {
  return nx::cast<usize>(std::count(log.begin(), log.end(), entry));
}

} // namespace

TEST_CASE("async vfs: writes and removals of one path run in the order asked, "
          "other paths' alongside") {
  vfs_fixture::scoped_vfs guard;
  GatedDevice *const device = nx::allocate<GatedDevice>();
  REQUIRE(nx::vfs::mount("/save", device).valid());
  nx::vfs::AsyncIoService io(io_workers(), {.max_concurrent_requests = 3});

  auto first = io.write("/save/gated.bin", text("1"));
  REQUIRE(wait_for_flag(device->holding));
  auto second = io.write("/save/gated.bin", text("2"),
                         {.priority = nx::task_priority::Critical});
  auto removal = io.remove("/save/gated.bin");
  auto third = io.write("/save/gated.bin", text("3"));
  auto other = io.write("/save/other.bin", text("x"));
  REQUIRE(other.valid());
  CHECK(other.get());
  // Nothing behind the held write has run, though slots were free.
  CHECK(device->log() == nx::vector<nx::string>{"w:other.bin:x"});

  device->release.store(true, std::memory_order_release);
  CHECK(first.get());
  CHECK(second.get());
  CHECK(removal.get());
  CHECK(third.get());
  CHECK(device->log() == nx::vector<nx::string>{
                             "w:other.bin:x", "w:gated.bin:1", "w:gated.bin:2",
                             "r:gated.bin", "w:gated.bin:3"});
  const nx::vfs::AsyncIoStatistics stats = io.statistics();
  CHECK(stats.writes == 4u);
  CHECK(stats.bytes_written == 4u);
  CHECK(stats.removals == 1u);
}

TEST_CASE("async vfs: two spellings of one path are ordered as one") {
  vfs_fixture::scoped_vfs guard;
  GatedDevice *const device = nx::allocate<GatedDevice>();
  REQUIRE(nx::vfs::mount("/save", device).valid());
  nx::vfs::AsyncIoService io(io_workers(), {.max_concurrent_requests = 3});

  auto first = io.write("/save/gated.bin", text("1"));
  REQUIRE(wait_for_flag(device->holding));
  auto second = io.write("/save//./gated.bin", text("2"));
  auto other = io.write("/save/other.bin", text("x"));
  CHECK(other.get());
  CHECK(device->log() == nx::vector<nx::string>{"w:other.bin:x"});

  device->release.store(true, std::memory_order_release);
  CHECK(first.get());
  CHECK(second.get());
  CHECK(device->log() == nx::vector<nx::string>{"w:other.bin:x",
                                                "w:gated.bin:1",
                                                "w:gated.bin:2"});
}

TEST_CASE("async vfs: a write to a host mount replaces the file whole and a "
          "listing sees it") {
  vfs_fixture::scoped_vfs guard;
  vfs_fixture::temp_dir dir("async_write");
  REQUIRE(nx::vfs::mount("/data", nx::vfs::make_host_device(dir.view()), 0)
              .valid());
  nx::vfs::AsyncIoService io(io_workers());

  CHECK(io.write("/data/region/r.0.0.bin", text("first version")).get());
  CHECK(io.write("/data/region/r.0.0.bin", text("second")).get());
  auto read = io.read("/data/region/r.0.0.bin").get();
  REQUIRE(read);
  CHECK(nx::string_view(reinterpret_cast<const char *>(read->data()),
                        read->size()) == "second");
  auto listed = io.list("/data/region").get();
  REQUIRE(listed);
  REQUIRE(listed->size() == 1u);
  CHECK((*listed)[0].name == "r.0.0.bin");
  CHECK((*listed)[0].info.size == 6u);

  CHECK(io.remove("/data/region/r.0.0.bin").get());
  CHECK_FALSE(nx::vfs::exists("/data/region/r.0.0.bin"));
  CHECK_FALSE(io.write("/elsewhere/x.bin", text("x")).get());
}

TEST_CASE("async vfs: shutdown runs the writes asked for before it, but not "
          "one cancelled before it started") {
  vfs_fixture::scoped_vfs guard;
  GatedDevice *const device = nx::allocate<GatedDevice>();
  REQUIRE(nx::vfs::mount("/save", device).valid());
  nx::thread_pool pool({.thread_count = 2, .blocking_threads = 3});
  nx::vfs::AsyncIoService io(pool, {.max_concurrent_requests = 1});

  auto held = io.write("/save/gated.bin", text("1"));
  REQUIRE(wait_for_flag(device->holding));
  nx::cancellation_source cancellation;
  auto cancelled = io.write("/save/gated.bin", text("2"),
                            {.cancellation = cancellation.token()});
  auto queued = io.write("/save/gated.bin", text("3"));
  auto elsewhere = io.write("/save/queued.bin", text("q"));
  (void)cancellation.request_stop();
  pool.submit([&] {
    nx::this_thread::sleep_for(std::chrono::milliseconds(20));
    device->release.store(true, std::memory_order_release);
  });

  io.shutdown();
  CHECK(held.get());
  CHECK_THROWS_AS(cancelled.get(), nx::task_cancelled);
  CHECK(queued.get());
  CHECK(elsewhere.get());
  const nx::vector<nx::string> log = device->log();
  CHECK(count(log, "w:gated.bin:2") == 0u);
  CHECK(count(log, "w:gated.bin:3") == 1u);
  CHECK(count(log, "w:queued.bin:q") == 1u);
  CHECK_FALSE(io.write("/save/late.bin", text("l")).valid());
}
