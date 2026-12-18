#pragma once
#include "gesture_tracker.h"
#include <array>

namespace voicestick {

struct GestureMenuAnimation {
    struct Tile {
        float scale = .72f;
        float alpha = 0;
        float lift = -8;
    };
    std::array<Tile, 7> tiles{};
    float progress = .08f;
    float pointer = 0;
    float closingMs = 0;
    bool closing = false;
    bool confirmed = false;

    // Keep the confirmed tile visible as the rest of the menu fades.
    float Opacity() const {
        float alpha = progress;
        for (const auto& tile : tiles)
            alpha = std::max(alpha, tile.alpha);
        return alpha;
    }

    bool Finished() const { return closing && closingMs >= (confirmed ? 200.f : 120.f); }

    void Advance(float ms, GestureAction selected, float targetPointer) {
        // Match the macOS 60 Hz easing even when Windows coalesces timer ticks.
        const auto ease = [ms](float rate) { return 1.f - std::pow(1.f - rate, ms * .06f); };
        if (closing)
            closingMs += ms;
        progress += ((closing ? 0.f : 1.f) - progress) * ease(closing ? .32f : .30f);
        pointer += (targetPointer - pointer) * ease(.36f);
        const float motion = ease(.28f), fade = ease(.26f);
        for (int i = 0; i < 7; ++i) {
            const bool active = i == static_cast<int>(selected) + 3;
            Tile target;
            if (closing) {
                if (confirmed && active)
                    target = {1.28f, progress, 14.f};
            } else if (active) {
                target = i == 3 ? Tile{1.10f, 1.f, 4.f} : Tile{1.18f, 1.f, 10.f};
            } else {
                target = {.92f, i == 3 ? .66f : .64f, 0.f};
            }
            auto& tile = tiles[i];
            tile.scale += (target.scale - tile.scale) * motion;
            tile.lift += (target.lift - tile.lift) * motion;
            tile.alpha += (target.alpha - tile.alpha) * fade;
        }
    }
};

} // namespace voicestick
