#pragma once

#include <string>

namespace swkbd_helper {

// Shows Nintendo Switch native on-screen keyboard.
// Returns true if confirmed (OK), false if cancelled or unavailable.
bool promptText(const std::string& header,
                const std::string& subText,
                const std::string& initialValue,
                std::string& outValue,
                bool isPassword = false,
                bool numericOnly = false,
                int maxLength = 255);

} // namespace swkbd_helper
