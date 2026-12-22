#pragma once

#include <string_view>

namespace orbit {

// Build label printed on the "[startup]" log line of Host and Client. R5.3 binaries still printed the
// hard-coded "R4.3.3" from the R4.3.3 incident build; the label now lives in one place.
inline constexpr std::string_view kBuildLabel = "R9.1";

}  // namespace orbit
