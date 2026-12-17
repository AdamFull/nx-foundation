#include "core/foundation/diagnostics/log.h"

#include "core/foundation/containers/concurrent_queue.h"
#include "core/foundation/containers/small_vector.h"
#include "core/foundation/core/hash.h"
#include "core/foundation/threading/sync.h"
#include "core/foundation/threading/thread.h"
#include "core/foundation/threading/thread_pool.h"

#if NX_HAS_WINDOWS_API
#include "core/foundation/platform/windows_path.h"
#endif

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>

#if NX_HAS_WINDOWS_API
#include <io.h>
#include <windows.h>
#elif NX_PLATFORM_POSIX
#include <unistd.h>
#endif

#if NX_PLATFORM_ANDROID
#include <android/log.h>
#endif

namespace nx::log {

namespace {

constexpr usize CATEGORY_PAGE = 64;
constexpr usize MAX_CATEGORY_PAGES = 64;
constexpr usize LOG_QUEUE_CAPACITY = 1024;
constexpr usize LINE_CAPACITY = LOG_MESSAGE_CAPACITY + 160;

/// Categories live in pages that never move, as a Category holds a pointer.
/// The pages are never freed: logging may outlive any static destructor.
struct Registry {
  CategoryState *pages[MAX_CATEGORY_PAGES] = {};
  u32 count = 0;
  mutex mtx;

  [[nodiscard]] CategoryState &at(const u32 i) noexcept {
    return pages[i / CATEGORY_PAGE][i % CATEGORY_PAGE];
  }
};

Registry &registry() noexcept {
  static Registry r;
  return r;
}

const char *level_color(Level lvl) noexcept {
  switch (lvl) {
  case Level::Trace:
    return "\x1b[90m";
  case Level::Debug:
    return "\x1b[36m";
  case Level::Info:
    return "\x1b[32m";
  case Level::Warn:
    return "\x1b[33m";
  case Level::Error:
    return "\x1b[31m";
  case Level::Critical:
    return "\x1b[1;31m";
  default:
    return "";
  }
}

u64 now_ns() noexcept {
  return nx::cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count());
}

// Renders "HH:MM:SS.mmm LEVEL [category] message\n" into out, returning the
// byte count written (excluding the terminator). When with_thread is set the
// originating thread id is included for post-mortem correlation.
usize format_record(char *out, usize cap, const Record &r, bool color,
                    bool with_thread) noexcept {
  const auto secs = nx::cast<time_t>(r.timestamp_ns / 1000000000ull);
  const auto ms = nx::cast<u32>((r.timestamp_ns / 1000000ull) % 1000ull);
  std::tm tmv = {};
#if NX_HAS_WINDOWS_API
  localtime_s(&tmv, &secs);
#else
  localtime_r(&secs, &tmv);
#endif

  const char *lvl = level_name(r.level);
  const char *cat = r.category ? r.category->name : "?";
  const char *cpre = color ? level_color(r.level) : "";
  const char *crst = color ? "\x1b[0m" : "";

  int n;
  if (with_thread)
    n = snprintf(out, cap, "%02d:%02d:%02d.%03u %s%-5s%s [%s] (t%llu) %.*s\n",
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms, cpre, lvl, crst, cat,
                 nx::cast<unsigned long long>(r.thread_id),
                 nx::cast<int>(r.length), r.message);
  else
    n = snprintf(out, cap, "%02d:%02d:%02d.%03u %s%-5s%s [%s] %.*s\n",
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms, cpre, lvl, crst, cat,
                 nx::cast<int>(r.length), r.message);

  if (n < 0)
    return 0;
  return min(nx::cast<usize>(n), cap - 1);
}

bool stderr_is_tty() noexcept {
#if NX_HAS_WINDOWS_API
  return _isatty(_fileno(stderr)) != 0;
#elif NX_PLATFORM_POSIX
  return isatty(fileno(stderr)) != 0;
#else
  return false;
#endif
}

#if NX_HAS_WINDOWS_API
void enable_virtual_terminal() noexcept {
  const HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
  DWORD mode = 0;
  if (h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode))
    SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}
#endif

class ConsoleSink final : public Sink {
public:
  explicit ConsoleSink(bool color) : m_color(color && stderr_is_tty()) {
#if NX_HAS_WINDOWS_API
    if (m_color) {
      static once_flag once;
      call_once(once, enable_virtual_terminal);
    }
#endif
  }

  void write(const Record &r) override {
    char buf[LINE_CAPACITY];
    const usize n = format_record(buf, sizeof(buf), r, m_color, false);
    fwrite(buf, 1, n, stderr);
  }

