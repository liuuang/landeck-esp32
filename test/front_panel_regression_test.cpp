#include "front_panel.h"
#include "control.h"
#include "oled_saver.h"

#include <stdexcept>

// NVS is outside this fixture. It applies valid display preferences only.
bool Settings::validDisplay(const DisplaySettings&) { return true; }

namespace {
constexpr int PreviousPin = 15;
constexpr int NextPin = 16;
constexpr int PlayPin = 17;
constexpr uint32_t DebounceMs = 25;
using Action = ControlPanel::Action;

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

const char* actionName(Action action) {
  switch (action) {
    case Action::Toggle: return "toggle";
    case Action::Stop: return "stop";
    case Action::SelectPhone: return "select-phone";
    case Action::SelectRadio: return "select-radio";
  }
  return "unknown";
}

struct PanelFixture {
  explicit PanelFixture(bool startsInRadio = false, bool display = true) {
    panelNow = 0;
    std::fill(std::begin(panelPins), std::end(panelPins), false);
    panelDisplayPresent = display;
    panelDisplayText.clear();
    panelDisplayCommand = 0;
    oledSavers.stops = 0;
    control.radio = startsInRadio;
    DisplaySettings prefs;
    prefs.language = DisplayLanguage::English;
    panel.configure({}, prefs);
    require(panel.begin(1, 2) == display, "OLED setup did not match the fixture");
    tick(0);
  }

  void tick(uint32_t at, bool render = true) {
    panelNow = at;
    panel.pollKeys(&control);
    if (render) panel.showPlayback(control, nullptr);
    while (reported < control.events.size()) {
      const auto& event = control.events[reported++];
      printf(" %s@%lu", actionName(event.action), static_cast<unsigned long>(event.at));
    }
  }

  void edge(uint32_t at, bool down) {
    panelPins[PlayPin] = down;
    tick(at);
  }

  void press(uint32_t at, bool down) {
    edge(at, down);
    tick(at + DebounceMs);
  }

  void click(uint32_t downAt, uint32_t upAt) {
    press(downAt, true);
    press(upAt, false);
  }

  void noPlaybackActions() const {
    require(control.events.empty(), "playback side effect while classifying the gesture");
  }

  void event(size_t index, Action action, uint32_t at) const {
    require(index < control.events.size(), "missing playback side effect");
    require(control.events[index].action == action, "wrong playback side effect");
    require(control.events[index].at == at, "playback side effect at wrong time");
  }

  bool shows(const char* text) const {
    return panelDisplayText.find(text) != std::string::npos;
  }

