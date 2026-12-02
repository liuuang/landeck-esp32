#pragma once

#include <array>

constexpr int WL_CONNECTED = 3;
using IPAddress = std::array<int, 4>;
inline struct {
  int status() const { return WL_CONNECTED; }
  IPAddress localIP() const { return {192, 0, 2, 1}; }
} WiFi;
