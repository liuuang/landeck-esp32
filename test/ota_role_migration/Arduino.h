#pragma once

#define constrain(value, minimum, maximum) \
  ((value) < (minimum) ? (minimum) : ((value) > (maximum) ? (maximum) : (value)))

inline unsigned long esp_random() { return 12345; }

struct TestSerial {
  template<class... Args>
  void printf(const char*, Args...) {}
};

inline TestSerial Serial;
