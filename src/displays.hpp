#pragma once

#include "common.hpp"

namespace dar {

// Returns false when Windows could not enumerate any display. Friendly
// names are best-effort; a failure to obtain one does not fail enumeration.
bool enumerateDisplays(std::vector<DisplayInfo>& displays);
int displayIndexForRect(const std::vector<DisplayInfo>& displays, const Rect& rect);

}  // namespace dar
