#include "core/foundation/reflection/type.h"

#include "core/foundation/threading/sync.h"

namespace nx::reflect::detail {
namespace {

struct build_state {
  recursive_mutex lock;
  u32 depth = 0;
  vector<std::atomic<bool> *> pending;
};

[[nodiscard]] build_state &state() {
  static build_state s;
  return s;
}

}

build_scope::build_scope() {
  build_state &s = state();
  s.lock.lock();
  ++s.depth;
}

build_scope::~build_scope() {
  build_state &s = state();
  if (--s.depth == 0) {
    for (std::atomic<bool> *ready : s.pending)
      ready->store(true, std::memory_order_release);
    s.pending.clear();
  }
  s.lock.unlock();
}

void build_scope::publish(std::atomic<bool> &ready) {
  state().pending.push_back(&ready);
}

}
