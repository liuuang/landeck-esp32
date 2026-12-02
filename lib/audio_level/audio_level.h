#pragma once

#include <atomic>
#include <stddef.h>
#include <stdint.h>

class AudioLevel {
public:
  struct Sample {
    uint8_t level = 0;
    uint32_t at = 0;
  };

  void publishPeak(uint32_t peak, uint32_t now);
  void publishPcm(const int16_t* samples, size_t count, uint32_t now);
  Sample latest() const;

private:
  // The running role supplies a single writer. The panel skips an update if
  // it reads while the audio task is publishing.
  std::atomic<uint32_t> m_sequence{0};
  std::atomic<uint32_t> m_at{0};
  std::atomic<uint8_t> m_level{0};
};

extern AudioLevel audioLevel;
