#pragma once

#include "core/foundation/core/foundation.h"
#include "core/foundation/strings/utf8_string.h"
#include "core/foundation/strings/utf8_string_view.h"

#include <span>

namespace nx {

inline constexpr usize CONTENT_LENGTH_MAX_HEADER = 8u * 1024u;

enum class ContentLengthStatus : u8 { Incomplete, Ready, Invalid };

struct ContentLengthFrame {
  ContentLengthStatus status = ContentLengthStatus::Incomplete;
  usize body_offset = 0;
  usize body_size = 0;
  usize consumed = 0;
};

[[nodiscard]] ContentLengthFrame
content_length_frame(nx::string_view buffered, usize max_body,
                     usize max_header = CONTENT_LENGTH_MAX_HEADER) noexcept;

enum class ContentLengthFeed : u8 { Ok, Overflow, Invalid, Stopped };

/// One connection's framed bytes: whole bodies in, framed bodies out, each
/// buffer bounded by what the largest body needs.
class ContentLengthStream {
public:
  ContentLengthStream(usize max_body, usize max_output) noexcept;

  /// Lowers the largest body read; the buffers keep the bounds they were
  /// made with.
  void set_max_body(usize bytes) noexcept;

  /// Buffers @p bytes and hands each whole body to @p on_body in order. On
  /// Overflow or Invalid the input is dropped; when @p on_body returns false
  /// its body stays buffered and Stopped is returned.
  template <typename OnBody>
  [[nodiscard]] ContentLengthFeed feed(const std::span<const char> bytes,
                                       OnBody &&on_body) {
    if (!append(bytes))
      return ContentLengthFeed::Overflow;
    for (;;) {
      const ContentLengthFrame frame =
          content_length_frame(m_in.view(), m_max_body);
      if (frame.status == ContentLengthStatus::Incomplete)
        return ContentLengthFeed::Ok;
      if (frame.status == ContentLengthStatus::Invalid) {
        m_in.clear();
        return ContentLengthFeed::Invalid;
      }
      if (!on_body(m_in.view().substr(frame.body_offset, frame.body_size)))
        return ContentLengthFeed::Stopped;
      m_in.erase(0, frame.consumed);
    }
  }

  /// Frames @p body onto the output; false, and nothing written, when the body
  /// or the output would pass its bound.
  [[nodiscard]] bool write(nx::string_view body);

  [[nodiscard]] nx::string_view output() const noexcept { return m_out.view(); }
  [[nodiscard]] nx::string take_output() noexcept;
  /// Drops the first @p n bytes of output(), for a socket that took only some.
  void consume(usize n) noexcept;
  void clear() noexcept;

private:
  [[nodiscard]] bool append(std::span<const char> bytes);

  nx::string m_in;
  nx::string m_out;
  usize m_body_bound = 0;
  usize m_max_body = 0;
  usize m_max_input = 0;
  usize m_max_output = 0;
};

} // namespace nx
