#include "swkbd_helper.hpp"

#include <switch.h>
#include <vector>

namespace swkbd_helper {

bool promptText(const std::string& header,
                const std::string& subText,
                const std::string& initialValue,
                std::string& outValue,
                bool isPassword,
                bool numericOnly,
                int maxLength) {
    SwkbdConfig kbd;
    Result rc = swkbdCreate(&kbd, 0);
    if (R_FAILED(rc)) {
        return false;
    }

    // Always use PresetDefault so users can clearly verify uppercase/lowercase/symbols
    // in camera access keys (e.g. Intelbras Mibo labels) without blind typos.
    (void)isPassword;
    swkbdConfigMakePresetDefault(&kbd);

    if (numericOnly) {
        swkbdConfigSetType(&kbd, SwkbdType_NumPad);
    } else {
        swkbdConfigSetType(&kbd, SwkbdType_Normal);
    }

    swkbdConfigSetHeaderText(&kbd, header.c_str());
    if (!subText.empty()) {
        swkbdConfigSetSubText(&kbd, subText.c_str());
    }
    if (!initialValue.empty()) {
        swkbdConfigSetInitialText(&kbd, initialValue.c_str());
    }
    swkbdConfigSetOkButtonText(&kbd, "OK");
    swkbdConfigSetBlurBackground(&kbd, 1);

    if (maxLength < 1) maxLength = 1;
    if (maxLength > 500) maxLength = 500;
    swkbdConfigSetStringLenMax(&kbd, static_cast<u32>(maxLength));
    swkbdConfigSetStringLenMin(&kbd, 0);

    std::vector<char> buf(static_cast<std::size_t>(maxLength) + 1, '\0');
    rc = swkbdShow(&kbd, buf.data(), buf.size());
    swkbdClose(&kbd);

    if (R_SUCCEEDED(rc)) {
        outValue = std::string(buf.data());
        return true;
    }
    return false;
}

} // namespace swkbd_helper
