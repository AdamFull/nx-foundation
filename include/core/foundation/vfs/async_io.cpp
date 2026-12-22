#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/native_async_io.h"
#include "core/foundation/vfs/vfs_internal.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <limits>
#include <optional>

namespace nx::vfs {
namespace {

constexpr usize READ_CHUNK = 256u * 1024u;

[[nodiscard]] io_result<nx::blob<u8>> read_exact(AsyncIoContext &context,
                                                 stream_ptr stream,
                                                 const u64 offset,
                                                 const u64 size) {
  if (!stream || size > std::numeric_limits<usize>::max() ||
      offset > nx::cast<u64>(std::numeric_limits<i64>::max()) ||
      !stream->seek(nx::cast<i64>(offset), nx::fs::seek_origin::begin))
    return err(file_error{io_error::InvalidArgument, 0});

  context.reserve(size);
  nx::blob<u8> bytes(nx::cast<usize>(size));
  usize read = 0;
  while (read < bytes.size()) {
    context.throw_if_cancelled();
    const usize requested = nx::min(READ_CHUNK, bytes.size() - read);
    const usize received = stream->read(bytes.data() + read, requested);
    if (received == 0) {
      if (auto status = stream->status(); !status)
        return err(status.error());
      return err(file_error{io_error::ReadFailed, 0});
    }
    read += received;
  }
  context.throw_if_cancelled();
  return bytes;
}

} // namespace

struct AsyncIoService::BudgetWaiter {
  fiber::counter pending{1};
  std::atomic<bool> woken{false};

  // Released bytes and cancellation may both wake the same waiter.
  void wake() noexcept {
    if (!woken.exchange(true, std::memory_order_acq_rel))
      pending.decrement();
  }
};

struct AsyncIoService::NativeRequest {
  NativeRequest(completion_source<io_result<nx::blob<u8>>> &&source,
                nx::string native_path, const u64 read_offset,
                const u64 read_size, AsyncIoRequest io_request,
                const bool is_own_request) noexcept
      : completion(std::move(source)), path(std::move(native_path)),
        offset(read_offset), size(read_size),
        cancellation(std::move(io_request.cancellation)),
        priority(io_request.priority), own_request(is_own_request) {}