  void flush() override { fflush(stderr); }

private:
  bool m_color;
};

class DebuggerSink final : public Sink {
public:
  void write(const Record &r) override {
#if NX_HAS_WINDOWS_API
    char buf[LINE_CAPACITY];
    const usize n = format_record(buf, sizeof(buf), r, false, false);
    buf[n] = '\0';
    OutputDebugStringA(buf);
#else
    (void)r;
#endif
  }
};

#if NX_PLATFORM_ANDROID
class AndroidSink final : public Sink {
public:
  void write(const Record &r) override {
    const char *tag = r.category ? r.category->name : "nx";
    __android_log_write(to_android_priority(r.level), tag, r.message);
  }

private:
  static int to_android_priority(Level lvl) noexcept {
    switch (lvl) {
    case Level::Trace:
      return ANDROID_LOG_VERBOSE;
    case Level::Debug:
      return ANDROID_LOG_DEBUG;
    case Level::Info:
      return ANDROID_LOG_INFO;
    case Level::Warn:
      return ANDROID_LOG_WARN;
    case Level::Error:
      return ANDROID_LOG_ERROR;
    case Level::Critical:
      return ANDROID_LOG_FATAL;
    default:
      return ANDROID_LOG_DEFAULT;
    }
  }
};
#endif

// The C file functions take the ANSI code page on Windows, which cannot name
// every path; these take UTF-8 everywhere.
FILE *open_for_writing(const string &path) noexcept {
#if NX_HAS_WINDOWS_API
  const vector<wchar_t> wide = fs::detail::win32_path(path.view());
  return wide.empty() ? nullptr : _wfopen(wide.data(), L"wb");
#else
  return fopen(path.c_str(), "wb");
#endif
}

[[nodiscard]] bool has_content(const string &path) noexcept {
#if NX_HAS_WINDOWS_API
  const vector<wchar_t> wide = fs::detail::win32_path(path.view());
  FILE *f = wide.empty() ? nullptr : _wfopen(wide.data(), L"rb");
#else
  FILE *f = fopen(path.c_str(), "rb");
#endif
  if (f == nullptr)
    return false;
  const bool any = fgetc(f) != EOF;
  fclose(f);
  return any;
}

void remove_file(const string &path) noexcept {
#if NX_HAS_WINDOWS_API
  const vector<wchar_t> wide = fs::detail::win32_path(path.view());
  if (!wide.empty())
    (void)_wremove(wide.data());
#else
  (void)remove(path.c_str());
#endif
}

void rename_file(const string &from, const string &to) noexcept {
#if NX_HAS_WINDOWS_API
  const vector<wchar_t> wide_from = fs::detail::win32_path(from.view());
  const vector<wchar_t> wide_to = fs::detail::win32_path(to.view());
  if (!wide_from.empty() && !wide_to.empty())
    (void)_wrename(wide_from.data(), wide_to.data());
#else
  (void)rename(from.c_str(), to.c_str());
#endif
}

class FileSink final : public Sink {
public:
  FileSink(string_view path, u64 max_bytes, u32 max_files)
      : m_path(path), m_max_bytes(max_bytes), m_max_files(max(max_files, 1u)) {
    if (has_content(m_path))
      rotate();
    else
      m_file = open_for_writing(m_path);
  }

  ~FileSink() override {
    if (m_file)
      fclose(m_file);
  }

  void write(const Record &r) override {
    if (!m_file)
      return;
    char buf[LINE_CAPACITY];
    const usize n = format_record(buf, sizeof(buf), r, false, true);
    fwrite(buf, 1, n, m_file);
    m_bytes += n;
    if (m_bytes >= m_max_bytes)
      rotate();
  }

  void flush() override {
    if (m_file)
      fflush(m_file);
  }

private:
  void rotate() noexcept {
    if (m_file) {
      fclose(m_file);
      m_file = nullptr;
    }

    remove_file(nx::format("{}.{}", m_path, m_max_files));
    for (u32 i = m_max_files; i > 1; --i)
      rename_file(nx::format("{}.{}", m_path, i - 1),
                  nx::format("{}.{}", m_path, i));
    rename_file(m_path, nx::format("{}.1", m_path));

    m_file = open_for_writing(m_path);
    m_bytes = 0;
  }

  string m_path;
  FILE *m_file = nullptr;
  u64 m_max_bytes = 0;
  u64 m_bytes = 0;
  u32 m_max_files = 1;
};

