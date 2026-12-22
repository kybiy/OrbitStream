#pragma once

#include <cstdint>
#include <string>

namespace orbit::host {

// Shows a top-most Windows dialog asking the local user whether an
// authenticated client may view the screen. Defaults to "deny" when the user
// does not answer within `timeoutSeconds`. Blocks the calling thread.
[[nodiscard]] bool AskLocalUserConsent(const std::string& clientName, const std::string& peer,
                                       std::uint32_t timeoutSeconds = 30);

}  // namespace orbit::host
