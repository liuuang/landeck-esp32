#pragma once

namespace LoopWatchdog {

// Read the reset cause before starting playback. False suppresses only this boot's autoplay.
bool prepareBoot();
void begin();
void progress();

}  // namespace LoopWatchdog
