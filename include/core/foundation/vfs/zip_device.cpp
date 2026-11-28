#include "core/foundation/vfs/vfs_internal.h"

#include "core/foundation/containers/concurrent_queue.h"
#include "core/foundation/core/scope_guard.h"
#include "core/foundation/diagnostics/log.h"
#include "core/foundation/diagnostics/profiler.h"

#include <mz.h>
#include <mz_strm.h>
#include <mz_strm_buf.h>
#include <mz_strm_os.h>
#include <mz_zip.h>
#include <mz_zip_rw.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace nx::vfs {

using detail::BlobStream;
using detail::canon_rel;
using detail::ChildSet;

namespace {

const nx::log::Category log_vfs = nx::log::category("vfs");

/// After the last byte of an entry: one more read must find its end, which
/// also lets minizip check the CRC, and closing reports a mismatch.
[[nodiscard]] bool finish_entry(void *reader) {
  u8 extra = 0;
  const bool ended = mz_zip_reader_entry_read(reader, &extra, 1) == 0;
  const bool closed = mz_zip_reader_entry_close(reader) == MZ_OK;
  return ended && closed;
}

struct ZipEntry {
  u64 size = 0;
  bool is_dir = false;
};

/// Refused is the verifier's decision, which its owner reports.
enum class Indexed : u8 { Built, Damaged, Refused };

[[nodiscard]] std::optional<ZipDirectoryEntry>
directory_entry(const mz_zip_file &info) {
  if (!info.filename || info.compressed_size < 0 ||
      info.uncompressed_size < 0 || info.disk_offset < 0)
    return std::nullopt;
  return ZipDirectoryEntry{
      .name = nx::string(info.filename),
      .flags = info.flag,
      .method = info.compression_method,
      .crc32 = info.crc,
      .compressed_size = nx::cast<u64>(info.compressed_size),
      .uncompressed_size = nx::cast<u64>(info.uncompressed_size),
      .local_header_offset = nx::cast<u64>(info.disk_offset),
      .disk = info.disk_number,
  };
}

/// Whether @p digests has one digest for each block of an entry of @p size.
[[nodiscard]] bool digests_fit(const ZipEntryDigests &digests,
                               const u64 size) noexcept {
  if (digests.block_bytes == 0)
    return false;
  const u64 blocks =
      size / digests.block_bytes + (size % digests.block_bytes != 0 ? 1 : 0);
  return digests.digests.size() == blocks;
}

[[nodiscard]] bool blocks_match(const ZipEntryDigests &digests,
                                const std::span<const u8> bytes) noexcept {
  if (!digests_fit(digests, bytes.size()))
    return false;
  usize index = 0;
  for (usize at = 0; at < bytes.size(); at += digests.block_bytes, ++index) {
    const usize length = nx::min<usize>(digests.block_bytes, bytes.size() - at);
    if (nx::sha256(bytes.subspan(at, length)) != digests.digests[index])
      return false;
  }
  return true;
}

[[nodiscard]] u32 le16(const std::span<const u8> bytes, const usize at) {
  return u32{bytes[at]} | u32{bytes[at + 1]} << 8;
}

[[nodiscard]] u32 le32(const std::span<const u8> bytes, const usize at) {
  return le16(bytes, at) | le16(bytes, at + 2) << 16;
}

/// Where @p entry's stored bytes begin: past its local header, whose name
/// and extra field need not match the directory's. nullopt when there is no
/// local header there, or the bytes would run past @p archive_size.
template <typename ReadAt>
[[nodiscard]] std::optional<u64> stored_start(const ZipDirectoryEntry &entry,
                                              const u64 archive_size,
                                              ReadAt &&read_at) {
  constexpr usize LOCAL_HEADER_BYTES = 30;
  constexpr u32 LOCAL_HEADER_SIGNATURE = 0x04034b50u;
  std::array<u8, LOCAL_HEADER_BYTES> header{};
  if (entry.disk != 0 || entry.local_header_offset > archive_size ||
      archive_size - entry.local_header_offset < LOCAL_HEADER_BYTES ||
      !read_at(entry.local_header_offset, std::span<u8>(header)) ||
      le32(header, 0) != LOCAL_HEADER_SIGNATURE)
    return std::nullopt;
  const u64 start = entry.local_header_offset + LOCAL_HEADER_BYTES +
                    le16(header, 26) + le16(header, 28);
  if (start > archive_size || archive_size - start < entry.compressed_size)
    return std::nullopt;
  return start;
}

/// Where an enciphered entry's stored bytes lie in the archive.
struct CipherRange {
  u64 start = 0;
  u64 end = 0;
  usize entry = 0;
};

/// The ranges of @p directory's entries @p cipher enciphers, ascending;
/// nullopt when one cannot be found or two overlap.
template <typename ReadAt>
[[nodiscard]] std::optional<nx::vector<CipherRange>>
cipher_ranges(const std::span<const ZipDirectoryEntry> directory,
              const ZipCipher &cipher, const u64 archive_size,
              ReadAt &&read_at) {
  nx::vector<CipherRange> ranges;
  for (usize i = 0; i < directory.size(); ++i) {
    const ZipDirectoryEntry &entry = directory[i];
    if (entry.compressed_size == 0 || !cipher.enciphered(entry))
      continue;
    const std::optional<u64> start = stored_start(entry, archive_size, read_at);
    if (!start)
      return std::nullopt;
    ranges.push_back({*start, *start + entry.compressed_size, i});
  }
  std::sort(ranges.begin(), ranges.end(),
            [](const CipherRange &a, const CipherRange &b) {
              return a.start < b.start;
            });
  for (usize i = 1; i < ranges.size(); ++i)
    if (ranges[i].start < ranges[i - 1].end)
      return std::nullopt;
  return ranges;
}

/// An archive's cipher and the ranges it deciphers: empty until armed, so
/// what is read before then, the directory and the signature and cipher
/// entries, passes as it is.
struct ArchiveCipher {
  nx::unique_ptr<ZipCipher> cipher;
  nx::vector<ZipDirectoryEntry> directory;
  nx::vector<CipherRange> ranges;

