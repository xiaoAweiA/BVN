#pragma once

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace bvn {
// Installed only on the original application's classes in the root domain.
// Child SWFs keep their own classes and controller implementations.
void bindModEffects(uint64_t cls, const std::string& owner,
                    const std::vector<std::tuple<std::string,int,uint64_t>>& methods);
} // namespace bvn