struct Logger {
  mpmc::queue<Record, LOG_QUEUE_CAPACITY> *queue = nullptr;
  std::atomic<u64> enqueued{0};
  std::atomic<u64> processed{0};
  std::atomic<bool> running{false};
  /// Set by init() until shutdown(). Before then stderr is the output, and a
  /// sink added meanwhile observes records beside it rather than replacing it.
  std::atomic<bool> configured{false};

  /// Guards attaching and detaching the pool.
  mutex pool_mutex;
  std::atomic<thread_pool *> pool{nullptr};
  /// Loggers between reading `pool` and scheduling the drain job.
  std::atomic<u32> submitting{0};
  std::atomic<bool> drain_scheduled{false};
  fiber::counter draining;
  /// One writer at a time keeps records in submission order.
  mutex write_mutex;

  mutex sink_mutex;
  small_vector<Sink *, 8> sinks;
  ~Logger();
};

Logger &logger() noexcept {
  static Logger l;
  return l;
}

void write_record(Logger &l, const Record &r) noexcept {
  scoped_lock lock(l.sink_mutex);
  if (l.sinks.empty() || !l.configured.load(std::memory_order_acquire)) {
    char buf[LINE_CAPACITY];
    const usize n = format_record(buf, sizeof(buf), r, stderr_is_tty(), false);
    fwrite(buf, 1, n, stderr);
  }
  for (Sink *s : l.sinks)
    s->write(r);
}

/// Caller holds write_mutex.
void drain(Logger &l) noexcept {
  Record r;
  while (l.queue != nullptr && l.queue->try_pop(r)) {
    write_record(l, r);
    l.processed.fetch_add(1, std::memory_order_seq_cst);
  }
}

void write_now(Logger &l, const Record &r) noexcept {
  scoped_lock lock(l.write_mutex);
  drain(l);
  write_record(l, r);
}

void drain_job(void *arg) noexcept {
  Logger &l = *static_cast<Logger *>(arg);
  for (;;) {
    {
      scoped_lock lock(l.write_mutex);
      drain(l);
    }
    l.drain_scheduled.store(false, std::memory_order_seq_cst);
    // A record queued while the flag was still set left its drain to us.
    if (l.processed.load(std::memory_order_seq_cst) >=
            l.enqueued.load(std::memory_order_seq_cst) ||
        l.drain_scheduled.exchange(true, std::memory_order_seq_cst))
      return;
  }
}

bool try_queue(Logger &l, const Record &r) noexcept {
  l.submitting.fetch_add(1, std::memory_order_seq_cst);
  thread_pool *const pool = l.pool.load(std::memory_order_seq_cst);
  const bool queued = pool != nullptr && l.queue->try_push(r);
  if (queued) {
    l.enqueued.fetch_add(1, std::memory_order_seq_cst);
    if (!l.drain_scheduled.exchange(true, std::memory_order_seq_cst))
      pool->run_low({&drain_job, &l}, l.draining);
  }
  l.submitting.fetch_sub(1, std::memory_order_release);
  return queued;
}
}

const char *level_name(Level level) noexcept {
  switch (level) {
  case Level::Trace:
    return "TRACE";
  case Level::Debug:
    return "DEBUG";
  case Level::Info:
    return "INFO";
  case Level::Warn:
    return "WARN";
  case Level::Error:
    return "ERROR";
  case Level::Critical:
    return "CRIT";
  default:
    return "OFF";
  }
}

Category category(const string_view name) noexcept {
  Registry &r = registry();
  scoped_lock lock(r.mtx);

  const u64 key = hash_fnv1a64(name);
  const usize length = min(name.size(), sizeof(CategoryState::name) - 1);
  for (u32 i = 0; i < r.count; ++i)
    if (r.at(i).key == key &&
        string_view(r.at(i).name) == name.substr(0, length))
      return Category{&r.at(i)};

  // Past the last page, or out of memory: no category rather than another
  // one's, whose name and level would then be wrong.
  const usize page = r.count / CATEGORY_PAGE;
  if (page >= MAX_CATEGORY_PAGES)
    return Category{};
  if (r.pages[page] == nullptr) {
    r.pages[page] = new (std::nothrow) CategoryState[CATEGORY_PAGE];
    if (r.pages[page] == nullptr)
      return Category{};
  }

  CategoryState &e = r.at(r.count);
  memcpy(e.name, name.data(), length);
  e.name[length] = '\0';
  e.key = key;
  e.level.store(nx::cast<u8>(Level::Trace), std::memory_order_relaxed);
  ++r.count;
  return Category{&e};
}

