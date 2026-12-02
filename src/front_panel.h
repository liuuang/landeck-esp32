#pragma once

#include <Arduino.h>
#include <Adafruit_SSD1306.h>
#include "oled_life.h"
#include "settings.h"
#include "firmware_update.h"
#include "setup_qr.h"

class ControlPanel;
class Source;

class FrontPanel {
public:
  using DisplayPrefs = DisplaySettings;
  enum class SetupStage : uint8_t {
    JoinHotspot, OpenPage, Configure, Connecting, ConnectionFailed, SaveFailed, Success
  };

  struct ActionCallbacks {
    bool (*wifiSetup)() = nullptr;
    void (*factoryReset)() = nullptr;
    bool (*checkUpdate)() = nullptr;
    bool (*saveDisplay)(const DisplaySettings&) = nullptr;
    bool (*setAutoUpdate)(bool enabled) = nullptr;
  };

  // OLED is optional. The keys also work with the OLED disconnected.
  void configure(const ActionCallbacks& callbacks, const DisplayPrefs& prefs);
  void setDisplay(const DisplaySettings& prefs);
  bool begin(int sdaPin, int sclPin);
  void showBoot();
  void beginSetupGuide();
  void showSetup(SetupStage stage, const char* apName, const char* password, const char* ip);
  bool setupGuideDismissed() const { return m_setupGuideDismissed; }
  void showSetupUnavailable();
  void showError();
  void showUpdate(uint8_t percent, bool resetting = false);
  void showRoleRestart();
  void pollKeys(ControlPanel* control);
  void showPlayback(const ControlPanel& control, Source* source);
  void setUpdateStatus(const FirmwareUpdate::Status& status);
  void setWebCode(const char* code);
  void setAudioLevel(uint8_t level, uint32_t sampledAt);

private:
  enum Key : uint8_t { VolumeDown, VolumeUp, Previous, Next, Play, KeyCount };
  enum class Page : uint8_t { Home, Menu, Network, Display, System, Update, Reset, AudioSource };
  enum class PlayContext : uint8_t { Other, HomePhone, HomeRadio };
  enum class Focus : uint8_t { Normal, Moving, Editing, Confirming };
  enum class QrState : uint8_t { NotEncoded, Ready, Unavailable };
  struct KeyState {
    bool rawPressed = false;
    bool stablePressed = false;
    uint32_t changedAt = 0;
  };

  KeyState m_keys[KeyCount];
  Adafruit_SSD1306 m_oled{128, 64, &Wire, -1};
  ActionCallbacks m_callbacks;
  DisplayPrefs m_displayPrefs;
  DisplayPrefs m_displayDraft;
  Page m_page = Page::Home;
  uint8_t m_selection = 0;
  bool m_displayEditing = false;
  bool m_ready = false;
  bool m_screenOff = false;
  bool m_saver = false;
  bool m_waitForRelease = false;
  bool m_playHeld = false;
  PlayContext m_playContext = PlayContext::Other;
  bool m_playPending = false;
  bool m_refreshNeeded = true;
  bool m_running = false;
  bool m_setupActive = false;
  bool m_setupUnavailable = false;
  SetupStage m_setupStage = SetupStage::JoinHotspot;
  uint8_t m_setupStep = 1;
  bool m_setupShowPassword = false;
  bool m_setupGuideDismissed = false;
  QrState m_setupQrState = QrState::NotEncoded;
  bool m_setupQrVisible = false;
  SetupQr::Matrix m_setupHotspotQr{};
  SetupQr::Matrix m_setupAddressQr{};
  char m_setupQrAddress[sizeof("255.255.255.255")]{};
  bool m_updateScreen = false;
  bool m_radioAvailable = false;
  Key m_volumeRepeatKey = KeyCount;
  uint32_t m_volumeRepeatAt = 0;
  uint32_t m_playPressedAt = 0;
  uint32_t m_playReleasedAt = 0;
  uint32_t m_lastInput = 0;
  uint32_t m_lastRefresh = 0;
  uint32_t m_saverStartedAt = 0;
  uint32_t m_saverRevision = 0;
  uint32_t m_lastSaverFrame = 0;
  uint32_t m_audioSampledAt = 0;
  uint32_t m_audioEnvelopeAt = 0;
  OledLife m_life;
  uint8_t m_audioLevel = 0;
  float m_audioEnvelope = 0;
  bool m_saverReset = false;
  bool m_saverHasFrame = false;
  Focus m_focusMotion = Focus::Normal;
  uint32_t m_focusMotionAt = 0;
  const char* m_feedback = "";
  uint32_t m_feedbackAt = 0;
  FirmwareUpdate::State m_updateState = FirmwareUpdate::State::Disabled;
  char m_currentVersion[32]{};
  char m_webCode[16]{};
  bool m_autoUpdate = false;
  char m_lines[6][64]{};
  int m_lastPercent = -2;
  int8_t m_lastFocusedRow = -1;
  Focus m_lastFocus = Focus::Normal;

  void press(Key key, ControlPanel* control, uint32_t now);
  bool adjustVolume(Key key, ControlPanel& control, uint32_t now);
  void repeatVolume(ControlPanel* control, uint32_t now);
  void releasePlay(ControlPanel* control, uint32_t now);
  void navigate(Key key, ControlPanel* control, uint32_t now);
  void editDisplay(Key key, uint32_t now);
  void moveSelection(Key key, uint8_t count);
  void back();
  void open(Page page, uint8_t selection = 0);
  void enterSetup();
  void navigateSetup(Key key);
  void drawSetupQr(const SetupQr::Matrix& matrix, const char* title, const char* instruction,
                   const char* detail, const char* navigation);
  void enterMaintenance();
  void showMenu(uint32_t now);
  void showSaver(uint32_t now);
  void stopSaver();
  void drawFish(uint32_t elapsed);
  uint8_t smoothAudioLevel(uint32_t now);
  bool focusExpired(uint32_t now) const;
  void keepAwake();
  void updateScreenPower(uint32_t now);
  void setScreenOff(bool off);
  void showFeedback(const char* message, uint32_t now);
  const char* local(const char* english, const char* chinese) const;
  const char* menuHint() const;
  void formatWebAddress(char (&line)[32]) const;
  const char* updateLabel() const;
  const char* feedback(uint32_t now) const;
  void drawList(const char* title, const char* const* rows, uint8_t count,
                const char* hint, uint8_t firstSelectable = 0);
  void drawText(const char* text, uint8_t x, uint8_t y, uint8_t right);
  void draw(const char* title, const char* line1, const char* line2, const char* line3,
            const char* footer, int percent = -1, const char* hint = "",
            int8_t focusedRow = -1);
};
