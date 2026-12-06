#include "settings.h"
#include <Preferences.h>
#include <cassert>
#include <cstdlib>
#include <cstring>

static void testCastRadioDelay(Settings& settings) {
  Preferences prefs;
  assert(prefs.begin("app", false));
  constexpr uint16_t defaultSeconds = 10;
  assert(settings.castRadioDelaySeconds() == defaultSeconds);
  assert(!prefs.isKey("castRadioDelay"));
  assert(settings.get().volumePct == 30);
  settings.mutableGet().volumePct = 47;
  assert(settings.save());

  Settings restarted;
  assert(restarted.begin() && restarted.castRadioDelaySeconds() == defaultSeconds);
  assert(!prefs.isKey("castRadioDelay"));
  assert(restarted.saveCastRadioDelaySeconds(0));
  assert(prefs.isKey("castRadioDelay"));
  assert(prefs.getUShort("castRadioDelay", defaultSeconds) == 0);
  assert(restarted.begin() && restarted.castRadioDelaySeconds() == 0);
  assert(restarted.saveCastRadioDelaySeconds(45));
  assert(restarted.begin() && restarted.castRadioDelaySeconds() == 45);
  assert(restarted.get().volumePct == 47);
  assert(restarted.role() == settings.role());
  Preferences::rejectCastRadioDelayWrite = true;
  assert(restarted.saveCastRadioDelaySeconds(45));
  assert(!restarted.saveCastRadioDelaySeconds(60));
  assert(restarted.castRadioDelaySeconds() == 45);
  assert(prefs.getUShort("castRadioDelay", 0) == 45);
  Preferences::rejectCastRadioDelayWrite = false;

  constexpr uint16_t maxSeconds = Settings::CastRadioDelayMaxSeconds;
  assert(restarted.saveCastRadioDelaySeconds(maxSeconds));
  assert(!restarted.saveCastRadioDelaySeconds(maxSeconds + 1));
  assert(restarted.begin() && restarted.castRadioDelaySeconds() == maxSeconds);
  assert(prefs.putUShort("castRadioDelay", maxSeconds + 1) == sizeof(maxSeconds));
  assert(restarted.begin() && restarted.castRadioDelaySeconds() == defaultSeconds);

  assert(restarted.saveCastRadioDelaySeconds(120));
  assert(restarted.factoryReset() && restarted.castRadioDelaySeconds() == defaultSeconds);
  assert(!prefs.isKey("castRadioDelay"));
  assert(restarted.begin() && restarted.castRadioDelaySeconds() == defaultSeconds);
  assert(restarted.get().volumePct == 30);
}

int main(int argc, char** argv) {
  assert(argc >= 3);
  Settings settings;
  assert(settings.begin());
  assert(static_cast<int>(settings.role()) == std::atoi(argv[2]));

  const char* action = argv[1];
  if (std::strcmp(action, "read") == 0) return 0;
  if (std::strcmp(action, "cast-delay") == 0) {
    testCastRadioDelay(settings);
    return 0;
  }
  if (std::strcmp(action, "select") == 0) {
    assert(argc == 4);
    assert(settings.saveRole(static_cast<DeviceRole>(std::atoi(argv[3]))));
    return 0;
  }

  const bool rejectWrite = std::strcmp(action, "reject-prepare") == 0;
  assert(rejectWrite || std::strcmp(action, "prepare") == 0);
  Preferences::rejectRoleWrite = rejectWrite;
  // FirmwareUpdate's prepare callback saves the active role and returns success
  // to its main-loop install gate. Exercise the same undecorated Settings call.
  assert(settings.saveRole(settings.role()) == !rejectWrite);
}
