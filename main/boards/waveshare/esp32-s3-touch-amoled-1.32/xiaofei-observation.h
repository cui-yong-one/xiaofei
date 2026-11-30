#pragma once

#include <cstdint>

namespace xiaofei {

enum class SensorSource : uint8_t { TimeOfFlight, Radar, ExternalTouch, Fused };
enum class TargetEvidence : uint8_t { Unknown, Absent, Present };
enum class SensorHealth : uint8_t { Available, Unavailable };

struct Observation {
    SensorSource source;
    SensorHealth health;
    TargetEvidence target;
    bool near;
    uint16_t distance_mm;
    int64_t at_us;
};

}  // namespace xiaofei
