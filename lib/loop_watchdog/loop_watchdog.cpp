#include "loop_watchdog.h"

#include <Arduino.h>
#include <atomic>

#include "esp_attr.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "logx.h"

namespace {

constexpr uint32_t PollMs = 250;
constexpr uint32_t LoopTimeoutMs = 20000;
constexpr uint32_t StableBootMs = 120000;
constexpr uint32_t LockoutStreak = 2;

// Keep the validity tag, streak and timeout marker in one aligned RTC write.
constexpr uint32_t StreakMask = 0x3;
constexpr uint32_t LoopTimeoutFlag = 0x4;
constexpr uint32_t StateMask = StreakMask | LoopTimeoutFlag;
constexpr uint32_t StateTag = 0x4c445700;
RTC_NOINIT_ATTR volatile uint32_t retainedState;

std::atomic<uint32_t> lastProgressMs{0};

#if defined(LANDECK_OTA_OFFLINE) && LANDECK_OTA_OFFLINE
std::atomic<bool> supervisorReady{false};
#endif

uint32_t loadState() {
  const uint32_t raw = retainedState;
  if ((raw & ~StateMask) != StateTag || (raw & StreakMask) > LockoutStreak) return 0;
  return raw & StateMask;
}

void saveState(uint32_t state) {
  retainedState = StateTag | state;
  std::atomic_thread_fence(std::memory_order_seq_cst);
}

bool isWatchdogReset(esp_reset_reason_t reason, bool loopTimedOut) {
  switch (reason) {
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
      return true;
    case ESP_RST_UNKNOWN:
    case ESP_RST_PANIC:
      return loopTimedOut;
    default:
      return false;
  }
}

void superviseLoop(void*) {
  const esp_err_t result = esp_task_wdt_add(nullptr);
  if (result != ESP_OK) {
    LOGE("[WDT] Could not subscribe loop supervisor: %s\n", esp_err_to_name(result));
    vTaskDelete(nullptr);
    return;
  }

  const uint32_t startedAt = millis();
  uint32_t streak = loadState() & StreakMask;
#if defined(LANDECK_OTA_OFFLINE) && LANDECK_OTA_OFFLINE
  supervisorReady.store(true, std::memory_order_relaxed);
#endif

  for (;;) {
    const uint32_t progress = lastProgressMs.load(std::memory_order_relaxed);
    const uint32_t now = millis();
    if (now - progress >= LoopTimeoutMs) {
      // Preserve the cause even if the panic handler reports a generic reset reason.
      saveState(streak | LoopTimeoutFlag);
      // Leave the existing TWDT configured and let it reset the device.
      for (;;) vTaskDelay(pdMS_TO_TICKS(PollMs));
    }
    if (streak && now - startedAt >= StableBootMs && now - progress <= PollMs) {
      streak = 0;
      saveState(0);
    }
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(PollMs));
  }
}

#if defined(LANDECK_OTA_OFFLINE) && LANDECK_OTA_OFFLINE
void pollDevelopmentFault() {
  constexpr char Command[] = "WDT_TEST_HANG";
  constexpr size_t CommandLength = sizeof(Command) - 1;
  static size_t matched = 0;
  static bool invalidLine = false;

  for (unsigned int remaining = 32; remaining; --remaining) {
    const int value = Serial.read();
    if (value < 0) return;
    if (value == '\r' || value == '\n') {
      const bool trigger = !invalidLine && matched == CommandLength;
      matched = 0;
      invalidLine = false;
      if (!trigger) continue;

      if (!supervisorReady.load(std::memory_order_relaxed)) {
        LOGW("[WDT] Test ignored: supervisor unavailable\n");
        return;
      }
      LOGW("[WDT] Development test: suspending loop progress\n");
      for (;;) vTaskDelay(pdMS_TO_TICKS(PollMs));
    }
    if (matched == CommandLength || value != Command[matched]) {
      invalidLine = true;
    } else {
      ++matched;
    }
  }
}
#endif

}  // namespace

namespace LoopWatchdog {

bool prepareBoot() {
  const esp_reset_reason_t reason = esp_reset_reason();
  const uint32_t previous = loadState();
  const bool loopTimedOut = (previous & LoopTimeoutFlag) != 0;
  uint32_t streak = 0;
  if (isWatchdogReset(reason, loopTimedOut)) {
    streak = (previous & StreakMask) + 1;
    if (streak > LockoutStreak) streak = LockoutStreak;
  }
  saveState(streak);
  if (streak) {
    LOGW("[WDT] Watchdog reset reason=%d, loop timeout=%s, streak=%u\n",
         static_cast<int>(reason), loopTimedOut ? "yes" : "no", static_cast<unsigned>(streak));
  }
  if (streak >= LockoutStreak) {
    LOGW("[WDT] Repeated resets: autoplay suspended for this boot\n");
    return false;
  }
  return true;
}

void begin() {
  lastProgressMs.store(millis(), std::memory_order_relaxed);
  if (xTaskCreatePinnedToCore(superviseLoop, "user_loop_wdt", 3072, nullptr,
                             tskIDLE_PRIORITY + 1, nullptr, 0) != pdPASS) {
    LOGE("[WDT] Could not start loop supervisor\n");
  }
}

void progress() {
  lastProgressMs.store(millis(), std::memory_order_relaxed);
#if defined(LANDECK_OTA_OFFLINE) && LANDECK_OTA_OFFLINE
  pollDevelopmentFault();
#endif
}

}  // namespace LoopWatchdog
