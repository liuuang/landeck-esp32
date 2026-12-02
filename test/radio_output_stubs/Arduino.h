#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>

using String = std::string;
using std::min;
using std::max;
inline void* ps_malloc(size_t size) { return std::malloc(size); }

template<class T, class Bound>
T constrain(T value, Bound lower, Bound upper) {
  return std::clamp(value, T(lower), T(upper));
}

struct SerialPort {
  template<class... Args>
  void printf(const char*, Args...) {}
};
inline SerialPort Serial;

using portMUX_TYPE = int;
constexpr portMUX_TYPE portMUX_INITIALIZER_UNLOCKED = 0;
inline void portENTER_CRITICAL(portMUX_TYPE*) {}
inline void portEXIT_CRITICAL(portMUX_TYPE*) {}
inline uint32_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
constexpr uint32_t portTICK_PERIOD_MS = 1;
constexpr int pdPASS = 1;
using TaskHandle_t = void*;
using TaskFunction_t = void (*)(void*);
int xTaskCreatePinnedToCore(TaskFunction_t, const char*, uint32_t, void*, int, TaskHandle_t*, int);
inline void vTaskDelete(TaskHandle_t) {}
void vTaskDelay(uint32_t ms);
uint32_t millis();
uint32_t micros();
