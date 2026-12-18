#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>

namespace voicestick {

// Signed slots run left to right. The center is always safe to release.
enum class GestureAction { Games = -3, Chrome, Restore, Cancel, Switch, Pin, Translate };

class GestureTracker {
    // Match the Linux menu's angular range and selection thresholds.
    static constexpr double kCenterHalf = 9.0;
    static constexpr double kStep = 13.0;
    static constexpr double kHysteresis = 2.6;
    static constexpr double kMaxAngle = 45.0;

    struct Vector {
        double x, y, z;
        double Dot(Vector b) const { return x * b.x + y * b.y + z * b.z; }
        Vector Cross(Vector b) const { return {y * b.z - z * b.y, z * b.x - x * b.z, x * b.y - y * b.x}; }
        Vector operator*(double k) const { return {x * k, y * k, z * k}; }
        Vector operator+(Vector b) const { return {x + b.x, y + b.y, z + b.z}; }
        double Length() const { return std::sqrt(Dot(*this)); }
        Vector Unit() const { return *this * (1 / std::max(1e-6, Length())); }
    };
    struct Peak {
        uint32_t ms;
        Vector value;
    };
    std::deque<Peak> peaks_;
    std::optional<Peak> previous_horizontal_;
    bool single_swing_ = false;
    std::optional<uint32_t> positive_, negative_, first_, last_, opened_;
    Vector up_{0, 1, 0}, bias_{};
    double filtered_ = 0, derivative_ = 0, degrees_ = 0;
    int slot_ = 0;
    double min_rate_ = 0, max_rate_ = 0, max_accel_ = 0;

    bool Shake(uint32_t ms, Vector horizontal, double rate) {
        min_rate_ = std::min(min_rate_, rate);
        max_rate_ = std::max(max_rate_, rate);
        const double magnitude = horizontal.Length();
        max_accel_ = std::max(max_accel_, magnitude);

        // At 50 Hz a flick can peak in a single sample. For a lighter swing,
        // require two consecutive samples moving in the same direction.
        bool sustained = false;
        if (previous_horizontal_ && magnitude >= .70) {
            const auto& prior = *previous_horizontal_;
            const auto dt = ms - prior.ms;
            const double prior_magnitude = prior.value.Length();
            sustained = dt >= 10 && dt <= 50 && prior_magnitude >= .70 &&
                        std::max(magnitude, prior_magnitude) >= 1.05 &&
                        horizontal.Dot(prior.value) >= .70 * magnitude * prior_magnitude;
        }
        previous_horizontal_ = Peak{ms, horizontal};
        if (magnitude >= 1.80 || sustained) {
            single_swing_ = true;
            return true;
        }

        // Preserve the original back-and-forth acceleration and gyro triggers.
        while (!peaks_.empty() && ms - peaks_.front().ms > 420)
            peaks_.pop_front();
        if (magnitude >= 0.90) {
            for (auto& peak : peaks_) {
                if (ms - peak.ms >= 45 && horizontal.Unit().Dot(peak.value.Unit()) <= -0.35 &&
                    (horizontal + peak.value * -1).Length() >= 2.05)
                    return true;
            }
            if (peaks_.size() >= 24)
                peaks_.pop_front();
            peaks_.push_back({ms, horizontal});
        }
        auto& opposite = rate > 0 ? negative_ : positive_;
        auto& same = rate > 0 ? positive_ : negative_;
        if (std::abs(rate) >= 190 && opposite && ms - *opposite >= 55 && ms - *opposite <= 380)
            return true;
        if (std::abs(rate) >= 275 && (!same || ms - *same > 140))
            same = ms;
        return false;
    }

public:
    bool Visible() const { return opened_.has_value(); }
    GestureAction Selected() const { return static_cast<GestureAction>(slot_); }
    double Pointer() const {
        double a = std::abs(degrees_);
        const double position = a <= kCenterHalf ? a / (2 * kCenterHalf) : 0.5 + (a - kCenterHalf) / kStep;
        return std::copysign(std::min(3., position), degrees_);
    }
    bool SingleSwing() const { return single_swing_; }
    double MaxAcceleration() const { return max_accel_; }
    double MinRate() const { return min_rate_; }
    double MaxRate() const { return max_rate_; }
    void Push(uint32_t ms, double ax, double ay, double az, double gx, double gy, double gz) {
        Vector a{ax, ay, az}, g{gx, gy, gz};
        const auto delta = last_ ? ms - *last_ : 0;
        const double dt = delta && delta < 120 ? delta * 0.001 : 0.02;
        if (!first_) {
            first_ = ms;
            if (a.Length() > 0.1)
                up_ = a.Unit();
        }
        last_ = ms;
        // Track gravity in device coordinates, so a tilted grip still selects horizontally.
        const double error = std::abs(a.Length() - 1);
        if (g.Length() < 4.5 && error < 0.07)
            bias_ = bias_ * 0.98 + g * 0.02;
        g = g + bias_ * -1;
        up_ = (up_ + up_.Cross(g) * (dt * 0.01745329252)).Unit();
        if (error < 0.20 && g.Length() < 140) {
            double gain = dt * (error < 0.06 && g.Length() < 32 ? 2.6 : 0.75);
            up_ = (up_ * (1 - gain) + a.Unit() * gain).Unit();
        }
        double rate = g.Dot(up_) + std::max(0., 0.35 - std::abs(up_.z)) * std::max(0., up_.y) * g.z;
        if (!Visible()) {
            if (ms - *first_ >= 40 && Shake(ms, a + up_ * (-a.Dot(up_)), rate))
                opened_ = ms;
            return;
        }
        if (ms - *opened_ < 280)
            return;
        // One Euro filter followed by an angular velocity dead zone.
        auto alpha = [dt](double hz) { return 1. / (1. + 1. / (6.283185307 * dt * hz)); };
        derivative_ += alpha(1) * ((rate - filtered_) / std::max(0.002, dt) - derivative_);
        filtered_ += alpha(2.2 + 0.05 * std::abs(derivative_)) * (rate - filtered_);
        degrees_ = std::clamp(degrees_ - dt * std::copysign(std::max(0., std::abs(filtered_) - 1.2), filtered_),
                              -kMaxAngle, kMaxAngle);
        auto upper = [](int s) { return s >= 0 ? kCenterHalf + s * kStep : -kCenterHalf + (s + 1) * kStep; };
        while (slot_ < 3 && degrees_ > upper(slot_) + (slot_ ? kHysteresis : 0.))
            ++slot_;
        while (slot_ > -3 && degrees_ < -upper(-slot_) - (slot_ ? kHysteresis : 0.))
            --slot_;
    }
};
} // namespace voicestick
