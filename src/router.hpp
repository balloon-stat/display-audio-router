#pragma once

#include <set>
#include <string>
#include <vector>

#include "types.hpp"

namespace dar {

// Returns the single display index that should be selected, or -1 when no
// switch should happen because playback is absent or spans multiple displays.
int singleAudibleDisplay(const std::set<int>& audibleDisplays);

bool parseEdgeAudibleWindows(const std::string& json,
                             std::vector<AudibleWindow>& windows);

}  // namespace dar
