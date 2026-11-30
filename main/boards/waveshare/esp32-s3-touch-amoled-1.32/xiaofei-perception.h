#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace xiaofei {

enum class Presence : uint8_t { Idle, Curious, Happy, Surprised };

struct PerceptionConfig {
    static constexpr int kNearMm = 150;
    static constexpr int kWelcomeMm = 450;
    static constexpr int kAwayMm = 800;
    static constexpr int kHysteresisMm = 25;
    static constexpr int kMinValidMm = 20;
    static constexpr int kMaxValidMm = 2000;
    static constexpr int kConfirmSamples = 3;
    static constexpr int kMissingSamples = 5;
    static constexpr int kKeepHistoryMisses = 2;
    static constexpr int kTimeoutLimit = 3;
    static constexpr int kTimingBudgetUs = 66000;
    static constexpr int kSamplePeriodMs = 250;
    static constexpr int kRetryMs = 3000;
    static constexpr size_t kMedianSamples = 3;
};

class Perception {
public:
    Presence state() const { return state_; }
    uint16_t distance_mm() const { return distance_mm_; }
    bool confirmed_no_target() const { return missing_ >= PerceptionConfig::kMissingSamples; }

    void OnDistance(uint16_t mm) {
        if (mm < PerceptionConfig::kMinValidMm || mm > PerceptionConfig::kMaxValidMm) {
            OnNoTarget();
            return;
        }
        missing_ = 0;
        window_[next_] = mm;
        next_ = (next_ + 1) % window_.size();
        count_ = std::min(count_ + 1, window_.size());
        if (count_ < window_.size()) return;
        auto sorted = window_;
        std::sort(sorted.begin(), sorted.end());
        distance_mm_ = sorted[sorted.size() / 2];
        const auto next_state = Classify(distance_mm_);
        if (next_state != candidate_) {
            candidate_ = next_state;
            confirmations_ = 0;
        }
        if (candidate_ != state_ && ++confirmations_ >= PerceptionConfig::kConfirmSamples) {
            state_ = candidate_;
            confirmations_ = 0;
        }
    }

    void OnNoTarget() {
        if (missing_ < PerceptionConfig::kMissingSamples) ++missing_;
        distance_mm_ = 0;
        candidate_ = state_;
        confirmations_ = 0;
        if (missing_ > PerceptionConfig::kKeepHistoryMisses) ResetWindow();
        if (missing_ >= PerceptionConfig::kMissingSamples) state_ = Presence::Idle;
    }

    void ResetWindow() {
        count_ = next_ = 0;
        candidate_ = state_;
        confirmations_ = 0;
        distance_mm_ = 0;
    }

private:
    Presence Classify(int mm) const {
        using C = PerceptionConfig;
        const int h = C::kHysteresisMm;
        if (state_ == Presence::Surprised && mm < C::kNearMm + h) return state_;
        if (state_ == Presence::Happy && mm >= C::kNearMm - h && mm < C::kWelcomeMm + h) return state_;
        if (state_ == Presence::Curious && mm >= C::kWelcomeMm - h && mm <= C::kAwayMm + h) return state_;
        if (state_ == Presence::Idle && mm > C::kAwayMm - h) return state_;
        if (mm < C::kNearMm) return Presence::Surprised;
        if (mm < C::kWelcomeMm) return Presence::Happy;
        if (mm <= C::kAwayMm) return Presence::Curious;
        return Presence::Idle;
    }

    std::array<uint16_t, PerceptionConfig::kMedianSamples> window_{};
    size_t count_ = 0;
    size_t next_ = 0;
    uint16_t distance_mm_ = 0;
    int missing_ = 0;
    int confirmations_ = 0;
    Presence state_ = Presence::Idle;
    Presence candidate_ = Presence::Idle;
};

inline const char* Emotion(Presence state) {
    switch (state) {
        case Presence::Curious: return "thinking";
        case Presence::Happy: return "happy";
        case Presence::Surprised: return "surprised";
        case Presence::Idle: return "neutral";
    }
    return "neutral";
}

}  // namespace xiaofei
