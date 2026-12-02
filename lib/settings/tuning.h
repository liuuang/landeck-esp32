#pragma once

#include <stdint.h>

constexpr uint8_t DefaultVolumePct = 30;

namespace PlaybackBuffer {
constexpr uint16_t DefaultTargetMs = 1500;
constexpr uint16_t DefaultStartMs = 350;
}

namespace TuningLimits {
constexpr int BassHz = 120;
constexpr int TrebleHz = 5000;
constexpr int PeakMinHz = BassHz;
constexpr int PeakMaxHz = TrebleHz;
constexpr int EqMinDb = -12;
constexpr int EqMaxDb = 12;
constexpr int PeakMinQ100 = 30;
constexpr int PeakMaxQ100 = 500;
constexpr int GainMinDb = -12;
constexpr int GainMaxDb = 0;
constexpr int LimitMinPct = 50;
constexpr int LimitMaxPct = 95;
constexpr float NyquistRatio = 0.45f;
}

struct TuningParameters {
  int8_t bassDb = 0;
  int8_t trebleDb = 0;
  uint16_t peakHz = 1000;
  int8_t peakDb = 0;
  uint16_t peakQ100 = 100;
  int8_t gainCeilDb = -6;
  uint8_t limitThPct = 70;
};
