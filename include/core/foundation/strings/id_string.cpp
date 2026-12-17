#include "core/foundation/strings/id_string.h"

#include "core/foundation/diagnostics/log.h"

namespace nx::detail {

void report_id_string_collision(const u64 id, const string_view kept,
                                const string_view refused,
                                const u64 count) noexcept {
  constexpr u64 REPORTED = 8;
  if (count > REPORTED)
    return;
  loge("id_string: '{:.80}' has the id {:#018x} of '{:.80}', which keeps it{}",
       refused, id, kept,
       count == REPORTED ? "; further collisions are only counted" : "");
}

} // namespace nx::detail
