#pragma once

#include <stdint.h>

class PcmWriteProgress {
public:
  void start(uint32_t frames) { m_frames = frames; m_offset = 0; }
  void clear() { start(0); }
  uint32_t offset() const { return m_offset; }
  uint32_t remaining() const { return m_frames - m_offset; }
  void advance(uint32_t frames) {
    m_offset += frames < remaining() ? frames : remaining();
  }

private:
  uint32_t m_frames = 0;
  uint32_t m_offset = 0;
};
