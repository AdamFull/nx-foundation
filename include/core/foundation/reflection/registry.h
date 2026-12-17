#pragma once

#include "core/foundation/reflection/type.h"

namespace nx::reflect {

class type_registry {
public:
  [[nodiscard]] static type_registry &instance();

  void add(const type_info &type);
  template <class T> void add() { add(type_of<T>()); }
  /// Undoes an add of this very description, as a module does before unload.
  bool remove(const type_info &type);
  template <class T> bool remove() { return remove(type_of<T>()); }

  [[nodiscard]] const type_info *find(type_id id) const;
  [[nodiscard]] const type_info *find(string_view name) const;

  [[nodiscard]] usize size() const;
  [[nodiscard]] nx::vector<const type_info *> all() const;

private:
  type_registry() = default;
};

}
