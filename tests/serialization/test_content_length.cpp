#include "framework/nxtest.h"

#include "core/foundation/serialization/content_length.h"
#include "core/foundation/strings/utf8_string.h"

#include <span>

TEST_CASE("content length: a complete bounded frame identifies its body") {
  const nx::string_view bytes =
      "Content-Type: application/json\r\nContent-Length:\t2 \r\n\r\n{}tail";
  const nx::ContentLengthFrame frame = nx::content_length_frame(bytes, 1024);

  REQUIRE(frame.status == nx::ContentLengthStatus::Ready);
  CHECK(bytes.substr(frame.body_offset, frame.body_size) == "{}");
  CHECK(bytes.substr(frame.consumed) == "tail");
}

TEST_CASE("content length: an incomplete header and body remain incomplete") {
  CHECK(nx::content_length_frame("Content-Len", 1024).status ==
        nx::ContentLengthStatus::Incomplete);
  CHECK(nx::content_length_frame("Content-Length: 4\r\n\r\n{}", 1024).status ==
        nx::ContentLengthStatus::Incomplete);
}

TEST_CASE("content length: malformed and ambiguous lengths are rejected") {
  CHECK(nx::content_length_frame("Other: 2\r\n\r\n{}", 1024).status ==
        nx::ContentLengthStatus::Invalid);
  CHECK(nx::content_length_frame(
            "Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}", 1024)
            .status == nx::ContentLengthStatus::Invalid);
  CHECK(nx::content_length_frame("Content-Length: 1 0\r\n\r\n", 1024).status ==
        nx::ContentLengthStatus::Invalid);
  CHECK(nx::content_length_frame(
            "Content-Length: 184467440737095516160\r\n\r\n", 1024)
            .status == nx::ContentLengthStatus::Invalid);
}

TEST_CASE(
    "content length: header fields other than the LSP pair are rejected") {
  CHECK(nx::content_length_frame("Content-Length: 2\r\nX-Other: 1\r\n\r\n{}",
                                 1024)
            .status == nx::ContentLengthStatus::Invalid);
  CHECK(nx::content_length_frame("\r\nContent-Length: 2\r\n\r\n{}", 1024)
            .status == nx::ContentLengthStatus::Invalid);
}

TEST_CASE("content length: an HTTP request never frames as a message") {
  // What a web page's no-cors fetch to a loopback port sends.
  const nx::string_view request =
      "POST / HTTP/1.1\r\nHost: 127.0.0.1:8787\r\n"
      "Content-Type: text/plain;charset=UTF-8\r\nContent-Length: 2\r\n\r\n{}";
  CHECK(nx::content_length_frame(request, 1024).status ==
        nx::ContentLengthStatus::Invalid);
  CHECK(nx::content_length_frame(
            "Content-Length: 2\r\nHost: 127.0.0.1\r\n\r\n{}", 1024)
            .status == nx::ContentLengthStatus::Invalid);
}

TEST_CASE("content length: an unterminated header has a fixed limit") {
  nx::string bytes(33, 'x');
  CHECK(nx::content_length_frame(bytes.view(), 1024, 32).status ==
        nx::ContentLengthStatus::Invalid);
}

namespace {

[[nodiscard]] std::span<const char> chars(const nx::string_view text) {
  return {text.data(), text.size()};
}

} // namespace

TEST_CASE("content length stream: bodies split across reads arrive whole and "
          "in order") {
  nx::ContentLengthStream stream(1024, 1024);
  nx::vector<nx::string> bodies;
  const auto take = [&bodies](const nx::string_view body) {
    bodies.push_back(nx::string(body));
    return true;
  };
  CHECK(stream.feed(chars("Content-Length: 2\r\n\r\n{"), take) ==
        nx::ContentLengthFeed::Ok);
  CHECK(bodies.empty());
  CHECK(stream.feed(chars("}Content-Length: 3\r\n\r\n[1]"), take) ==
        nx::ContentLengthFeed::Ok);
  REQUIRE(bodies.size() == usize{2});
  CHECK(bodies[0].view() == "{}");
  CHECK(bodies[1].view() == "[1]");
}

TEST_CASE(
    "content length stream: a body the reader stops at is offered again") {
  nx::ContentLengthStream stream(1024, 1024);
  usize seen = 0;
  CHECK(stream.feed(chars("Content-Length: 2\r\n\r\n{}"),
                    [&seen](nx::string_view) {
                      ++seen;
                      return false;
                    }) == nx::ContentLengthFeed::Stopped);
  CHECK(stream.feed({}, [&seen](const nx::string_view body) {
    ++seen;
    return body == "{}";
  }) == nx::ContentLengthFeed::Ok);
  CHECK(seen == usize{2});
}

TEST_CASE("content length stream: overflow and bad framing drop the input") {
  nx::ContentLengthStream stream(16, 1024);
  const auto never = [](nx::string_view) {
    FAIL("no body was whole");
    return true;
  };
  CHECK(stream.feed(chars("Content-Length: 17\r\n\r\n"), never) ==
        nx::ContentLengthFeed::Invalid);

  const nx::string flood(16u + nx::CONTENT_LENGTH_MAX_HEADER + 4u + 4097u, 'x');
  CHECK(stream.feed(chars(flood.view()), never) ==
        nx::ContentLengthFeed::Overflow);

  usize seen = 0;
  CHECK(stream.feed(chars("Content-Length: 2\r\n\r\n{}"),
                    [&seen](nx::string_view) {
                      ++seen;
                      return true;
                    }) == nx::ContentLengthFeed::Ok);
  CHECK(seen == usize{1});
}

TEST_CASE("content length stream: a lowered body limit cannot be raised past "
          "the bound") {
  nx::ContentLengthStream stream(4, 1024);
  const auto any = [](nx::string_view) { return true; };
  stream.set_max_body(2);
  CHECK(stream.feed(chars("Content-Length: 3\r\n\r\n[1]"), any) ==
        nx::ContentLengthFeed::Invalid);
  stream.set_max_body(64);
  CHECK(stream.feed(chars("Content-Length: 5\r\n\r\n12345"), any) ==
        nx::ContentLengthFeed::Invalid);
  CHECK(stream.feed(chars("Content-Length: 4\r\n\r\n1234"), any) ==
        nx::ContentLengthFeed::Ok);
}

TEST_CASE("content length stream: writes are framed and bounded") {
  nx::ContentLengthStream stream(8, 48);
  REQUIRE(stream.write("{}"));
  CHECK(stream.output() == "Content-Length: 2\r\n\r\n{}");
  CHECK_FALSE(stream.write("123456789"));
  CHECK_FALSE(stream.write("12345678"));
  CHECK(stream.output() == "Content-Length: 2\r\n\r\n{}");

  stream.consume(16);
  CHECK(stream.output() == "2\r\n\r\n{}");
  REQUIRE(stream.write("[]"));
  CHECK(stream.take_output().view() ==
        "2\r\n\r\n{}Content-Length: 2\r\n\r\n[]");
  CHECK(stream.output().empty());
}