  FrontPanel panel;
  ControlPanel control;
  size_t reported = 0;
};

void doubleClick(bool radio, bool display = true) {
  PanelFixture f(radio, display);
  f.click(100, 160);
  f.noPlaybackActions();
  f.press(280, true);
  f.noPlaybackActions();
  f.edge(330, false);
  f.tick(354);
  f.noPlaybackActions();
  f.tick(355);
  f.tick(1000);
  f.event(0, radio ? Action::SelectPhone : Action::SelectRadio, 355);
  require(f.control.events.size() == 1, "double-click dispatched more than once");
  require(f.control.radio != radio, "double-click did not change source");
}

void radioToPhone() { doubleClick(true); }
void phoneToRadio() { doubleClick(false); }
void noOled() { doubleClick(false, false); }

void singleClick() {
  for (const bool radio : {false, true}) {
    PanelFixture f(radio);
    f.click(100, 160);
    f.tick(479);
    f.noPlaybackActions();
    f.tick(480);
    f.tick(850);
    f.event(0, Action::Toggle, 480);
    require(f.control.events.size() == 1, "single click dispatched more than once");
  }
}

void withinWindowLateRelease() {
  PanelFixture f(true);
  f.click(100, 160);
  f.edge(479, true);
  f.tick(480);
  f.tick(504);
  f.tick(700);
  f.noPlaybackActions();
  f.edge(710, false);
  f.tick(734);
  f.noPlaybackActions();
  f.tick(735);
  f.event(0, Action::SelectPhone, 735);
  require(f.control.events.size() == 1, "late release dispatched more than once");
}

void outsideWindow() {
  for (const auto secondDown : {480U, 481U}) {
    PanelFixture f;
    f.click(100, 160);
    f.tick(479);
    f.noPlaybackActions();
    f.press(secondDown, true);
    f.press(540, false);
    f.tick(859);
    require(f.control.events.size() == 1, "out-of-window click was grouped");
    f.event(0, Action::Toggle, secondDown);
    f.tick(860);
    f.event(1, Action::Toggle, 860);
    require(f.control.events.size() == 2, "two singles dispatched extra actions");
  }
}

void boundaryBounce() {
  PanelFixture f(true);
  f.click(100, 160);
  f.edge(474, true);
  f.tick(480);
  f.noPlaybackActions();
  f.edge(483, false);
  f.event(0, Action::Toggle, 483);
  f.tick(1000);
  require(f.control.events.size() == 1, "raw bounce counted as a second click");
}

void longPressAndMenuConfirmation() {
  PanelFixture f;
  f.press(100, true);
  f.tick(910);
  f.noPlaybackActions();
  f.press(950, false);
  require(f.shows("Menu"), "long press did not open the menu");
  f.noPlaybackActions();
  f.click(1030, 1090);
  require(f.shows("Network"), "menu confirmation was delayed or skipped");
  f.tick(1500);
  f.noPlaybackActions();
}

void pendingClickThenLongPress() {
  PanelFixture f(true);
  f.click(100, 160);
  f.press(300, true);
  f.tick(900);
  f.noPlaybackActions();
  f.press(1100, false);
  require(f.shows("Menu"), "held second press did not open the menu");
  f.click(1180, 1240);
  f.tick(1500);
  f.noPlaybackActions();
}

void modeChangeDuringGesture() {
  {
    PanelFixture f(true);
    f.click(100, 160);
    f.press(300, true);
    f.control.radio = false;
    f.tick(340);
    f.control.radio = true;
    f.tick(350);
    f.press(370, false);
    f.tick(1000);
    f.noPlaybackActions();
  }
  {
    PanelFixture f(true);
    f.press(100, true);
    f.control.radio = false;
    f.tick(150);
    f.control.radio = true;
    f.tick(160);
    f.press(180, false);
    f.tick(1000);
    f.noPlaybackActions();
  }
  {
    PanelFixture f(true);
    f.click(100, 160);
    f.edge(300, true);
    f.control.radio = false;
    f.tick(310);
    f.tick(325);
    f.press(370, false);
    f.tick(1000);
    f.noPlaybackActions();
  }
}

void temporarySetupDuringGesture() {
  PanelFixture f(true);
  f.click(100, 160);
  // Both transitions occur during the gap between polls.
  f.panel.showSetupUnavailable();
  f.panel.showPlayback(f.control, nullptr);
  f.tick(1000);
  f.noPlaybackActions();
}

void noStation() {
  PanelFixture f;
  f.control.hasStations = false;
  f.click(100, 160);
  f.noPlaybackActions();
  f.click(280, 330);
  f.event(0, Action::SelectRadio, 355);
  require(f.control.events.size() == 1, "empty catalogue triggered extra playback actions");
  require(f.shows("No station") && f.shows("Add station online"), "empty catalogue feedback is missing");
}

void noCastTrack() {
  PanelFixture f(true);
  f.control.hasPhoneTrack = false;
  f.click(100, 160);
  f.noPlaybackActions();
  f.click(280, 330);
  f.event(0, Action::SelectPhone, 355);
  require(!f.control.radio && !f.control.playing && f.control.events.size() == 1,
          "phone mode tried to play an empty selection");
}

void unavailableRadio() {
  PanelFixture f;
  f.control.radioAvailable = false;
  f.click(100, 160);
  f.event(0, Action::Toggle, 185);
  require(f.control.events.size() == 1, "unsupported radio mode altered click dispatch");
}

void unavailableTrackNavigation() {
  for (bool radio : {false, true}) {
    for (int pin : {PreviousPin, NextPin}) {
      PanelFixture f(radio);
      f.control.canGoPrevious = pin != PreviousPin;
      f.control.canGoNext = pin != NextPin;
      panelPins[pin] = true;
      f.tick(100);
      f.tick(100 + DebounceMs);
      const char* expected = radio ? "Cannot change station" : "Change track on phone";
      require(f.shows(expected), "missing navigation feedback");
    }
  }
}

void saverWake() {
  PanelFixture f;
  f.tick(30000);
  const auto stops = oledSavers.stops;
  f.click(30050, 30110);
  require(oledSavers.stops == stops + 1, "first click did not wake the screen saver");
  f.noPlaybackActions();
  f.click(30200, 30260);
  f.tick(30579);
  f.noPlaybackActions();
  f.tick(30580);
  f.event(0, Action::Toggle, 30580);
  require(f.control.events.size() == 1, "wake click entered gesture classification");
}
}

int main() {
  const struct { const char* name; void (*run)(); } cases[] = {
    {"radio -> phone", radioToPhone},
    {"phone -> radio", phoneToRadio},
    {"phone -> radio without OLED", noOled},
    {"single in either mode", singleClick},
    {"second press at 319ms, release after window", withinWindowLateRelease},
    {"second press at 320/321ms", outsideWindow},
    {"raw bounce at the boundary", boundaryBounce},
    {"long press and menu confirmation", longPressAndMenuConfirmation},
    {"pending click then long press", pendingClickThenLongPress},
    {"source change during gesture", modeChangeDuringGesture},
    {"temporary setup during gesture", temporarySetupDuringGesture},
    {"empty station catalogue", noStation},
    {"empty cast selection", noCastTrack},
    {"radio unavailable", unavailableRadio},
    {"previous and next unavailable", unavailableTrackNavigation},
    {"screen saver wake", saverWake},
  };
  int failures = 0;
  for (const auto& test : cases) {
    printf("[front panel] %s", test.name);
    try {
      test.run();
      puts(" PASS");
    } catch (const std::runtime_error& error) {
      printf(" FAIL (%s)\n", error.what());
      ++failures;
    }
  }
  return failures == 0 ? 0 : 1;
}
