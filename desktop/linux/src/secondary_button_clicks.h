#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace voicestick {

struct ConfirmationShortcuts {
    std::string cancel;
    std::string send;

    bool operator==(const ConfirmationShortcuts&) const = default;

    static ConfirmationShortcuts ForDevice(std::string_view hardware,
                                           const std::vector<std::string>& buttons) {
        ConfirmationShortcuts shortcuts;
        if (hardware == "magiclick_2p5" || hardware == "stick_s3") {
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

class SecondaryButtonClicks {
public:
    using Scheduler = std::function<void(std::chrono::milliseconds, std::function<void()>)>;

    static constexpr std::uint32_t kDoubleClickIntervalMs = 180;
    static constexpr std::uint32_t kLongPressThresholdMs = 3000;

    explicit SecondaryButtonClicks(Scheduler scheduler = {}) : scheduler_(std::move(scheduler)) {}

    void SetScheduler(Scheduler scheduler) { scheduler_ = std::move(scheduler); }

    void Press(const std::string& device_id, std::uint32_t timestamp_ms, bool can_double_click) {
        auto it = pending_clicks_.find(device_id);
        if (it == pending_clicks_.end()) return;
        auto first = std::move(it->second);
        pending_clicks_.erase(it);
        const std::uint32_t elapsed = static_cast<std::uint32_t>(timestamp_ms - first.release_ms);
        if (can_double_click && elapsed <= kDoubleClickIntervalMs) {
            second_presses_[device_id] = std::move(first);
        } else if (first.perform) {
            first.perform();
        }
    }

    void Release(const std::string& device_id,
                 std::uint32_t timestamp_ms,
                 std::uint32_t duration_ms,
                 std::function<bool()> can_double_click,
                 std::function<void()> on_single_click,
                 std::function<void()> on_double_click) {
        if (auto it = second_presses_.find(device_id); it != second_presses_.end()) {
            auto first = std::move(it->second);
            second_presses_.erase(it);
            if (duration_ms <= kDoubleClickIntervalMs && can_double_click && can_double_click()) {
                if (on_double_click) on_double_click();
                return;
            }
            if (first.perform) first.perform();
        }
        if (duration_ms >= kLongPressThresholdMs) return;
        if (!can_double_click || !can_double_click() || !scheduler_) {
            if (on_single_click) on_single_click();
            return;
        }
        const std::uint64_t token = ++next_token_;
        pending_clicks_[device_id] = PendingClick{
            timestamp_ms,
            token,
            [can_double_click = std::move(can_double_click),
             on_single_click = std::move(on_single_click)] {
                if (can_double_click && can_double_click() && on_single_click) {
                    on_single_click();
                }
            },
        };
        scheduler_(std::chrono::milliseconds(kDoubleClickIntervalMs), [this, device_id, token] {
            auto it = pending_clicks_.find(device_id);
            if (it == pending_clicks_.end() || it->second.token != token) return;
            auto pending = std::move(it->second);
            pending_clicks_.erase(it);
            if (pending.perform) pending.perform();
        });
    }

    void CancelAll() {
        pending_clicks_.clear();
        second_presses_.clear();
    }

    void RemoveDevice(const std::string& device_id) {
        pending_clicks_.erase(device_id);
        second_presses_.erase(device_id);
    }

private:
    struct PendingClick {
        std::uint32_t release_ms = 0;
        std::uint64_t token = 0;
        std::function<void()> perform;
    };

    Scheduler scheduler_;
    std::uint64_t next_token_ = 0;
    std::map<std::string, PendingClick> pending_clicks_;
    std::map<std::string, PendingClick> second_presses_;
};

} // namespace voicestick
