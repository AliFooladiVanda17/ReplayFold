#pragma once

#include <string_view>
#include <vector>

namespace replayfold::studio {

int HandleStudioSummary(const std::vector<std::string_view>& args);
int HandleStudioBlocks(const std::vector<std::string_view>& args);
int HandleStudioRange(const std::vector<std::string_view>& args);

}  // namespace replayfold::studio