  /// Deciphers @p bytes, read from @p position in the archive.
  void apply(const u64 position, const std::span<u8> bytes) const {
    if (ranges.empty() || bytes.empty())
      return;
    const u64 end = position + bytes.size();
    auto it = std::upper_bound(
        ranges.begin(), ranges.end(), position,
        [](const u64 at, const CipherRange &range) { return at < range.end; });
    for (; it != ranges.end() && it->start < end; ++it) {
      const u64 from = nx::max(it->start, position);
      const u64 to = nx::min(it->end, end);
      cipher->apply(directory[it->entry], from - it->start,
                    bytes.subspan(nx::cast<usize>(from - position),
                                  nx::cast<usize>(to - from)));
    }
  }
};

/// All of an open entry's bytes. The size is the archive's own claim, so
/// memory follows the bytes that arrive: a forged header cannot make this
/// allocate gigabytes up front.
[[nodiscard]] io_result<nx::blob<u8>> read_open_entry(void *reader,
                                                      const u64 size) {
  constexpr u64 FIRST_BLOCK = u64{1} << 20;
  nx::blob<u8> data(nx::cast<usize>(nx::min(size, FIRST_BLOCK)));
  usize off = 0;
  bool ok = true;
  while (off < size) {
    if (off == data.size()) {
      nx::blob<u8> grown(
          nx::cast<usize>(nx::min(size, nx::cast<u64>(data.size()) * 2)));
      std::memcpy(grown.data(), data.data(), off);
      data = std::move(grown);
    }
    const i32 want = nx::cast<i32>(
        nx::min<usize>(data.size() - off, nx::cast<usize>(FIRST_BLOCK)));
    const i32 n = mz_zip_reader_entry_read(reader, data.data() + off, want);
    if (n <= 0) {
      ok = false;
      break;
    }
    off += nx::cast<usize>(n);
  }
  if (!ok || !finish_entry(reader))
    return err(file_error{io_error::ReadFailed, 0});
  return data;
}

struct FoundationZipStream {
  mz_stream base{};
  nx::fs::stream_ptr source;
  const ArchiveCipher *cipher = nullptr;
  i32 error = MZ_OK;
};

[[nodiscard]] FoundationZipStream *foundation_stream(void *stream) noexcept {
  return nx::cast<FoundationZipStream *>(stream);
}

i32 foundation_stream_open(void *stream, const char *, const i32) {
  FoundationZipStream *s = foundation_stream(stream);
  if (!s || !s->source) {
    if (s)
      s->error = MZ_OPEN_ERROR;
    return MZ_OPEN_ERROR;
  }
  if (!s->source->seek(0, nx::fs::seek_origin::begin)) {
    s->error = MZ_SEEK_ERROR;
    return MZ_SEEK_ERROR;
  }
  s->error = MZ_OK;
  return MZ_OK;
}

i32 foundation_stream_is_open(void *stream) {
  const FoundationZipStream *s = foundation_stream(stream);
  return s && s->source ? MZ_OK : MZ_OPEN_ERROR;
}

i32 foundation_stream_read(void *stream, void *buffer, const i32 size) {
  FoundationZipStream *s = foundation_stream(stream);
  if (!s || !s->source || !buffer || size < 0) {
    if (s)
      s->error = MZ_PARAM_ERROR;
    return MZ_PARAM_ERROR;
  }
  const i64 position = s->cipher ? s->source->tell() : 0;
  if (position < 0) {
    s->error = MZ_TELL_ERROR;
    return MZ_READ_ERROR;
  }
  const usize read = s->source->read(buffer, nx::cast<usize>(size));
  if (read < nx::cast<usize>(size) && !s->source->status()) {
    s->error = MZ_READ_ERROR;
    return MZ_READ_ERROR;
  }
  if (read > nx::cast<usize>(INT32_MAX)) {
    s->error = MZ_READ_ERROR;
    return MZ_READ_ERROR;
  }
  if (s->cipher)
    s->cipher->apply(nx::cast<u64>(position),
                     {static_cast<u8 *>(buffer), read});
  return nx::cast<i32>(read);
}

i32 foundation_stream_write(void *, const void *, const i32) {
  return MZ_SUPPORT_ERROR;
}

i64 foundation_stream_tell(void *stream) {
  FoundationZipStream *s = foundation_stream(stream);
  if (!s || !s->source)
    return MZ_TELL_ERROR;
  const i64 position = s->source->tell();
  if (position < 0)
    s->error = MZ_TELL_ERROR;
  return position < 0 ? MZ_TELL_ERROR : position;
}

i32 foundation_stream_seek(void *stream, const i64 offset, const i32 origin) {
  FoundationZipStream *s = foundation_stream(stream);
  if (!s || !s->source)
    return MZ_SEEK_ERROR;

  nx::fs::seek_origin from;
  switch (origin) {
  case MZ_SEEK_SET:
    from = nx::fs::seek_origin::begin;
    break;
  case MZ_SEEK_CUR:
    from = nx::fs::seek_origin::current;
    break;
  case MZ_SEEK_END:
    from = nx::fs::seek_origin::end;
    break;
  default:
    s->error = MZ_PARAM_ERROR;
    return MZ_PARAM_ERROR;
  }

  if (!s->source->seek(offset, from)) {
    s->error = MZ_SEEK_ERROR;
    return MZ_SEEK_ERROR;
  }
  return MZ_OK;
}

i32 foundation_stream_close(void *stream) {
  FoundationZipStream *s = foundation_stream(stream);
  if (!s)
    return MZ_PARAM_ERROR;
  s->source.reset();
  return MZ_OK;
}

i32 foundation_stream_error(void *stream) {
  const FoundationZipStream *s = foundation_stream(stream);
  return s ? s->error : MZ_PARAM_ERROR;
}

mz_stream_vtbl foundation_stream_vtbl = {
    foundation_stream_open,
    foundation_stream_is_open,
    foundation_stream_read,
    foundation_stream_write,
    foundation_stream_tell,
    foundation_stream_seek,
    foundation_stream_close,
    foundation_stream_error,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

struct ZipReader {
  void *handle = nullptr;
  FoundationZipStream *source = nullptr;
  void *buffered = nullptr;
};

void destroy_reader(ZipReader *reader) {
  if (!reader)
    return;
  if (reader->handle)
    mz_zip_reader_delete(&reader->handle);
  if (reader->buffered) {
    mz_stream_buffered_close(reader->buffered);
    mz_stream_buffered_delete(&reader->buffered);
  }
  if (reader->source)
    nx::release(reader->source);
  nx::release(reader);
}

// What a zip device reads from: the archive's bytes or stream factory, and
// a pool of open readers. The device and each open entry stream share
// it, so a stream still open when its device is unmounted keeps reading.
class ZipArchive {
public:
  ZipArchive(nx::blob<u8> zip_data, nx::unique_ptr<ZipVerifier> verifier,
             nx::unique_ptr<ZipCipher> cipher)
      : m_zip_data(std::move(zip_data)), m_verifier(std::move(verifier)) {
    m_cipher.cipher = std::move(cipher);
  }
  ZipArchive(ZipStreamFactory stream_factory,
             nx::unique_ptr<ZipVerifier> verifier,
             nx::unique_ptr<ZipCipher> cipher)
      : m_stream_factory(std::move(stream_factory)),
        m_verifier(std::move(verifier)) {
    m_cipher.cipher = std::move(cipher);
  }

  ZipArchive(const ZipArchive &) = delete;
  ZipArchive &operator=(const ZipArchive &) = delete;

  ~ZipArchive() {
    ZipReader *reader = nullptr;
    while (m_readers.try_pop(reader))
      destroy_reader(reader);
  }

  static constexpr usize READER_POOL = 8;

  [[nodiscard]] ZipReader *acquire() {
    ZipReader *reader = nullptr;
    if (m_readers.try_pop(reader))
      return reader;

    reader = nx::allocate<ZipReader>();
    if (!reader)
      return nullptr;
    reader->handle = mz_zip_reader_create();
    if (!reader->handle) {
      destroy_reader(reader);
      return nullptr;
    }

    i32 opened = MZ_OPEN_ERROR;
    if (m_stream_factory) {
      auto source = m_stream_factory();
      if (!source) {
        destroy_reader(reader);
        return nullptr;
      }
      reader->source = nx::allocate<FoundationZipStream>();
      if (!reader->source) {
        destroy_reader(reader);
        return nullptr;
      }
      reader->source->base.vtbl = &foundation_stream_vtbl;
      reader->source->source = std::move(source).value();
      if (m_cipher.cipher)
        reader->source->cipher = &m_cipher;

      reader->buffered = mz_stream_buffered_create();
      if (!reader->buffered) {
        destroy_reader(reader);
        return nullptr;
      }
      mz_stream_set_base(reader->buffered, reader->source);
      opened =
          mz_stream_buffered_open(reader->buffered, nullptr, MZ_OPEN_MODE_READ);
      if (opened == MZ_OK)
        opened = mz_zip_reader_open(reader->handle, reader->buffered);
    } else {
      opened = mz_zip_reader_open_buffer(reader->handle, m_zip_data.data(),
                                         nx::cast<i32>(m_zip_data.size()), 0);
    }
    if (opened != MZ_OK) {
      destroy_reader(reader);
      return nullptr;
    }
    return reader;
  }

  void release_reader(ZipReader *reader) {
    if (!reader)
      return;
    if (!m_readers.try_push(reader))
      destroy_reader(reader);
  }

  [[nodiscard]] ZipVerifier *verifier() const noexcept {
    return m_verifier.get();
  }

  [[nodiscard]] ZipCipher *cipher() const noexcept {
    return m_cipher.cipher.get();
  }

  /// Deciphers what is read from now on of the entries the admitted cipher
  /// names in @p directory. Readers opened before may hold bytes read as
  /// they are, so they go. False when an entry's bytes cannot be found.
  [[nodiscard]] bool arm_cipher(nx::vector<ZipDirectoryEntry> directory) {
    ZipReader *reader = nullptr;
    while (m_readers.try_pop(reader))
      destroy_reader(reader);
    if (m_stream_factory) {
      auto source = m_stream_factory();
      if (!source || (*source)->size() < 0)
        return false;
      nx::fs::stream &stream = **source;
      const auto read_at = [&stream](const u64 offset, std::span<u8> out) {
        return offset <= nx::cast<u64>(std::numeric_limits<i64>::max()) &&
               stream.seek(nx::cast<i64>(offset), nx::fs::seek_origin::begin) &&
               stream.read(out.data(), out.size()) == out.size();
      };
      auto ranges = cipher_ranges(directory, *m_cipher.cipher,
                                  nx::cast<u64>(stream.size()), read_at);
      if (!ranges)
        return false;
      m_cipher.directory = std::move(directory);
      m_cipher.ranges = std::move(*ranges);
      return true;
    }
    const auto read_at = [this](const u64 offset, std::span<u8> out) {
      if (offset > m_zip_data.size() || m_zip_data.size() - offset < out.size())
        return false;
      std::memcpy(out.data(), m_zip_data.data() + offset, out.size());
      return true;
    };
    const auto ranges =
        cipher_ranges(directory, *m_cipher.cipher, m_zip_data.size(), read_at);
    if (!ranges)
      return false;
    for (const CipherRange &range : *ranges)
      m_cipher.cipher->apply(directory[range.entry], 0,
                             {m_zip_data.data() + range.start,
                              nx::cast<usize>(range.end - range.start)});
    return true;
  }

private:
  nx::blob<u8> m_zip_data;
  ZipStreamFactory m_stream_factory;
  nx::unique_ptr<ZipVerifier> m_verifier;
  ArchiveCipher m_cipher;
  nx::mpmc::queue<ZipReader *, READER_POOL> m_readers;
};

// Read-only device over a .zip (or an APK).
class ZipDevice final : public Device {
public:
  class EntryStream;

  template <typename Source>
  ZipDevice(Source source, nx::string subdir,
            nx::unique_ptr<ZipVerifier> verifier,
            nx::unique_ptr<ZipCipher> cipher)
      : m_archive(nx::make_shared<ZipArchive>(
            std::move(source), std::move(verifier), std::move(cipher))),
        m_subdir(std::move(subdir)) {}

  /// Damaged when the central directory cannot be read to its end, so a
  /// mount of a damaged archive fails rather than showing part of it.
  Indexed build_index() {
    nx::vector<ZipDirectoryEntry> directory;
    const Indexed indexed = index_directory(directory);
    if (indexed != Indexed::Built || !m_archive->cipher())
      return indexed;
    return m_archive->arm_cipher(std::move(directory)) ? Indexed::Built
                                                       : Indexed::Damaged;
  }

  [[nodiscard]] io_result<nx::blob<u8>> read(const path_view rel) override {
    NX_PROFILE_ZONE("zip::read");
    const nx::string key = canon_rel(rel);
    const auto it = m_index.find(key);
    if (it == m_index.end() || it->second.is_dir)
      return err(file_error{io_error::NotFound, 0});
    const u64 size = it->second.size;
    if (size > nx::cast<u64>(0x7fffffff))
      return err(file_error{io_error::FileTooLarge, 0});

    const nx::string full = archive_name(key.view());
    ZipReader *reader = m_archive->acquire();
    void *r = reader ? reader->handle : nullptr;
    if (!r)
      return err(file_error{io_error::OpenFailed, 0});
    NX_DEFER { m_archive->release_reader(reader); };

    if (mz_zip_reader_locate_entry(r, full.c_str(), 0) != MZ_OK ||
        mz_zip_reader_entry_open(r) != MZ_OK)
      return err(file_error{io_error::NotFound, 0});

    auto data = read_open_entry(r, size);
    if (!data)
      return data;
    if (const ZipVerifier *const verifier = m_archive->verifier()) {
      const std::optional<ZipEntryDigests> digests =
          verifier->digests(full.view());
      if (!digests || !blocks_match(*digests, {data->data(), data->size()}))
        return err(file_error{io_error::ReadFailed, 0});
    }
    return data;
  }

  [[nodiscard]] io_result<stream_ptr> open(path_view rel) override;

  [[nodiscard]] FileInfo stat(const path_view rel) override {
    const nx::string key = canon_rel(rel);
    FileInfo info;
    if (key.empty()) {
      info.exists = true;
      info.is_directory = true;
      return info;
    }
    if (const auto it = m_index.find(key); it != m_index.end()) {
      info.exists = true;
      info.is_directory = it->second.is_dir;
      if (!it->second.is_dir)
        info.size = it->second.size;
      return info;
    }
    nx::string prefix = key;
    prefix.push_back('/');
    for (const auto &[k, v] : m_index) {
      if (k.view().starts_with(prefix.view())) {
        info.exists = true;
        info.is_directory = true;
        break;
      }
    }
    return info;
  }

  [[nodiscard]] io_result<void> list(const path_view rel_dir,
                                     const ListFn &cb) override {
    const nx::string dir = canon_rel(rel_dir);
    const nx::string prefix =
        dir.empty() ? nx::string() : dir + nx::string("/");

    ChildSet seen;
    bool any = false;
    for (const auto &[k, entry] : m_index) {
      const nx::string_view kv = k.view();
      if (!prefix.empty() && !kv.starts_with(prefix.view()))
        continue;
      const nx::string_view rest = kv.substr(prefix.size());
      if (rest.empty())
        continue;
      const usize slash = rest.find('/');
      const bool child_is_dir = slash != nx::string_view::npos || entry.is_dir;
      const nx::string_view child =
          slash != nx::string_view::npos ? rest.substr(0, slash) : rest;
      if (!seen.insert(child))
        continue;
      any = true;
      FileInfo info;
      info.exists = true;
      info.is_directory = child_is_dir;
      if (!child_is_dir)
        info.size = entry.size;
      cb(child, info);
    }
    if (!any && !dir.empty())
      return err(file_error{io_error::NotFound, 0});
    return {};
  }

  [[nodiscard]] const char *name() const noexcept override { return "zip"; }

private:
  /// The index, and the directory when the verifier or cipher needs it,
  /// once both have admitted the archive.
  Indexed index_directory(nx::vector<ZipDirectoryEntry> &directory) {
    ZipReader *reader = m_archive->acquire();
    void *r = reader ? reader->handle : nullptr;
    if (!r)
      return Indexed::Damaged;
    NX_DEFER { m_archive->release_reader(reader); };
    ZipVerifier *const verifier = m_archive->verifier();
    ZipCipher *const cipher = m_archive->cipher();
    const nx::string_view signature =
        verifier ? verifier->signature_entry() : nx::string_view();
    const nx::string_view cipher_name =
        cipher ? cipher->cipher_entry() : nx::string_view();
    std::optional<u64> signature_size;
    std::optional<u64> cipher_size;
    i32 e = mz_zip_reader_goto_first_entry(r);
    while (e == MZ_OK) {
      mz_zip_file *info = nullptr;
      if (mz_zip_reader_entry_get_info(r, &info) != MZ_OK || !info ||
          !info->filename)
        return Indexed::Damaged;
      const nx::string_view name(info->filename);
      if (verifier || cipher) {
        std::optional<ZipDirectoryEntry> record = directory_entry(*info);
        if (!record)
          return Indexed::Damaged;
        if (!signature.empty() && name == signature) {
          if (signature_size)
            return Indexed::Damaged;
          signature_size = record->uncompressed_size;
        }
        if (!cipher_name.empty() && name == cipher_name) {
          if (cipher_size)
            return Indexed::Damaged;
          cipher_size = record->uncompressed_size;
        }
        directory.push_back(std::move(*record));
      }
      if ((signature.empty() || name != signature) &&
          (cipher_name.empty() || name != cipher_name) && !index_entry(*info))
        return Indexed::Damaged;
      e = mz_zip_reader_goto_next_entry(r);
    }
    if (e != MZ_END_OF_LIST)
      return Indexed::Damaged;

    const auto read_named =
        [r](const nx::string_view entry, const u64 size,
            const u64 max_bytes) -> io_result<nx::blob<u8>> {
      const nx::string name(entry);
      if (size > max_bytes ||
          mz_zip_reader_locate_entry(r, name.c_str(), 0) != MZ_OK ||
          mz_zip_reader_entry_open(r) != MZ_OK)
        return err(file_error{io_error::ReadFailed, 0});
      return read_open_entry(r, size);
    };
    if (verifier) {
      nx::blob<u8> signature_bytes;
      if (signature_size) {
        auto bytes = read_named(signature, *signature_size,
                                verifier->max_signature_bytes());
        if (!bytes)
          return Indexed::Damaged;
        signature_bytes = std::move(*bytes);
      }
      if (!verifier->admit(directory,
                           {signature_bytes.data(), signature_bytes.size()}))
        return Indexed::Refused;
    }
    if (!cipher)
      return Indexed::Built;
    nx::blob<u8> record;
    if (cipher_size) {
      auto bytes =
          read_named(cipher_name, *cipher_size, MAX_ZIP_CIPHER_ENTRY_BYTES);
      if (!bytes)
        return Indexed::Damaged;
      record = std::move(*bytes);
      if (verifier) {
        const std::optional<ZipEntryDigests> digests =
            verifier->digests(cipher_name);
        if (!digests || !blocks_match(*digests, {record.data(), record.size()}))
          return Indexed::Refused;
      }
    }
    return cipher->admit(directory, {record.data(), record.size()})
               ? Indexed::Built
               : Indexed::Refused;
  }

  /// Indexes an entry under its canonical name. One that names anything else,
  /// such as "../x" or "a//b", is left out: it is not a path the VFS can ask
  /// for, and listing it would hand callers a name that climbs out. False
  /// for a name indexed already, which would shadow the entry checked first.
  [[nodiscard]] bool index_entry(const mz_zip_file &info) {
    const nx::string_view full(info.filename);
    nx::string_view rel;
    if (!strip_subdir(full, rel) || rel.empty())
      return true;
    const bool is_dir = rel.back() == '/';
    const nx::string_view name = is_dir ? rel.substr(0, rel.size() - 1) : rel;
    nx::string key = canon_rel(path_view(name));
    if (key.empty())
      return true;
    if (key.view() != name) {
      nx::logw(log_vfs, "vfs: zip entry '{}' is not a plain path; skipped",
               full);
      return true;
    }
    if (m_index.find(key) != m_index.end()) {
      nx::logw(log_vfs, "vfs: zip entry '{}' appears twice", full);
      return false;
    }
    const i64 sz = info.uncompressed_size;
    m_index[std::move(key)] =
        ZipEntry{.size = nx::cast<u64>(sz < 0 ? 0 : sz), .is_dir = is_dir};
    return true;
  }

  [[nodiscard]] bool strip_subdir(const nx::string_view full,
                                  nx::string_view &out) const {
    if (m_subdir.empty()) {
      out = full;
      return true;
    }
    const nx::string_view sd = m_subdir.view();
    if (full.size() > sd.size() + 1 && full.starts_with(sd) &&
        full[sd.size()] == '/') {
      out = full.substr(sd.size() + 1);
      return true;
    }
    return false;
  }

  [[nodiscard]] nx::string archive_name(const nx::string_view rel) const {
    if (m_subdir.empty())
      return nx::string(rel);
    nx::string s = m_subdir;
    s.push_back('/');
    s.append(rel);
    return s;
  }

  nx::shared_ptr<ZipArchive> m_archive;
  nx::string m_subdir;
  nx::hash_map<nx::string, ZipEntry> m_index;
};

/// A live minizip entry rather than an eagerly materialised BlobStream. This
/// matters for large compressed textures: sequential reads now inflate only
/// the coarse mip tail initially, and continue through finer mips on demand.
class ZipDevice::EntryStream final : public nx::fs::stream {
public:
  EntryStream(nx::shared_ptr<ZipArchive> archive, ZipReader *reader,
              nx::string entry, const u64 size,
              std::optional<ZipEntryDigests> check) noexcept
      : m_archive(std::move(archive)), m_reader(reader),
        m_entry(std::move(entry)), m_size(size), m_check(check) {}

  ~EntryStream() override {
    close_entry();
    m_archive->release_reader(m_reader);
  }

  usize read(void *destination, const usize bytes) override {
    if (m_check)
      return read_checked(static_cast<u8 *>(destination), bytes);
    if (!m_reader || !m_open || destination == nullptr || bytes == 0 ||
        m_position >= m_size)
      return 0;
    const u64 remaining = m_size - m_position;
    usize wanted = nx::cast<usize>(nx::min<u64>(remaining, bytes));
    usize total = 0;
    auto *output = static_cast<u8 *>(destination);
    while (total < wanted) {
      const i32 chunk = nx::cast<i32>(nx::min<usize>(
          wanted - total, nx::cast<usize>(std::numeric_limits<i32>::max())));
      const i32 count =
          mz_zip_reader_entry_read(m_reader->handle, output + total, chunk);
      if (count <= 0) {
        // The indexed uncompressed size is authoritative. Reaching the codec's
        // end before it is corruption, not a healthy stream that merely needs
        // another read call.
        m_failed = true;
        break;
      }
      total += nx::cast<usize>(count);
      m_position += nx::cast<u64>(count);
    }
    if (!m_failed && m_position == m_size && m_open) {
      m_open = false;
      if (!finish_entry(m_reader->handle)) {
        m_failed = true;
        return 0;
      }
    }
    return total;
  }

  bool seek(const i64 offset, const nx::fs::seek_origin origin) override {
    if (!m_reader || m_failed)
      return false;
    i64 base = 0;
    switch (origin) {
    case nx::fs::seek_origin::begin:
      break;
    case nx::fs::seek_origin::current:
      if (m_position > nx::cast<u64>(std::numeric_limits<i64>::max()))
        return false;
      base = nx::cast<i64>(m_position);
      break;
    case nx::fs::seek_origin::end:
      if (m_size > nx::cast<u64>(std::numeric_limits<i64>::max()))
        return false;
      base = nx::cast<i64>(m_size);
      break;
    }
    if ((offset > 0 && base > std::numeric_limits<i64>::max() - offset) ||
        (offset < 0 && base < std::numeric_limits<i64>::min() - offset))
      return false;
    const i64 signed_target = base + offset;
    if (signed_target < 0 || nx::cast<u64>(signed_target) > m_size)
      return false;
    const u64 target = nx::cast<u64>(signed_target);
    if (m_check) {
      // The block holding it is read and checked when it is first read.
      m_position = target;
      return true;
    }
    if (target < m_position && !reopen())
      return false;

    std::array<u8, 64u * 1024u> discard{};
    while (m_position < target) {
      const usize count =
          nx::cast<usize>(nx::min<u64>(discard.size(), target - m_position));
      if (read(discard.data(), count) != count)
        return false;
    }
    return true;
  }

  [[nodiscard]] i64 tell() const override {
    return m_position <= nx::cast<u64>(std::numeric_limits<i64>::max())
               ? nx::cast<i64>(m_position)
               : -1;
  }

  [[nodiscard]] i64 size() const override {
    return m_size <= nx::cast<u64>(std::numeric_limits<i64>::max())
               ? nx::cast<i64>(m_size)
               : -1;
  }

  [[nodiscard]] bool eof() const override {
    return m_failed || m_position >= m_size;
  }

  [[nodiscard]] io_result<void> status() const override {
    if (m_failed)
      return err(file_error{io_error::ReadFailed, 0});
    return {};
  }

private:
  void close_entry() noexcept {
    if (m_reader && m_open) {
      (void)mz_zip_reader_entry_close(m_reader->handle);
      m_open = false;
    }
  }

  [[nodiscard]] bool reopen() {
    close_entry();
    if (mz_zip_reader_locate_entry(m_reader->handle, m_entry.c_str(), 0) !=
            MZ_OK ||
        mz_zip_reader_entry_open(m_reader->handle) != MZ_OK) {
      m_failed = true;
      return false;
    }
    m_open = true;
    m_position = 0;
    return true;
  }

  /// Reads served from blocks, each read whole and checked before any of it
  /// is handed out; m_raw is where the entry itself has been read to.
  usize read_checked(u8 *const output, const usize bytes) {
    if (!m_reader || m_failed || output == nullptr || bytes == 0 ||
        m_position >= m_size)
      return 0;
    const usize wanted =
        nx::cast<usize>(nx::min<u64>(m_size - m_position, bytes));
    usize total = 0;
    while (total < wanted) {
      if (m_block_fill == 0 || m_position < m_block_start ||
          m_position >= m_block_start + m_block_fill) {
        if (!load_block(m_position / m_check->block_bytes)) {
          m_failed = true;
          break;
        }
      }
      const usize at = nx::cast<usize>(m_position - m_block_start);
      const usize count = nx::min<usize>(wanted - total, m_block_fill - at);
      std::memcpy(output + total, m_block.data() + at, count);
      total += count;
      m_position += count;
    }
    return total;
  }

  [[nodiscard]] bool load_block(const u64 index) {
    m_block_fill = 0;
    const u64 start = index * m_check->block_bytes;
    if (index >= m_check->digests.size() || start >= m_size)
      return false;
    const usize length =
        nx::cast<usize>(nx::min<u64>(m_check->block_bytes, m_size - start));
    if (m_raw > start && !reopen_raw())
      return false;
    std::array<u8, 64u * 1024u> discard{};
    while (m_raw < start) {
      const usize count =
          nx::cast<usize>(nx::min<u64>(discard.size(), start - m_raw));
      if (!read_raw(discard.data(), count))
        return false;
    }
    m_block.resize(length);
    if (!read_raw(m_block.data(), length) ||
        nx::sha256(std::span<const u8>(m_block.data(), length)) !=
            m_check->digests[index])
      return false;
    m_block_start = start;
    m_block_fill = length;
    return true;
  }

  /// Exactly @p count of the entry's next bytes; at its end, minizip's CRC.
  [[nodiscard]] bool read_raw(u8 *const output, const usize count) {
    if (!m_open)
      return false;
    usize total = 0;
    while (total < count) {
      const i32 chunk = nx::cast<i32>(nx::min<usize>(
          count - total, nx::cast<usize>(std::numeric_limits<i32>::max())));
      const i32 read =
          mz_zip_reader_entry_read(m_reader->handle, output + total, chunk);
      if (read <= 0)
        return false;
      total += nx::cast<usize>(read);
    }
    m_raw += count;
    if (m_raw == m_size) {
      m_open = false;
      return finish_entry(m_reader->handle);
    }
    return true;
  }

  [[nodiscard]] bool reopen_raw() {
    close_entry();
    if (mz_zip_reader_locate_entry(m_reader->handle, m_entry.c_str(), 0) !=
            MZ_OK ||
        mz_zip_reader_entry_open(m_reader->handle) != MZ_OK)
      return false;
    m_open = true;
    m_raw = 0;
    return true;
  }

  nx::shared_ptr<ZipArchive> m_archive;
  ZipReader *m_reader = nullptr;
  nx::string m_entry;
  u64 m_size = 0;
  u64 m_position = 0;
  bool m_open = true;
  bool m_failed = false;
  std::optional<ZipEntryDigests> m_check;
  nx::vector<u8> m_block;
  u64 m_block_start = 0;
  usize m_block_fill = 0;
  u64 m_raw = 0;
};

io_result<stream_ptr> ZipDevice::open(const path_view rel) {
  const nx::string key = canon_rel(rel);
  const auto found = m_index.find(key);
  if (found == m_index.end() || found->second.is_dir)
    return err(file_error{io_error::NotFound, 0});
  if (found->second.size > nx::cast<u64>(std::numeric_limits<i64>::max()))
    return err(file_error{io_error::FileTooLarge, 0});

  const nx::string full = archive_name(key.view());
  std::optional<ZipEntryDigests> check;
  if (const ZipVerifier *const verifier = m_archive->verifier()) {
    check = verifier->digests(full.view());
    if (!check || !digests_fit(*check, found->second.size))
      return err(file_error{io_error::ReadFailed, 0});
  }
  ZipReader *reader = m_archive->acquire();
  if (!reader)
    return err(file_error{io_error::OpenFailed, 0});
  if (mz_zip_reader_locate_entry(reader->handle, full.c_str(), 0) != MZ_OK ||
      mz_zip_reader_entry_open(reader->handle) != MZ_OK) {
    m_archive->release_reader(reader);
    return err(file_error{io_error::NotFound, 0});
  }

  auto *entry = nx::allocate<EntryStream>(m_archive, reader, full,
                                          found->second.size, check);
  if (!entry) {
    (void)mz_zip_reader_entry_close(reader->handle);
    m_archive->release_reader(reader);
    return err(file_error{io_error::OpenFailed, 0});
  }
  return stream_ptr(entry);
}

} // namespace

io_result<Device *> make_zip_device(path_view zip_path,
                                    const path_view archive_subdir,
                                    nx::unique_ptr<ZipVerifier> verifier,
                                    nx::unique_ptr<ZipCipher> cipher) {
  // One open file for every reader, so the archive stays what was mounted
  // even when the file is replaced on disk.
  auto views = nx::fs::open_file_views(zip_path);
  if (!views) {
    nx::logw(log_vfs, "vfs: cannot open zip '{}'", zip_path);
    return err(views.error());
  }
  nx::string subdir = canon_rel(archive_subdir);
  auto *dev = nx::allocate<ZipDevice>(std::move(*views), std::move(subdir),
                                      std::move(verifier), std::move(cipher));
  if (!dev)
    return err(file_error{io_error::OpenFailed, 0});
  if (const Indexed indexed = dev->build_index(); indexed != Indexed::Built) {
    if (indexed == Indexed::Damaged)
      nx::logw(log_vfs, "vfs: cannot open zip '{}'", zip_path);
    nx::release(dev);
    return err(file_error{io_error::OpenFailed, 0});
  }
  return static_cast<Device *>(dev);
}

io_result<Device *> make_zip_device(nx::blob<u8> zip_data,
                                    const path_view archive_subdir,
                                    nx::unique_ptr<ZipVerifier> verifier,
                                    nx::unique_ptr<ZipCipher> cipher) {
  if (zip_data.empty() || zip_data.size() > nx::cast<usize>(0x7fffffff))
    return err(file_error{io_error::InvalidArgument, 0});
  nx::string subdir = canon_rel(archive_subdir);
  auto *dev = nx::allocate<ZipDevice>(std::move(zip_data), std::move(subdir),
                                      std::move(verifier), std::move(cipher));
  if (!dev)
    return err(file_error{io_error::OpenFailed, 0});
  if (const Indexed indexed = dev->build_index(); indexed != Indexed::Built) {
    if (indexed == Indexed::Damaged)
      nx::logw(log_vfs, "vfs: cannot open zip from memory");
    nx::release(dev);
    return err(file_error{io_error::OpenFailed, 0});
  }
  return static_cast<Device *>(dev);
}

io_result<Device *> make_zip_device(ZipStreamFactory stream_factory,
                                    const path_view archive_subdir,
                                    nx::unique_ptr<ZipVerifier> verifier,
                                    nx::unique_ptr<ZipCipher> cipher) {
  if (!stream_factory)
    return err(file_error{io_error::InvalidArgument, 0});
  nx::string subdir = canon_rel(archive_subdir);
  auto *dev =
      nx::allocate<ZipDevice>(std::move(stream_factory), std::move(subdir),
                              std::move(verifier), std::move(cipher));
  if (!dev)
    return err(file_error{io_error::OpenFailed, 0});
  if (const Indexed indexed = dev->build_index(); indexed != Indexed::Built) {
    if (indexed == Indexed::Damaged)
      nx::logw(log_vfs, "vfs: cannot open zip from stream factory");
    nx::release(dev);
    return err(file_error{io_error::OpenFailed, 0});
  }
  return static_cast<Device *>(dev);
}

ZipWriter::~ZipWriter() {
  if (m_handle) {
    void *h = m_handle;
    mz_zip_writer_delete(&h);
    m_handle = nullptr;
  }
}

bool ZipWriter::open(const path_view path, const ZipWriteMode mode) {
  if (m_handle)
    return false;
  m_handle = mz_zip_writer_create();
  if (!m_handle)
    return false;
  const nx::string p(path.native());
  const u8 append = mode == ZipWriteMode::Append ? 1 : 0;
  if (mz_zip_writer_open_file(m_handle, p.c_str(), 0, append) != MZ_OK) {
    void *h = m_handle;
    mz_zip_writer_delete(&h);
    m_handle = nullptr;
    return false;
  }
  return true;
}

io_result<void> ZipWriter::add(const path_view rel, std::span<const u8> data,
                               ZipCompression method) const {
  if (!m_handle)
    return err(file_error{io_error::InvalidArgument, 0});
  if (data.size() > nx::cast<usize>(0x7fffffff))
    return err(file_error{io_error::FileTooLarge, 0});

  const nx::string name = canon_rel(rel);
  if (name.empty())
    return err(file_error{io_error::InvalidArgument, 0});

  mz_zip_file fi = {};
  fi.filename = name.c_str();
  fi.compression_method = nx::cast<u16>(method);
  fi.flag = MZ_ZIP_FLAG_UTF8;

  mz_zip_writer_set_compress_method(m_handle, nx::cast<u16>(method));
  if (mz_zip_writer_add_buffer(m_handle, const_cast<u8 *>(data.data()),
                               nx::cast<i32>(data.size()), &fi) != MZ_OK)
    return err(file_error{io_error::WriteFailed, 0});
  return {};
}

io_result<void> ZipWriter::close() {
  if (!m_handle)
    return {};
  const i32 rc = mz_zip_writer_close(m_handle);
  void *h = m_handle;
  mz_zip_writer_delete(&h);
  m_handle = nullptr;
  if (rc != MZ_OK)
    return err(file_error{io_error::WriteFailed, 0});
  return {};
}

io_result<nx::vector<ZipDirectoryEntry>>
read_zip_directory(const path_view zip_path) {
  void *reader = mz_zip_reader_create();
  if (!reader)
    return err(file_error{io_error::Unknown, 0});
  NX_DEFER { mz_zip_reader_delete(&reader); };
  const nx::string p(zip_path.native());
  if (mz_zip_reader_open_file(reader, p.c_str()) != MZ_OK)
    return err(file_error{io_error::OpenFailed, 0});

  nx::vector<ZipDirectoryEntry> entries;
  i32 e = mz_zip_reader_goto_first_entry(reader);
  while (e == MZ_OK) {
    mz_zip_file *info = nullptr;
    std::optional<ZipDirectoryEntry> record;
    if (mz_zip_reader_entry_get_info(reader, &info) != MZ_OK || !info ||
        !(record = directory_entry(*info)))
      return err(file_error{io_error::ReadFailed, 0});
    entries.push_back(std::move(*record));
    e = mz_zip_reader_goto_next_entry(reader);
  }
  if (e != MZ_END_OF_LIST)
    return err(file_error{io_error::ReadFailed, 0});
  return entries;
}

io_result<void> encipher_zip(const path_view zip_path, ZipCipher &cipher) {
  auto directory = read_zip_directory(zip_path);
  if (!directory)
    return err(directory.error());
  const nx::string path(zip_path.native());

  nx::blob<u8> record;
  const nx::string_view cipher_name = cipher.cipher_entry();
  for (const ZipDirectoryEntry &entry : *directory) {
    if (cipher_name.empty() || entry.name.view() != cipher_name)
      continue;
    if (entry.uncompressed_size > MAX_ZIP_CIPHER_ENTRY_BYTES)
      return err(file_error{io_error::FileTooLarge, 0});
    void *reader = mz_zip_reader_create();
    if (!reader)
      return err(file_error{io_error::Unknown, 0});
    NX_DEFER { mz_zip_reader_delete(&reader); };
    if (mz_zip_reader_open_file(reader, path.c_str()) != MZ_OK ||
        mz_zip_reader_locate_entry(reader, entry.name.c_str(), 0) != MZ_OK ||
        mz_zip_reader_entry_open(reader) != MZ_OK)
      return err(file_error{io_error::ReadFailed, 0});
    auto bytes = read_open_entry(reader, entry.uncompressed_size);
    if (!bytes)
      return err(bytes.error());
    record = std::move(*bytes);
    break;
  }
  if (!cipher.admit(*directory, {record.data(), record.size()}))
    return err(file_error{io_error::InvalidArgument, 0});

  void *file = mz_stream_os_create();
  if (!file)
    return err(file_error{io_error::Unknown, 0});
  NX_DEFER { mz_stream_os_delete(&file); };
  if (mz_stream_os_open(file, path.c_str(),
                        MZ_OPEN_MODE_READWRITE | MZ_OPEN_MODE_APPEND) != MZ_OK)
    return err(file_error{io_error::OpenFailed, 0});
  NX_DEFER { (void)mz_stream_os_close(file); };
  const i64 size = mz_stream_os_tell(file);
  if (size < 0)
    return err(file_error{io_error::ReadFailed, 0});
  const auto read_at = [file](const u64 offset, std::span<u8> out) {
    return mz_stream_os_seek(file, nx::cast<i64>(offset), MZ_SEEK_SET) ==
               MZ_OK &&
           mz_stream_os_read(file, out.data(), nx::cast<i32>(out.size())) ==
               nx::cast<i32>(out.size());
  };
  const auto ranges =
      cipher_ranges(*directory, cipher, nx::cast<u64>(size), read_at);
  if (!ranges)
    return err(file_error{io_error::ReadFailed, 0});

  nx::vector<u8> chunk(usize{1} << 20);
  for (const CipherRange &range : *ranges) {
    for (u64 at = range.start; at < range.end;) {
      const usize count =
          nx::cast<usize>(nx::min<u64>(chunk.size(), range.end - at));
      const std::span<u8> bytes(chunk.data(), count);
      if (!read_at(at, bytes))
        return err(file_error{io_error::ReadFailed, 0});
      cipher.apply((*directory)[range.entry], at - range.start, bytes);
      if (mz_stream_os_seek(file, nx::cast<i64>(at), MZ_SEEK_SET) != MZ_OK ||
          mz_stream_os_write(file, bytes.data(), nx::cast<i32>(count)) !=
              nx::cast<i32>(count))
        return err(file_error{io_error::WriteFailed, 0});
      at += count;
    }
  }
  return {};
}

} // namespace nx::vfs
