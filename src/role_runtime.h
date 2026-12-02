#pragma once

#include <Arduino.h>

class SourceURL;
class Distribute;

namespace LanDeckNetwork {
constexpr uint16_t audioPort = 12346;
constexpr uint16_t registrationPort = 12345;
constexpr uint16_t controlPort = 12347;
constexpr int maxReceivers = 15;
}

namespace LanDeckHost {
bool begin(SourceURL& source);
void setNetworkEnabled(bool enabled);
void setVolumePct(int value);
void loop();
Distribute* distribution();
uint32_t sendFailures();
bool takeTrackEnded();
}

namespace LanDeckReceiver {
struct Stats {
  uint32_t bufferMs = 0;
  uint32_t under = 0;
  uint32_t rebufferCount = 0;
  uint32_t shortWrites = 0;
  uint32_t zeroWrites = 0;
  uint32_t outputGapMaxUs = 0;
  uint32_t pendingBytes = 0;
  uint32_t sequenceGaps = 0;
  uint32_t offsetGaps = 0;
  uint32_t outOfOrder = 0;
  uint32_t ringDrops = 0;
};

bool begin(int volumePct);
void setNetworkEnabled(bool enabled);
void loop();
bool isPlaying();
bool idleForUpdate();
int volumePct();
void setVolumePct(int value);
uint32_t sampleRate();
String hostAddress();
Stats stats();
}
