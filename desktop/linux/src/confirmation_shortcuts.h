#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace voicestick {

struct ConfirmationShortcuts {
    std::string cancel;
    std::string send;

    bool operator==(const ConfirmationShortcuts&) const = default;

    static ConfirmationShortcuts ForDevice(std::string_view hardware,
                                           const std::vector<std::string>& buttons,
                                           bool allow_shake_cancel = true) {
        ConfirmationShortcuts shortcuts;
        if (allow_shake_cancel && (hardware == "magiclick_2p5" || hardware == "stick_s3")) {
            shortcuts.cancel = "Shake";
        } else {
            for (const auto& b : buttons) {
                if (b == "secondary") {
                    shortcuts.cancel = "Side";
                    break;
                }
            }
        }
        for (const auto& b : buttons) {
            if (b == "primary") {
                shortcuts.send = "Main";
                break;
            }
        }
        return shortcuts;
    }
};

} // namespace voicestick
