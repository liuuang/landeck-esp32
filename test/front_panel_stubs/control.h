#pragma once

#include "Arduino.h"
#include <vector>

class ControlPanel {
public:
  enum class Action { Toggle, Stop, SelectPhone, SelectRadio };
  struct Event {
    Action action;
    uint32_t at;
  };

  bool radio = false;
  bool radioAvailable = true;
  bool hasStations = true;
  bool hasPhoneTrack = true;
  bool playing = true;
  bool canGoNext = true;
  bool canGoPrevious = true;
  std::vector<Event> events;

  bool panelRadioMode() const { return radio; }
  bool panelRadioAvailable() const { return radioAvailable; }
  bool panelRadioHasStations() const { return hasStations; }
  bool panelSetRadioMode(bool selectRadio) {
    events.push_back({selectRadio ? Action::SelectRadio : Action::SelectPhone, panelNow});
    radio = selectRadio;
    playing = radio && hasStations;
    return true;
  }
  bool panelToggle() {
    events.push_back({Action::Toggle, panelNow});
    if (radio ? !hasStations : !hasPhoneTrack) return false;
    playing = !playing;
    return true;
  }
  bool panelStop() {
    events.push_back({Action::Stop, panelNow});
    playing = false;
    return true;
  }
  bool panelNext() { return canGoNext; }
  bool panelPrevious() { return canGoPrevious; }
  bool panelVolume(int) { return true; }
  int panelVolumePct() const { return 30; }
  bool panelMuted() const { return false; }
  const char* panelStateLabel() const { return playing ? "PLAYING" : "READY"; }
  bool panelPlaybackRecovering() const { return false; }
  bool panelPlaybackRecoveryFailed() const { return false; }
  bool panelRadioFailed() const { return false; }
  bool panelRadioReconnecting() const { return false; }
  String panelRadioStationName() const { return hasStations ? "Test station" : ""; }
};
