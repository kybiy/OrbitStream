#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

#include "core/Result.h"

namespace orbit::platform {

// Loads an image file (.png, .jpg, .bmp) via Windows Imaging Component (WIC)
// and returns valid PNG bytes guaranteed to fit within `maxBytes` (proportionally
// scaled down if necessary) so cover artwork always fits within the protocol limit.
[[nodiscard]] Result<std::vector<std::uint8_t>> LoadAndNormalizeCoverPng(const std::filesystem::path& imagePath,
                                                                         std::size_t maxBytes = 64 * 1024);

}  // namespace orbit::platform