  completion_source<io_result<nx::blob<u8>>> completion;
  nx::string path;
  u64 offset = 0;
  u64 size = 0;
  cancellation_token cancellation;
  task_priority priority = task_priority::Normal;
  workload_ticket ticket;
  u64 started_at_ns = 0;
  u64 charged = 0;
  /// Not part of a context's request: it charges the byte budget and gives
  /// back its place among max_requests when it completes.
  bool own_request = true;
};

void AsyncIoReservation::reset() noexcept {
  if (m_service != nullptr && m_bytes != 0)
    m_service->release_bytes(m_bytes);
  m_service = nullptr;
  m_bytes = 0;
}

AsyncIoContext::AsyncIoContext(AsyncIoService &service,
                               const task_priority priority,
                               cancellation_token cancellation) noexcept
    : m_service(service), m_priority(priority),
      m_cancellation(std::move(cancellation)) {}

AsyncIoContext::~AsyncIoContext() {
  if (m_charged != 0)
    m_service.release_bytes(m_charged);
}

void AsyncIoContext::throw_if_cancelled() const {
  m_cancellation.throw_if_requested();
  m_service.throw_if_stopping();
}

FileInfo AsyncIoContext::stat(const path_view path) const {
  throw_if_cancelled();
  const FileInfo info = vfs::stat(path);
  throw_if_cancelled();
  return info;
}

io_result<stream_ptr> AsyncIoContext::open(const path_view path) const {
  throw_if_cancelled();
  auto result = vfs::open(path);
  throw_if_cancelled();
  return result;
}

void AsyncIoContext::reserve(const u64 bytes) {
  throw_if_cancelled();
  if (bytes <= m_reservation)
    return;
  // Reacquire the larger reservation as one unit. Incremental acquisition can
  // deadlock when several operations hold partial budgets and all try to grow.
  if (m_charged != 0) {
    m_service.release_bytes(m_charged);
    m_charged = 0;
  }
  m_reservation = 0;
  m_charged = m_service.acquire_bytes(bytes, m_cancellation);
  m_reservation = bytes;
}

AsyncIoReservation AsyncIoContext::take_reservation() noexcept {
  AsyncIoReservation held(m_service, m_charged);
  m_charged = 0;
  m_reservation = 0;
  return held;
}

void AsyncIoContext::record_range_read(const u64 bytes) noexcept {
  m_service.m_range_reads.fetch_add(1, std::memory_order_relaxed);
  m_service.m_fallback_reads.fetch_add(1, std::memory_order_relaxed);
  m_service.m_bytes_read.fetch_add(bytes, std::memory_order_relaxed);
  m_service.hold_back(bytes, m_cancellation);
}

// A native read needs no thread while the kernel runs it, so the request gives
// its slot to the next one meanwhile. It takes a slot back before going on,
// outside any catch block: waiting inside one could resume this fiber on
// another thread in the middle of the exception.
io_result<nx::blob<u8>>
AsyncIoContext::wait_native(future<io_result<nx::blob<u8>>> &pending) {
  m_service.release_admission();
  std::optional<io_result<nx::blob<u8>>> result;
  std::exception_ptr error;
  try {
    result.emplace(pending.get());
  } catch (...) {
    error = std::current_exception();
  }
  m_service.reacquire_admission();
  if (error)
    std::rethrow_exception(error);
  return std::move(*result);
}

io_result<nx::blob<u8>> AsyncIoContext::read(const path_view path,
                                             const u64 max_bytes) {
  detail::NativeReadFile native;
  if (m_service.reads_natively() && detail::resolve_native_read(path, native) &&
      native.info.size <= std::numeric_limits<usize>::max() &&
      (max_bytes == 0 || native.info.size <= max_bytes)) {
    reserve(native.info.size);
    completion_source<io_result<nx::blob<u8>>> completion;
    auto pending = completion.get_future();
    if (!pending.valid())
      return err(file_error{io_error::ReadFailed, 0});
    m_service.enqueue_native(
        std::move(native.path), 0, native.info.size,
        {.priority = m_priority, .cancellation = m_cancellation}, true, false,
        std::move(completion));
    return wait_native(pending);
  }

  m_service.m_whole_reads.fetch_add(1, std::memory_order_relaxed);
  m_service.m_fallback_reads.fetch_add(1, std::memory_order_relaxed);
  auto opened = open(path);
  if (!opened)
    return err(opened.error());
  stream_ptr stream = std::move(opened.value());
  const i64 length = stream->size();
  throw_if_cancelled();
  if (length >= 0) {
    const u64 size = nx::cast<u64>(length);
    if (size > std::numeric_limits<usize>::max() ||
        (max_bytes != 0 && size > max_bytes))
      return err(file_error{io_error::FileTooLarge, 0});
    auto result = read_exact(*this, std::move(stream), 0, size);
    if (result) {
      m_service.m_bytes_read.fetch_add(size, std::memory_order_relaxed);
      m_service.hold_back(size, m_cancellation);
      throw_if_cancelled();
    }
    return result;
  }

  // Unknown-length streams receive the entire service budget exclusively.
  // The max_bytes option remains the hard allocation bound when supplied.
  reserve(m_service.m_byte_limit);
  nx::vector<u8> bytes;
  nx::blob<u8> chunk(READ_CHUNK);
  for (;;) {
    throw_if_cancelled();
    const usize received = stream->read(chunk.data(), chunk.size());
    if (received == 0) {
      if (auto status = stream->status(); !status)
        return err(status.error());
      break;
    }
    if (max_bytes != 0 &&
        (received > max_bytes || bytes.size() > max_bytes - received))
      return err(file_error{io_error::FileTooLarge, 0});
    bytes.insert(bytes.end(), chunk.data(), chunk.data() + received);
  }
  throw_if_cancelled();
  m_service.m_bytes_read.fetch_add(bytes.size(), std::memory_order_relaxed);
  m_service.hold_back(bytes.size(), m_cancellation);
  throw_if_cancelled();
  return nx::blob<u8>(bytes.begin(), bytes.end());
}

io_result<nx::blob<u8>> AsyncIoContext::read_range(const path_view path,
                                                   const u64 offset,
                                                   const u64 size) {
  detail::NativeReadFile native;
  if (m_service.reads_natively() && detail::resolve_native_read(path, native) &&
      offset <= native.info.size && size <= native.info.size - offset &&
      size <= std::numeric_limits<usize>::max()) {
    reserve(size);
    completion_source<io_result<nx::blob<u8>>> completion;
    auto pending = completion.get_future();
    if (!pending.valid())
      return err(file_error{io_error::ReadFailed, 0});
    m_service.enqueue_native(
        std::move(native.path), offset, size,
        {.priority = m_priority, .cancellation = m_cancellation}, false, false,
        std::move(completion));
    return wait_native(pending);
  }

  m_service.m_range_reads.fetch_add(1, std::memory_order_relaxed);
  m_service.m_fallback_reads.fetch_add(1, std::memory_order_relaxed);
  auto opened = open(path);
  if (!opened)
    return err(opened.error());
  stream_ptr stream = std::move(opened.value());
  const i64 length = stream->size();
  throw_if_cancelled();
  if (length >= 0 &&
      (offset > nx::cast<u64>(length) || size > nx::cast<u64>(length) - offset))
    return err(file_error{io_error::InvalidArgument, 0});
  auto result = read_exact(*this, std::move(stream), offset, size);
  if (result) {
    m_service.m_bytes_read.fetch_add(size, std::memory_order_relaxed);
    m_service.hold_back(size, m_cancellation);
    throw_if_cancelled();
  }
  return result;
}

AsyncIoService::AsyncIoService(thread_pool &workers,
                               const AsyncIoConfig &config)
    : AsyncIoService(workers, config,
                     config.enable_native_backend
                         ? detail::make_native_async_io(config.thread_name)
                         : nullptr) {}

AsyncIoService::AsyncIoService(thread_pool &workers,
                               const AsyncIoConfig &config,
                               nx::unique_ptr<detail::NativeAsyncIo> native)
    : m_workers(&workers), m_native(std::move(native)),
      m_byte_limit(config.byte_limit),
      m_request_limit(nx::max(1u, config.max_requests)),
      m_native_limit(nx::max(1u, config.max_concurrent_requests)) {
  const u32 blocking = workers.blocking_thread_count();
  m_fallback_limit = nx::max(1u, config.max_concurrent_requests);
  if (blocking > 1)
    m_fallback_limit = nx::min(m_fallback_limit, blocking - 1);
  m_thread_bound = blocking == 0 ? std::numeric_limits<u32>::max() : blocking;
}

AsyncIoService::~AsyncIoService() { shutdown(); }

future<io_result<nx::blob<u8>>> AsyncIoService::read(const path_view path,
                                                     AsyncIoRequest request,
                                                     const u64 max_bytes) {
  if (m_native)
    return read_native_first(nx::string(path.native()), 0, 0, max_bytes, true,
                             std::move(request));
  return async(std::move(request), [path = nx::string(path.native()),
                                    max_bytes](AsyncIoContext &context) {
    return context.read(path.view(), max_bytes);
  });
}

future<io_result<nx::blob<u8>>>
AsyncIoService::read_range(const path_view path, const u64 offset,
                           const u64 size, AsyncIoRequest request) {
  request.reservation_bytes = size;
  if (m_native)
    return read_native_first(nx::string(path.native()), offset, size, 0, false,
                             std::move(request));
  return async(std::move(request), [path = nx::string(path.native()), offset,
                                    size](AsyncIoContext &context) {
    return context.read_range(path.view(), offset, size);
  });
}

future<io_result<void>> AsyncIoService::write(const path_view path,
                                              nx::blob<u8> bytes,
                                              AsyncIoRequest request) {
  return submit_change(
      path, std::move(request),
      [this, bytes = std::move(bytes)](const path_view at) {
        io_result<void> written =
            vfs::write(at, std::span<const u8>(bytes.data(), bytes.size()));
        if (written) {
          m_writes.fetch_add(1, std::memory_order_relaxed);
          m_bytes_written.fetch_add(bytes.size(), std::memory_order_relaxed);
        }
        return written;
      });
}

future<io_result<void>> AsyncIoService::remove(const path_view path,
                                               AsyncIoRequest request) {
  return submit_change(path, std::move(request), [this](const path_view at) {
    io_result<void> removed = vfs::remove(at);
    if (removed)
      m_removals.fetch_add(1, std::memory_order_relaxed);
    return removed;
  });
}

// Finding the file stats it, which may block, so it is done on the I/O lane
// rather than on the caller's thread; the read itself then needs no thread.
future<io_result<nx::blob<u8>>> AsyncIoService::read_native_first(
    nx::string path, const u64 offset, const u64 size, const u64 max_bytes,
    const bool whole_read, AsyncIoRequest request) {
  using R = io_result<nx::blob<u8>>;
  if (m_workers == nullptr || m_stopping.load(std::memory_order_acquire))
    return {};
  if (!admit_request())
    return refuse_busy<R>();
  completion_source<R> source(m_workers);
  future<R> result = source.get_future();
  if (!result.valid()) {
    release_request();
    return {};
  }
  const task_priority priority = request.priority;
  nx::detail::task_fn job{[this, source = std::move(source),
                           path = std::move(path), offset, size, max_bytes,
                           whole_read, request = std::move(request)]() mutable {
    if (m_stopping.load(std::memory_order_acquire)) {
      release_request();
      source.set_cancelled();
      return;
    }
    detail::NativeReadFile native;
    bool resolved = false;
    fiber::run_blocking([&] {
      try {
        resolved = detail::resolve_native_read(path.view(), native);
      } catch (...) {
        resolved = false;
      }
    });
    const u64 file_size = native.info.size;
    const bool fits = whole_read
                          ? file_size <= std::numeric_limits<usize>::max() &&
                                (max_bytes == 0 || file_size <= max_bytes)
                          : offset <= file_size && size <= file_size - offset &&
                                size <= std::numeric_limits<usize>::max();
    if (resolved && fits && reads_natively()) {
      enqueue_native(std::move(native.path), whole_read ? 0 : offset,
                     whole_read ? file_size : size, std::move(request),
                     whole_read, true, std::move(source));
      return;
    }
    auto operation = [&](AsyncIoContext &context) {
      return whole_read ? context.read(path.view(), max_bytes)
                        : context.read_range(path.view(), offset, size);
    };
    run_admitted(source, m_workload.submit(), request.priority,
                 request.cancellation, request.reservation_bytes, operation);
  }};
  if (!job) {
    release_request();
    return {};
  }
  enqueue_fallback(priority, std::move(job));
  return result;
}

future<io_result<nx::vector<DirEntry>>>
AsyncIoService::list(const path_view path, AsyncIoRequest request) {
  return async(std::move(request),
               [path = nx::string(path.native())](AsyncIoContext &) {
                 return vfs::list(path_view(path.view()));
               });
}

// Not async(): a change does not see the service stopping, so one asked for
// before shutdown is not lost, and it does not wait for read bytes, since
// the caller holds them already.
future<io_result<void>> AsyncIoService::submit_change(const path_view path,
                                                      AsyncIoRequest request,
                                                      ChangeFn change) {
  if (m_workers == nullptr || m_stopping.load(std::memory_order_acquire))
    return {};
  if (!admit_request())
    return refuse_busy<io_result<void>>();
  completion_source<io_result<void>> source(m_workers);
  future<io_result<void>> result = source.get_future();
  if (!result.valid()) {
    release_request();
    return {};
  }
  const workload_ticket ticket = m_workload.submit();
  // Changes are ordered per file, so every spelling of one shares a key.
  nx::string asked(path.native());
  nx::string key = detail::canon_vpath(path);
  if (key.empty())
    key = asked;
  nx::detail::task_fn job{[this, source = std::move(source), ticket, key,
                           asked = std::move(asked),
                           cancellation = std::move(request.cancellation),
                           change = std::move(change)]() mutable {
    fiber::run_blocking([&] {
      bool held = true;
      const auto release = [&] {
        if (std::exchange(held, false))
          release_request();
      };
      try {
        io_result<void> outcome =
            measure_workload(m_workload, ticket, cancellation,
                             [&] { return change(path_view(asked.view())); });
        release();
        source.set_value(std::move(outcome));
      } catch (const task_cancelled &) {
        release();
        source.set_cancelled();
      } catch (...) {
        release();
        source.set_exception(std::current_exception());
      }
    });
    finish_change(key.view());
  }};
  if (!job) {
    m_workload.reject(ticket);
    release_request();
    return {};
  }
  {
    nx::scoped_lock lock(m_budget_lock);
    const auto [queued, first] = m_changes.try_emplace(std::move(key));
    if (!first) {
      queued->second.push_back(
          {.priority = request.priority, .job = std::move(job)});
      return result;
    }
  }
  enqueue_fallback(request.priority, std::move(job));
  return result;
}

void AsyncIoService::finish_change(const nx::string_view path) noexcept {
  PendingChange next;
  {
    nx::scoped_lock lock(m_budget_lock);
    const auto found = m_changes.find(path);
    if (found == m_changes.end())
      return;
    if (found->second.empty()) {
      m_changes.erase(found);
      return;
    }
    next = std::move(found->second.front());
    found->second.erase(found->second.begin());
  }
  enqueue_fallback(next.priority, std::move(next.job));
}

void AsyncIoService::enqueue_native(
    nx::string path, const u64 offset, const u64 size, AsyncIoRequest request,
    const bool whole_read, const bool own_request,
    completion_source<io_result<nx::blob<u8>>> completion) {
  if (!completion.valid()) {
    if (own_request)
      release_request();
    return;
  }
  if (!m_workers || !m_native || m_stopping.load(std::memory_order_acquire)) {
    if (own_request)
      release_request();
    completion.set_cancelled();
    return;
  }

  // Not moved from unless the allocation succeeds.
  NativeRequest *pending = nx::allocate<NativeRequest>(
      std::move(completion), std::move(path), offset, size, std::move(request),
      own_request);
  if (pending == nullptr) {
    if (own_request)
      release_request();
    completion.set_value(err(file_error{io_error::ReadFailed, 0}));
    return;
  }
  pending->ticket = m_workload.submit();
  if (whole_read)
    m_whole_reads.fetch_add(1, std::memory_order_relaxed);
  else
    m_range_reads.fetch_add(1, std::memory_order_relaxed);
  m_native_reads.fetch_add(1, std::memory_order_relaxed);

  {
    try {
      nx::scoped_lock lock(m_budget_lock);
      if (m_stopping.load(std::memory_order_relaxed)) {
        pending->started_at_ns = m_workload.start(pending->ticket);
        ++m_native_active;
        // Completion outside the lock keeps user continuations re-entrant.
      } else {
        m_native_pending[task_priority_index(pending->priority)].push_back(
            pending);
        pending = nullptr;
      }
    } catch (...) {
      m_workload.reject(pending->ticket);
      if (own_request)
        release_request();
      pending->completion.set_exception(std::current_exception());
      nx::release(pending);
      return;
    }
  }
  if (pending != nullptr) {
    complete_native(pending, err(file_error{io_error::Interrupted, 0}), true);
  } else {
    pump_native();
  }
}

AsyncIoService::NativeRequest *
AsyncIoService::take_ready_native_locked() noexcept {
  if (m_native_active >= m_native_limit)
    return nullptr;

  // The first live request waiting holds back every later one until its
  // bytes are free, or smaller reads could keep it waiting forever.
  bool head_waits = false;
  for (usize priority = task_priority_index(task_priority::Count);
       priority-- > 0;) {
    nx::vector<NativeRequest *> &queue = m_native_pending[priority];
    for (usize i = 0; i < queue.size(); ++i) {
      NativeRequest *request = queue[i];
      const u64 charge = !request->own_request || m_byte_limit == 0
                             ? 0
                             : nx::min(request->size, m_byte_limit);
      const bool cancelled = request->cancellation.stop_requested();
      if (!cancelled) {
        if (head_waits)
          continue;
        head_waits = charge != 0 &&
                     charge > m_byte_limit -
                                  nx::min(m_byte_limit, m_bytes_in_flight);
        if (head_waits)
          continue;
      }

      queue.erase(queue.begin() + nx::cast<isize>(i));
      request->charged = cancelled ? 0 : charge;
      m_bytes_in_flight += request->charged;
      ++m_native_active;
      update_visible_budget_locked();
      return request;
    }
  }
  return nullptr;
}

void AsyncIoService::pump_native() noexcept {
  for (;;) {
    NativeRequest *request = nullptr;
    {
      nx::scoped_lock lock(m_budget_lock);
      if (m_stopping.load(std::memory_order_relaxed))
        return;
      request = take_ready_native_locked();
      if (request == nullptr)
        return;
      request->started_at_ns = m_workload.start(request->ticket);
      m_submitting.add(1);
    }
    submit_native(request);
    m_submitting.decrement();
  }
}

void AsyncIoService::submit_native(NativeRequest *request) noexcept {
  if (request->cancellation.stop_requested()) {
    complete_native(request, err(file_error{io_error::Interrupted, 0}), true);
    return;
  }

  detail::NativeAsyncReadRequest native_request{
      .path = std::move(request->path),
      .offset = request->offset,
      .size = request->size,
      .cancellation = request->cancellation,
  };
  detail::NativeAsyncReadCompletion completion(
      [this, request](io_result<nx::blob<u8>> bytes,
                      const bool cancelled) mutable {
        complete_native(request, std::move(bytes), cancelled);
      });
  if (!m_native->submit(std::move(native_request), std::move(completion))) {
    complete_native(request, err(file_error{io_error::OpenFailed, 0}),
                    m_stopping.load(std::memory_order_acquire));
  }
}

void AsyncIoService::complete_native(NativeRequest *request,
                                     io_result<nx::blob<u8>> result,
                                     bool cancelled) noexcept {
  cancelled = cancelled || request->cancellation.stop_requested() ||
              m_stopping.load(std::memory_order_acquire);
  if (!cancelled && result)
    m_bytes_read.fetch_add(result->size(), std::memory_order_relaxed);
  if (cancelled)
    m_native_cancellations.fetch_add(1, std::memory_order_relaxed);
  m_workload.complete(request->started_at_ns, cancelled, false);

  {
    nx::scoped_lock lock(m_budget_lock);
    NX_ASSERT(m_native_active != 0);
    --m_native_active;
    NX_ASSERT(request->charged <= m_bytes_in_flight);
    m_bytes_in_flight -= request->charged;
    update_visible_budget_locked();
    wake_budget_waiters_locked();
  }

  if (request->own_request)
    release_request();
  if (cancelled)
    request->completion.set_cancelled();
  else
    request->completion.set_value(std::move(result));
  nx::release(request);
  pump_native();
}

bool AsyncIoService::admit_request() noexcept {
  u32 now = m_requests.load(std::memory_order_relaxed);
  do {
    if (now >= m_request_limit) {
      m_busy_refusals.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
  } while (!m_requests.compare_exchange_weak(
      now, now + 1, std::memory_order_acq_rel, std::memory_order_relaxed));
  u32 peak = m_peak_requests.load(std::memory_order_relaxed);
  while (peak < now + 1 && !m_peak_requests.compare_exchange_weak(
                               peak, now + 1, std::memory_order_relaxed))
    ;
  return true;
}

void AsyncIoService::release_request() noexcept {
  NX_ASSERT(m_requests.load(std::memory_order_relaxed) != 0);
  m_requests.fetch_sub(1, std::memory_order_acq_rel);
}

void AsyncIoService::enqueue_fallback(const task_priority priority,
                                      nx::detail::task_fn job) {
  m_outstanding.add(1);
  {
    nx::scoped_lock lock(m_budget_lock);
    m_fallback_pending[task_priority_index(priority)].push_back(std::move(job));
  }
  pump_fallback();
}

// Strict priority, except that background requests leave one slot free when
// there is more than one, so speculative streaming cannot hold them all.
bool AsyncIoService::take_fallback_locked(nx::detail::task_fn &job,
                                          task_priority &priority) noexcept {
  if (m_fallback_active + m_parked >= m_thread_bound)
    return false;
  for (usize lane = task_priority_index(task_priority::Count); lane-- > 0;) {
    nx::vector<nx::detail::task_fn> &queue = m_fallback_pending[lane];
    if (queue.empty())
      continue;
    const bool background =
        lane == task_priority_index(task_priority::Background);
    const u32 limit = background && m_fallback_limit > 1 ? m_fallback_limit - 1
                                                         : m_fallback_limit;
    if (m_fallback_active >= limit)
      return false;
    job = std::move(queue.front());
    queue.erase(queue.begin());
    priority = static_cast<task_priority>(lane);
    ++m_fallback_active;
    return true;
  }
  return false;
}

void AsyncIoService::release_admission() noexcept {
  {
    nx::scoped_lock lock(m_budget_lock);
    --m_fallback_active;
    ++m_parked;
  }
  pump_fallback();
}

void AsyncIoService::reacquire_admission() {
  fiber::counter admitted(1);
  {
    nx::scoped_lock lock(m_budget_lock);
    if (m_readmit.empty() && m_fallback_active < m_fallback_limit) {
      --m_parked;
      ++m_fallback_active;
      return;
    }
    m_readmit.push_back(&admitted);
  }
  fiber::wait(admitted);
}

void AsyncIoService::pump_fallback() noexcept {
  for (;;) {
    nx::detail::task_fn job;
    task_priority priority = task_priority::Normal;
    fiber::counter *readmitted = nullptr;
    {
      nx::scoped_lock lock(m_budget_lock);
      if (!m_readmit.empty()) {
        if (m_fallback_active >= m_fallback_limit)
          return;
        readmitted = m_readmit.front();
        m_readmit.erase(m_readmit.begin());
        --m_parked;
        ++m_fallback_active;
      } else if (!take_fallback_locked(job, priority)) {
        return;
      }
    }
    if (readmitted != nullptr) {
      readmitted->decrement();
      continue;
    }
    m_workers->submit(priority, [this, job = std::move(job)]() mutable {
      job();
      {
        nx::scoped_lock lock(m_budget_lock);
        --m_fallback_active;
      }
      pump_fallback();
      m_outstanding.decrement();
    });
  }
}

void AsyncIoService::update_visible_budget_locked() noexcept {
  m_visible_bytes_in_flight.store(m_bytes_in_flight, std::memory_order_relaxed);
  u64 peak = m_peak_bytes_in_flight.load(std::memory_order_relaxed);
  while (peak < m_bytes_in_flight &&
         !m_peak_bytes_in_flight.compare_exchange_weak(
             peak, m_bytes_in_flight, std::memory_order_relaxed,
             std::memory_order_relaxed)) {
  }
}

void AsyncIoService::wake_budget_waiters_locked() noexcept {
  for (BudgetWaiter *waiter : m_budget_waiters)
    waiter->wake();
  m_budget_waiters.clear();
}

// Only a request holding a slot waits here. It gives the slot up while it
// waits: the request holding the bytes it wants may need one to finish.
u64 AsyncIoService::acquire_bytes(const u64 bytes,
                                  const cancellation_token &cancellation) {
  if (bytes == 0 || m_byte_limit == 0)
    return 0;
  const u64 charged = nx::min(bytes, m_byte_limit);
  const auto charge_if_room = [&]() {
    if (charged > m_byte_limit - nx::min(m_byte_limit, m_bytes_in_flight))
      return false;
    m_bytes_in_flight += charged;
    update_visible_budget_locked();
    return true;
  };
  {
    nx::scoped_lock lock(m_budget_lock);
    if (charge_if_room())
      return charged;
  }

  release_admission();
  bool granted = false;
  for (;;) {
    BudgetWaiter waiter;
    {
      nx::scoped_lock lock(m_budget_lock);
      if (cancellation.stop_requested() ||
          m_stopping.load(std::memory_order_acquire))
        break;
      granted = charge_if_room();
      if (granted)
        break;
      m_budget_waiters.push_back(&waiter);
    }
    {
      const cancellation_callback on_cancel(
          cancellation,
          cancellation_callback::Fn([&waiter] { waiter.wake(); }));
      fiber::wait(waiter.pending);
    }
    nx::scoped_lock lock(m_budget_lock);
    const auto found =
        std::find(m_budget_waiters.begin(), m_budget_waiters.end(), &waiter);
    if (found != m_budget_waiters.end())
      m_budget_waiters.erase(found);
  }
  reacquire_admission();
  if (!granted) {
    cancellation.throw_if_requested();
    throw_if_stopping();
  }
  return charged;
}

void AsyncIoService::release_bytes(const u64 bytes) noexcept {
  if (bytes == 0)
    return;
  {
    nx::scoped_lock lock(m_budget_lock);
    NX_ASSERT(bytes <= m_bytes_in_flight);
    m_bytes_in_flight -= bytes;
    update_visible_budget_locked();
    wake_budget_waiters_locked();
  }
  if (!m_stopping.load(std::memory_order_acquire))
    pump_native();
}

void AsyncIoService::throw_if_stopping() const {
  if (m_stopping.load(std::memory_order_acquire))
    throw task_cancelled{};
}

StorageSpeed StorageSpeed::of(const f64 megabytes_per_second,
                              const f64 latency_ms) noexcept {
  constexpr f64 MOST_MEGABYTES = 1e6;
  constexpr f64 MOST_MILLISECONDS = 1e3;
  StorageSpeed speed;
  if (megabytes_per_second > 0.0)
    speed.bytes_per_second = nx::max(
        u64{1},
        nx::cast<u64>(nx::min(megabytes_per_second, MOST_MEGABYTES) * 1e6));
  if (latency_ms > 0.0)
    speed.latency = std::chrono::microseconds{
        nx::cast<i64>(nx::min(latency_ms, MOST_MILLISECONDS) * 1e3)};
  return speed;
}

void AsyncIoService::emulate_storage(const StorageSpeed &speed) noexcept {
  nx::scoped_lock lock(m_speed_lock);
  m_speed = {.bytes_per_second = speed.bytes_per_second,
             .latency = std::clamp(speed.latency, std::chrono::microseconds{0},
                                   std::chrono::microseconds{1'000'000})};
  m_storage_free = {};
  m_slowed.store(m_speed.bytes_per_second != 0 || m_speed.latency.count() != 0,
                 std::memory_order_release);
}

StorageSpeed AsyncIoService::emulated_storage() const noexcept {
  nx::scoped_lock lock(m_speed_lock);
  return m_speed;
}

void AsyncIoService::hold_back(
    const u64 bytes, const cancellation_token &cancellation) noexcept {
  using clock = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds SLICE{5};
  if (!m_slowed.load(std::memory_order_acquire))
    return;
  clock::time_point due;
  {
    nx::scoped_lock lock(m_speed_lock);
    m_storage_free = std::max(m_storage_free, clock::now());
    if (m_speed.bytes_per_second != 0)
      m_storage_free += std::chrono::duration_cast<clock::duration>(
          std::chrono::duration<f64>(nx::cast<f64>(bytes) /
                                     nx::cast<f64>(m_speed.bytes_per_second)));
    due = m_storage_free + m_speed.latency;
  }
  // In slices, so that a cancelled read, a shutdown or the emulation's end
  // does not wait a slow read out.
  while (m_slowed.load(std::memory_order_acquire) &&
         !cancellation.stop_requested() &&
         !m_stopping.load(std::memory_order_acquire)) {
    const clock::duration left = due - clock::now();
    if (left <= clock::duration::zero())
      return;
    fiber::sleep_for(std::min<clock::duration>(left, SLICE));
  }
}

AsyncIoStatistics AsyncIoService::statistics() const noexcept {
  return {
      .workload = m_workload.statistics(),
      .concurrency_limit = m_fallback_limit,
      .byte_limit = m_byte_limit,
      .bytes_in_flight =
          m_visible_bytes_in_flight.load(std::memory_order_relaxed),
      .peak_bytes_in_flight =
          m_peak_bytes_in_flight.load(std::memory_order_relaxed),
      .bytes_read = m_bytes_read.load(std::memory_order_relaxed),
      .whole_reads = m_whole_reads.load(std::memory_order_relaxed),
      .range_reads = m_range_reads.load(std::memory_order_relaxed),
      .native_reads = m_native_reads.load(std::memory_order_relaxed),
      .fallback_reads = m_fallback_reads.load(std::memory_order_relaxed),
      .native_cancellations =
          m_native_cancellations.load(std::memory_order_relaxed),
      .writes = m_writes.load(std::memory_order_relaxed),
      .bytes_written = m_bytes_written.load(std::memory_order_relaxed),
      .removals = m_removals.load(std::memory_order_relaxed),
      .request_limit = m_request_limit,
      .requests = m_requests.load(std::memory_order_relaxed),
      .peak_requests = m_peak_requests.load(std::memory_order_relaxed),
      .busy_refusals = m_busy_refusals.load(std::memory_order_relaxed),
      .backend = m_native ? m_native->backend() : AsyncIoBackend::Blocking,
  };
}

void AsyncIoService::shutdown() noexcept {
  if (!m_workers)
    return;
  m_stopping.store(true, std::memory_order_release);
  {
    nx::scoped_lock lock(m_budget_lock);
    wake_budget_waiters_locked();
  }

  for (;;) {
    NativeRequest *pending = nullptr;
    {
      nx::scoped_lock lock(m_budget_lock);
      for (nx::vector<NativeRequest *> &queue : m_native_pending) {
        if (queue.empty())
          continue;
        pending = queue.back();
        queue.pop_back();
        pending->started_at_ns = m_workload.start(pending->ticket);
        ++m_native_active;
        break;
      }
    }
    if (pending == nullptr)
      break;
    complete_native(pending, err(file_error{io_error::Interrupted, 0}), true);
  }
  fiber::wait(m_submitting);
  if (m_native)
    m_native->shutdown();
  m_native.reset();
  // Requests still queued run too, but see the service stopping and cancel.
  fiber::wait(m_outstanding);
  m_workers = nullptr;
}

} // namespace nx::vfs
