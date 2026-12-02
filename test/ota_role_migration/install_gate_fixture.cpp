#include "settings.h"
#include <Preferences.h>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <ctime>

using TaskHandle_t = void*;
using portMUX_TYPE = int;
#define portMUX_INITIALIZER_UNLOCKED 0

// Seed a verified candidate without starting the ESP network/flash worker.
#define private public
#include "firmware_update.h"
#undef private

namespace {
constexpr auto ExpectedRole = static_cast<DeviceRole>(LANDECK_DEFAULT_ROLE);
uint32_t nowMs = 0;
uint32_t notifications = 0;
uint32_t prepareCalls = 0;
Settings settings;

uint32_t millis() { return nowMs; }
void xTaskNotifyGive(TaskHandle_t) {
  Preferences prefs;
  assert(prefs.begin("app", true));
  assert(prefs.getUChar("role", 255) == static_cast<uint8_t>(ExpectedRole));
  ++notifications;
}
void configTime(int, int, const char*, const char*) { assert(false); }

bool prepareRole() {
  ++prepareCalls;
  return settings.saveRole(settings.role());
}
}

bool FirmwareUpdate::enabled() const { return m_enabled.load(); }
bool FirmwareUpdate::busy() const { return m_busy.load(); }
FirmwareUpdate::Status FirmwareUpdate::status() const { return m_status; }
void FirmwareUpdate::publish(State state, const char*, uint8_t, const char*) { m_status.state = state; }
void FirmwareUpdate::finishTrial(bool) { assert(false); }

#define DLNA_OTA_NTP_SERVER "localhost"
#include "install_gate_methods.inc"

int main() {
  assert(settings.begin() && settings.role() == ExpectedRole);
  FirmwareUpdate update;
  update.m_worker = &update;
  update.m_enabled.store(true);
  update.m_bootCheckDue.store(false);
  update.m_lastCheck.store(std::time(nullptr));
  update.m_candidateReady.store(true);
  update.m_prepareInstall = prepareRole;

  auto tickAt = [&](uint32_t at, bool connected = true) {
    nowMs = at;
    update.tick(connected, true, true);
  };
  constexpr uint32_t idleAt = 10 + kIdleMs;
  tickAt(10);
  tickAt(idleAt - 1);
  assert(!update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt);
  assert(update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt + kMaintenanceLeadMs - 1);
  assert(update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt + kMaintenanceLeadMs, false);
  assert(!update.busy() && prepareCalls == 0 && notifications == 0);

  constexpr uint32_t secondStart = idleAt + kMaintenanceLeadMs + 1;
  tickAt(secondStart);
  assert(update.busy() && prepareCalls == 0);
  Preferences::rejectRoleWrite = true;
  constexpr uint32_t failedAt = secondStart + kMaintenanceLeadMs;
  tickAt(failedAt);
  assert(!update.busy() && prepareCalls == 1 && notifications == 0);
  assert(update.status().state == FirmwareUpdate::State::Error);
  assert(update.m_job.load() == FirmwareUpdate::Job::None);

  tickAt(failedAt + kRetryMs - 1);
  assert(!update.busy() && prepareCalls == 1 && notifications == 0);
  Preferences::rejectRoleWrite = false;
  tickAt(failedAt + kRetryMs);
  assert(update.busy() && prepareCalls == 1 && notifications == 0);
  tickAt(failedAt + kRetryMs + kMaintenanceLeadMs);
  assert(update.busy() && prepareCalls == 2 && notifications == 1);
  assert(update.m_job.load() == FirmwareUpdate::Job::Install);

  std::printf("PASS: OTA gate (default role %d), write failure, backoff and install notification\n",
              static_cast<int>(ExpectedRole));
}
