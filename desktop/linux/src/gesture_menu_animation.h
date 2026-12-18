#pragma once
#include "gesture_tracker.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace voicestick {

struct GestureMenuAnimation {
    struct Tile {
        float scale = 0.72f;
        float alpha = 0.0f;
        float lift = -8.0f;
    };
    std::array<Tile, 7> tiles{};
    float progress = 0.08f;
    float pointer = 0.0f;
    float closing_ms = 0.0f;
    bool closing = false;
    bool confirmed = false;

    float Opacity() const {
        float alpha = progress;
        for (const auto& tile : tiles)
            alpha = std::max(alpha, tile.alpha);
        return alpha;
    }

    bool Finished() const { return closing && closing_ms >= (confirmed ? 200.0f : 120.0f); }

    void Advance(float ms, GestureAction selected, float target_pointer) {
        const auto ease = [ms](float rate) { return 1.0f - std::pow(1.0f - rate, ms * 0.06f); };
        if (closing)
            closing_ms += ms;
        progress += ((closing ? 0.0f : 1.0f) - progress) * ease(closing ? 0.30f : 0.20f);
        pointer += (target_pointer - pointer) * ease(0.36f);
        const float motion = ease(closing ? 0.28f : 0.22f);
        const float fade = ease(closing ? 0.26f : 0.20f);
        for (int i = 0; i < 7; ++i) {
            const bool active = i == static_cast<int>(selected) + 3;
            Tile target;
            if (closing) {
                if (confirmed && active)
                    target = {1.28f, progress, 14.0f};
            } else if (active) {
                target = i == 3 ? Tile{1.10f, 1.0f, 4.0f} : Tile{1.18f, 1.0f, 10.0f};
            } else {
                target = {0.92f, i == 3 ? 0.66f : 0.64f, 0.0f};
            }
            auto& tile = tiles[static_cast<std::size_t>(i)];
            tile.scale += (target.scale - tile.scale) * motion;
            tile.lift += (target.lift - tile.lift) * motion;
            tile.alpha += (target.alpha - tile.alpha) * fade;
        }
    }
};

} // namespace voicestick
