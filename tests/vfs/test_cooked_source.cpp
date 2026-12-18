#include "framework/nxtest.h"

#include "core/foundation/threading/thread_pool.h"
#include "vfs_fixture.h"

#include "core/foundation/serialization/asset_policy.h"
#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/cooked_source.h"

namespace vfs = nx::vfs;
using vfs::CookedReadError;
using vfs_fixture::blob_of;
using vfs_fixture::scoped_vfs;

namespace {

constexpr vfs::CookedReadLimits LIMITS{.cooked = 8, .authored = 4};

[[nodiscard]] nx::string text_of(const nx::blob<u8> &bytes) {
  return nx::string(nx::string_view(
      reinterpret_cast<const char *>(bytes.data()), bytes.size()));
}

} // namespace

TEST_CASE("cooked source: a cooked file wins over its source") {
  scoped_vfs guard;
  vfs::MemoryDevice *mem = vfs::make_memory_device();
  mem->add("/a.nxb", blob_of("COOKED"));
  mem->add("/a.json", blob_of("SRC"));
  REQUIRE(vfs::mount("/", mem, 0).valid());

  vfs::VfsSourceReader reader;
  vfs::CookedOrAuthored out;
  REQUIRE(vfs::read_cooked_or_authored(reader, "/a.nxb", "/a.json", LIMITS,
                                       out) == CookedReadError::None);
  CHECK(out.cooked);
  CHECK(text_of(out.bytes) == "COOKED");
}

TEST_CASE("cooked source: a cooked file past its limit is refused, not "
          "replaced by its source") {
  scoped_vfs guard;
  vfs::MemoryDevice *mem = vfs::make_memory_device();
  mem->add("/big.nxb", blob_of("123456789"));
  mem->add("/big.json", blob_of("SRC"));
  mem->add("/dir.nxb/inner", blob_of("X"));
  REQUIRE(vfs::mount("/", mem, 0).valid());

  vfs::VfsSourceReader reader;
  vfs::CookedOrAuthored out;
  CHECK(vfs::read_cooked_or_authored(reader, "/big.nxb", "/big.json", LIMITS,
                                     out) == CookedReadError::CookedTooLarge);
  CHECK(out.bytes.empty());
  CHECK(vfs::read_cooked_or_authored(reader, "/dir.nxb", "/big.json", LIMITS,
                                     out) == CookedReadError::CookedTooLarge);
  CHECK(vfs::describe(CookedReadError::CookedTooLarge, "/big.nxb", "/big.json",
                      "model") ==
        "cooked model '/big.nxb' exceeds its size limit");
}

TEST_CASE("cooked source: the source stands in only where policy allows") {
  scoped_vfs guard;
  vfs::MemoryDevice *mem = vfs::make_memory_device();
  mem->add("/a.json", blob_of("SRC"));
  mem->add("/long.json", blob_of("TOO LONG"));
  mem->add("/empty.json", nx::blob<u8>{});
  REQUIRE(vfs::mount("/", mem, 0).valid());

  vfs::VfsSourceReader reader;
  vfs::CookedOrAuthored out;
  const CookedReadError fallback =
      vfs::read_cooked_or_authored(reader, "/a.nxb", "/a.json", LIMITS, out);
  if constexpr (nx::asset_policy::authored_source_fallback_enabled) {
    REQUIRE(fallback == CookedReadError::None);
    CHECK_FALSE(out.cooked);
    CHECK(text_of(out.bytes) == "SRC");
    CHECK(vfs::read_cooked_or_authored(reader, "/long.nxb", "/long.json",
                                       LIMITS,
                                       out) == CookedReadError::NoAuthored);
    CHECK(vfs::read_cooked_or_authored(reader, "/empty.nxb", "/empty.json",
                                       LIMITS,
                                       out) == CookedReadError::NoAuthored);
    CHECK(vfs::read_cooked_or_authored(reader, "/gone.nxb", "/gone.json",
                                       LIMITS,
                                       out) == CookedReadError::NoAuthored);
  } else {
    CHECK(fallback == CookedReadError::NoCooked);
  }
  CHECK(vfs::read_cooked_or_authored(reader, "/a.nxb", "", LIMITS, out) ==
        CookedReadError::NoCooked);
  CHECK(vfs::describe(CookedReadError::NoCooked, "/a.nxb", "", "model") ==
        "no cooked model at '/a.nxb'");
}

TEST_CASE("cooked source: an async request reads the same as the VFS") {
  scoped_vfs guard;
  vfs::MemoryDevice *mem = vfs::make_memory_device();
  mem->add("/a.nxb", blob_of("COOKED"));
  mem->add("/big.nxb", blob_of("123456789"));
  REQUIRE(vfs::mount("/", mem, 0).valid());

  nx::thread_pool workers(
      {.thread_count = 1, .name = "nx-test-cooked", .blocking_threads = 2});
  vfs::AsyncIoService io(workers);
  auto read = io.async({}, [](vfs::AsyncIoContext &context) {
    vfs::ContextSourceReader reader(context);
    vfs::CookedOrAuthored a;
    vfs::CookedOrAuthored big;
    const CookedReadError first =
        vfs::read_cooked_or_authored(reader, "/a.nxb", "", LIMITS, a);
    const CookedReadError second =
        vfs::read_cooked_or_authored(reader, "/big.nxb", "", LIMITS, big);
    return first == CookedReadError::None && a.cooked &&
           text_of(a.bytes) == "COOKED" &&
           second == CookedReadError::CookedTooLarge && big.bytes.empty();
  });
  CHECK(read.get());
  io.shutdown();
}

TEST_CASE("cooked source: a path naming its bundle never falls back") {
  const vfs::CookedSibling authored = vfs::cooked_sibling("/m/a.model3.json");
  CHECK(authored.cooked_path == "/m/a.model3.json.nxb");
  CHECK(authored.authored_path == "/m/a.model3.json");
  CHECK_FALSE(authored.cooked_only);
  const vfs::CookedSibling cooked = vfs::cooked_sibling("/m/a.model3.json.nxb");
  CHECK(cooked.cooked_path == "/m/a.model3.json.nxb");
  CHECK(cooked.authored_path == "/m/a.model3.json");
  CHECK(cooked.cooked_only);

  scoped_vfs guard;
  vfs::MemoryDevice *mem = vfs::make_memory_device();
  mem->add("/m/a.model3.json", blob_of("SRC"));
  REQUIRE(vfs::mount("/", mem, 0).valid());
  vfs::VfsSourceReader reader;
  vfs::CookedOrAuthored out;
  CHECK(vfs::read_cooked_or_authored(reader, cooked, LIMITS, out) ==
        CookedReadError::NoCooked);
  CHECK(vfs::read_cooked_or_authored(reader, authored, LIMITS, out) ==
        (nx::asset_policy::authored_source_fallback_enabled
             ? CookedReadError::None
             : CookedReadError::NoCooked));
}