void set_level(Level level) {
  detail::g_global_level.store(nx::cast<u8>(level), std::memory_order_relaxed);
}

void set_level(Category category, Level level) {
  if (CategoryState *s = category.raw())
    s->level.store(nx::cast<u8>(level), std::memory_order_relaxed);
}

Level global_level() noexcept {
  return nx::cast<Level>(
      detail::g_global_level.load(std::memory_order_relaxed));
}

void add_sink(Sink *sink) {
  if (!sink)
    return;
  Logger &l = logger();
  scoped_lock lock(l.sink_mutex);
  l.sinks.push_back(sink);
}

void remove_sink(Sink *sink) {
  if (!sink)
    return;
  Logger &l = logger();
  scoped_lock lock(l.sink_mutex);
  for (usize i = 0; i < l.sinks.size(); ++i)
    if (l.sinks[i] == sink) {
      l.sinks.erase(l.sinks.begin() + i);
      release(sink);
      return;
    }
}

Sink *make_console_sink(bool color) { return allocate<ConsoleSink>(color); }
Sink *make_debugger_sink() { return allocate<DebuggerSink>(); }
Sink *make_file_sink(string_view path, u64 max_bytes, u32 max_files) {
  return allocate<FileSink>(path, max_bytes, max_files);
}
Sink *make_android_sink() {
#if NX_PLATFORM_ANDROID
  return allocate<AndroidSink>();
#else
  return nullptr;
#endif
}

void init(const Config &config) {
  Logger &l = logger();
  if (l.running.load(std::memory_order_acquire))
    return;

  set_level(config.level);

  if (config.console)
    add_sink(make_console_sink(config.console_color));
  if (config.debugger)
    add_sink(make_debugger_sink());
#if NX_PLATFORM_ANDROID
  if (config.android)
    add_sink(make_android_sink());
#endif
  if (config.file_path)
    add_sink(make_file_sink(config.file_path, config.file_max_bytes,
                            config.file_max_files));

  l.queue = allocate<mpmc::queue<Record, LOG_QUEUE_CAPACITY>>();
  l.configured.store(true, std::memory_order_release);
  l.running.store(true, std::memory_order_release);
}

void attach_drain_pool(thread_pool &pool) {
  Logger &l = logger();
  scoped_lock lock(l.pool_mutex);
  if (l.queue == nullptr || l.pool.load(std::memory_order_relaxed) != nullptr)
    return;
  l.pool.store(&pool, std::memory_order_seq_cst);
}

void detach_drain_pool(thread_pool &pool) {
  Logger &l = logger();
  {
    scoped_lock lock(l.pool_mutex);
    if (l.pool.load(std::memory_order_relaxed) != &pool)
      return;
    l.pool.store(nullptr, std::memory_order_seq_cst);
  }
  while (l.submitting.load(std::memory_order_seq_cst) != 0)
    this_thread::yield();
  fiber::wait(l.draining);
  scoped_lock write(l.write_mutex);
  drain(l);
}

void shutdown_impl(Logger &l) noexcept {
  if (thread_pool *const pool = l.pool.load(std::memory_order_acquire))
    detach_drain_pool(*pool);
  if (l.running.load(std::memory_order_acquire)) {
    l.running.store(false, std::memory_order_release);
    scoped_lock write(l.write_mutex);
    drain(l);
    release(l.queue);
    l.queue = nullptr;
  }

  scoped_lock lock(l.sink_mutex);
  for (Sink *s : l.sinks) {
    s->flush();
    release(s);
  }
  l.sinks.clear();
  l.configured.store(false, std::memory_order_release);
}

Logger::~Logger() { shutdown_impl(*this); }

void shutdown() { shutdown_impl(logger()); }

void flush() {
  Logger &l = logger();
  {
    scoped_lock write(l.write_mutex);
    drain(l);
  }
  scoped_lock lock(l.sink_mutex);
  for (Sink *s : l.sinks)
    s->flush();
}

namespace detail {

void submit(Level level, Category category, const char *message) noexcept {
  Logger &l = logger();

  Record r;
  r.timestamp_ns = now_ns();
  r.thread_id = this_thread::id();
  r.category = category.raw();
  r.level = level;

  usize n = 0;
  if (message)
    while (message[n] && n < LOG_MESSAGE_CAPACITY - 1) {
      r.message[n] = message[n];
      ++n;
    }
  r.message[n] = '\0';
  r.length = nx::cast<u16>(n);

  if (l.running.load(std::memory_order_acquire) && try_queue(l, r))
    return;
  write_now(l, r);
}

}

}
