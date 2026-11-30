#pragma once

#include <cstdint>

namespace xiaofei {

struct BehaviorConfig {
    static constexpr int kGreetingNearMm = 350;
    static constexpr int64_t kDwellUs = 2000000;
    static constexpr int64_t kCooldownUs = 60000000;
    static constexpr int64_t kQuietAfterUs = 10000000;
    static constexpr int64_t kResetAfterAwayUs = 2000000;
};

enum class TargetEvent { None, Enter, Dwell, Cooldown, Leave, Reenter, Quiet, Reset };

struct BehaviorUpdate {
    TargetEvent event = TargetEvent::None;
    bool greet = false;
};

class Behavior {
public:
    bool target_present() const { return present_; }

    BehaviorUpdate Observe(bool present, bool near, int64_t now) {
        using C = BehaviorConfig;
        if (!present) {
            Suspend();
            if (present_) {
                present_ = false;
                away_since_ = now;
                return {TargetEvent::Leave};
            }
            if (session_open_ && now - away_since_ >= C::kResetAfterAwayUs) {
                session_open_ = false;
                return {TargetEvent::Reset};
            }
            return {};
        }
        if (!present_) {
            const bool reentry = seen_target_;
            seen_target_ = true;
            present_ = true;
            if (!session_open_ || now - away_since_ >= C::kResetAfterAwayUs) {
                session_open_ = true;
                greeting_decided_ = false;
                quiet_ = false;
                present_since_ = now;
            }
            if (near) near_since_ = now;
            return {reentry ? TargetEvent::Reenter : TargetEvent::Enter};
        }
        if (greeting_decided_ && !quiet_ && now - present_since_ >= C::kQuietAfterUs) {
            quiet_ = true;
            return {TargetEvent::Quiet};
        }
        if (!near) {
            Suspend();
            return {};
        }
        if (near_since_ < 0) near_since_ = now;
        if (!greeting_decided_ && !quiet_ && now - near_since_ >= C::kDwellUs) {
            greeting_decided_ = true;
            return now >= cooldown_until_ ? BehaviorUpdate{TargetEvent::Dwell, true}
                                          : BehaviorUpdate{TargetEvent::Cooldown};
        }
        return {};
    }

    void Suspend() { near_since_ = -1; }

    void StartCooldown(int64_t now) { cooldown_until_ = now + BehaviorConfig::kCooldownUs; }

    void SensorUnavailable() {
        Suspend();
        present_ = false;
        session_open_ = false;
    }

private:
    bool seen_target_ = false;
    bool present_ = false;
    bool session_open_ = false;
    bool greeting_decided_ = false;
    bool quiet_ = false;
    int64_t present_since_ = 0;
    int64_t near_since_ = -1;
    int64_t away_since_ = 0;
    int64_t cooldown_until_ = 0;
};

inline const char* TargetEventName(TargetEvent event) {
    switch (event) {
        case TargetEvent::None: return "none";
        case TargetEvent::Enter: return "enter";
        case TargetEvent::Dwell: return "dwell";
        case TargetEvent::Cooldown: return "cooldown";
        case TargetEvent::Leave: return "leave";
        case TargetEvent::Reenter: return "reenter";
        case TargetEvent::Quiet: return "quiet";
        case TargetEvent::Reset: return "reset";
    }
    return "unknown";
}

}  // namespace xiaofei
