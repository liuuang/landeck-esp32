#pragma once

#include <cstdint>

enum class OledSaverKind { Fish, Life, Imported };
inline struct {
  int stops = 0;
  OledSaverKind kind() const { return OledSaverKind::Fish; }
  uint32_t revision() const { return 0; }
  void start(uint32_t) {}
  void stop() { ++stops; }
  const uint8_t* tick(uint32_t, uint8_t) { return nullptr; }
} oledSavers;
