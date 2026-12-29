#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace bvn {
// Called only for an explicit folder or SWF import. Regular launches
// go directly to the native game and do not require a Python process.
std::string importModAssets(const std::vector<std::filesystem::path>& sources, bool visible, std::string& profile);
}
