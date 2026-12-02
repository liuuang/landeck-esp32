#include "audio_level.h"

AudioLevel audioLevel;

void AudioLevel::publishPeak(uint32_t peak, uint32_t now) {
  const uint8_t level = peak >= 32640 ? 255 : static_cast<uint8_t>((peak + 64) / 128);
  m_sequence.fetch_add(1);
  m_level.store(level);
  m_at.store(now);
  m_sequence.fetch_add(1);
}

void AudioLevel::publishPcm(const int16_t* samples, size_t count, uint32_t now) {
  uint32_t peak = 0;
  for (size_t i = 0; i < count; ++i) {
    const int32_t sample = samples[i];
    const uint32_t magnitude = sample < 0 ? -sample : sample;
    if (magnitude > peak) peak = magnitude;
  }
  publishPeak(peak, now);
}

AudioLevel::Sample AudioLevel::latest() const {
  const uint32_t before = m_sequence.load();
  Sample measured;
  if (before & 1U) return measured;
  measured.level = m_level.load();
  measured.at = m_at.load();
  if (m_sequence.load() != before) return Sample();
  return measured;
}
