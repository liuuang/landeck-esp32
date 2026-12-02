#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using std::max;
using std::min;
template <class T> T constrain(T value, T low, T high) { return std::clamp(value, low, high); }

inline uint32_t panelNow;
inline bool panelPins[18];
inline bool panelDisplayPresent;
inline std::string panelDisplayText;
constexpr int LOW = 0;
constexpr int INPUT_PULLUP = 2;
inline uint32_t millis() { return panelNow; }
inline int digitalRead(int pin) { return panelPins[pin] ? LOW : 1; }
inline void pinMode(int, int) {}
inline void delay(int) {}

inline struct {
  template <class... Args> void printf(const char*, Args...) {}
} Serial;

class String : public std::string {
public:
  using std::string::string;
  bool isEmpty() const { return empty(); }
};

using portMUX_TYPE = int;
constexpr portMUX_TYPE portMUX_INITIALIZER_UNLOCKED = 0;
using TaskHandle_t = void*;
