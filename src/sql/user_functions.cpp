#include "sql/user_functions.h"

namespace sqlio {
namespace sql {

std::string FunctionRegistry::key(std::string_view name) {
  std::string k(name);
  for (char& c : k) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return k;
}

std::shared_ptr<const FunctionDef> FunctionRegistry::find(std::string_view name, int n) const {
  const std::string k = key(name);
  auto exact = functions_.find({k, n});
  if (exact != functions_.end()) return exact->second;
  auto any = functions_.find({k, -1});
  if (any != functions_.end()) return any->second;
  return nullptr;
}

bool FunctionRegistry::has_name(std::string_view name) const {
  const std::string k = key(name);
  auto it = functions_.lower_bound({k, -1});
  return it != functions_.end() && it->first.first == k;
}

bool FunctionRegistry::has(std::string_view name, int arguments) const {
  return functions_.count({key(name), arguments}) != 0;
}

std::shared_ptr<const FunctionDef> FunctionRegistry::put(FunctionDef def) {
  // Finish all allocations before replacing a live definition. A failed
  // insertion must not leave an empty entry hiding a variadic overload.
  auto next = std::make_shared<const FunctionDef>(std::move(def));
  auto& slot = functions_[{key(next->name), next->arguments}];
  slot.swap(next);
  ++version_;
  return next;
}

void FunctionRegistry::hide(std::string_view name, int arguments) {
  FunctionDef removed;
  removed.name = std::string(name);
  removed.arguments = arguments;
  put(std::move(removed));
}

std::shared_ptr<const FunctionDef> FunctionRegistry::remove(std::string_view name, int arguments) {
  auto it = functions_.find({key(name), arguments});
  if (it == functions_.end()) return nullptr;
  FunctionDef removed;
  removed.name = it->second->name;
  removed.arguments = arguments;
  return put(std::move(removed));
}

}  // namespace sql
}  // namespace sqlio
