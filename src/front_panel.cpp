#include "front_panel.h"
#include "oled_font.h"

#include <WiFi.h>
#include <esp_random.h>
#include <math.h>
#include "control.h"
#include "logx.h"
#include "oled_saver.h"
#include "source.h"

namespace {
constexpr int kButtonPins[] = {6, 7, 15, 16, 17};  // VOL-, VOL+, PREV, NEXT, PLAY
constexpr const char* kButtonNames[] = {"VOL-", "VOL+", "PREV", "NEXT", "PLAY"};
constexpr int kVolumeStep = 5;
constexpr uint32_t kDebounceMs = 25;
constexpr uint32_t kVolumeHoldMs = 450;
constexpr uint32_t kVolumeRepeatMs = 140;
constexpr uint32_t kRefreshMs = 250;
constexpr uint32_t kFeedbackMs = 1800;
constexpr uint32_t kMenuHoldMs = 800;
constexpr uint32_t kPlayDoubleClickMs = 320;
constexpr uint32_t kFishFrameMs = 84;
constexpr uint32_t kFishTripMs = 8000;
constexpr uint32_t kFreshAudioMs = 250;
constexpr uint32_t kFocusMoveMs = 70;
constexpr uint32_t kConfirmMs = 90;
constexpr uint8_t kScreenWidth = 128;
constexpr uint8_t kTextHeight = 12;
constexpr uint8_t kVisibleRows = 4;
constexpr float kTau = 6.283185307f;

uint16_t nextCharacter(const char*& text) {
  const auto first = static_cast<uint8_t>(*text++);
  if (first < 0x80) return first;

  const auto isContinuation = [](uint8_t byte) { return (byte & 0xc0) == 0x80; };
  if (first >= 0xe0 && first <= 0xef && isContinuation(text[0]) && isContinuation(text[1])) {
    const uint16_t codepoint = ((first & 0x0f) << 12) |
                               ((static_cast<uint8_t>(text[0]) & 0x3f) << 6) |
                               (static_cast<uint8_t>(text[1]) & 0x3f);
    text += 2;
    return codepoint;
  }
  while (isContinuation(*text)) ++text;
  return '?';
}

uint8_t characterWidth(uint16_t codepoint) { return codepoint < 0x80 ? 6 : 12; }

uint16_t textWidth(const char* text) {
  uint16_t width = 0;
  while (*text) width += characterWidth(nextCharacter(text));
  return width;
}

const OledFont::Glyph* findGlyph(uint16_t codepoint) {
  const auto* begin = OledFont::glyphs;
  const auto* end = begin + sizeof(OledFont::glyphs) / sizeof(*begin);
  while (begin < end) {
    const auto* middle = begin + (end - begin) / 2;
    if (middle->codepoint == codepoint) return middle;
    if (middle->codepoint < codepoint) begin = middle + 1;
    else end = middle;
  }
  return nullptr;
}

void formatStationName(const char* name, const char* fallback, char (&line)[64]) {
  constexpr uint8_t ellipsisWidth = 3 * 6;
  const uint8_t limit = textWidth(name) > kScreenWidth ? kScreenWidth - ellipsisWidth : kScreenWidth;
  const char* cursor = name;
  uint8_t used = 0;
  bool readable = false;
  while (*cursor) {
    const char* start = cursor;
    const uint16_t character = nextCharacter(cursor);
    const uint8_t width = characterWidth(character);
    if (used + width > limit) {
      cursor = start;
      break;
    }
    used += width;
    const auto first = static_cast<uint8_t>(*start);
    readable = readable || (first > 0x20 && first < 0x7f) ||
               (character >= 0x80 && findGlyph(character));
  }
  if (readable) {
    snprintf(line, sizeof(line), "%.*s%s", static_cast<int>(cursor - name), name,
             *cursor ? "..." : "");
  } else {
    snprintf(line, sizeof(line), "%s", fallback);
  }
}

}

void FrontPanel::configure(const ActionCallbacks& callbacks, const DisplayPrefs& prefs) {
  m_callbacks = callbacks;
  setDisplay(prefs);
}


void FrontPanel::setDisplay(const DisplaySettings& prefs) {
  if (!Settings::validDisplay(prefs)) return;
  if (prefs.enabled == m_displayPrefs.enabled &&
      prefs.animationSeconds == m_displayPrefs.animationSeconds &&
      prefs.blankSeconds == m_displayPrefs.blankSeconds &&
      prefs.language == m_displayPrefs.language) return;
  if (prefs.language != m_displayPrefs.language) m_feedback = "";
  m_displayPrefs = prefs;
  m_displayEditing = false;
  stopSaver();
  m_lastInput = millis();
  setScreenOff(false);
  m_refreshNeeded = true;
}

const char* FrontPanel::local(const char* english, const char* chinese) const {
  return m_displayPrefs.language == DisplayLanguage::Chinese ? chinese : english;
}

const char* FrontPanel::menuHint() const {
  if (m_playHeld && millis() - m_playPressedAt >= kMenuHoldMs) {
    return local("Release for menu", "松手进入菜单");
  }
  return local("Hold PLAY for menu", "长按 PLAY 菜单");
}

void FrontPanel::formatWebAddress(char (&line)[32]) const {
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(line, sizeof(line), "%s", local("Wi-Fi disconnected", "无线未连接"));
    return;
  }
  const IPAddress ip = WiFi.localIP();
  snprintf(line, sizeof(line), "%s %u.%u.%u.%u", local("Web", "网页"),
           (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3]);
}

bool FrontPanel::begin(int sdaPin, int sclPin) {
  static_assert(sizeof(kButtonPins) / sizeof(kButtonPins[0]) == KeyCount, "key pin count");
  static_assert(sizeof(kButtonNames) / sizeof(kButtonNames[0]) == KeyCount, "key name count");
  for (uint8_t i = 0; i < KeyCount; ++i) {
    pinMode(kButtonPins[i], INPUT_PULLUP);
    if (digitalRead(kButtonPins[i]) == LOW) m_waitForRelease = true;
  }
  m_lastInput = millis();
  LOGD("[PANEL] VOL-/VOL+/PREV/NEXT/PLAY: GPIO%d/%d/%d/%d/%d, active low\n",
       kButtonPins[VolumeDown], kButtonPins[VolumeUp], kButtonPins[Previous], kButtonPins[Next], kButtonPins[Play]);

  if (!Wire.begin(sdaPin, sclPin)) {
    LOGW("[PANEL] I2C begin failed (SDA GPIO%d, SCL GPIO%d)\n", sdaPin, sclPin);
    return false;
  }
  delay(20);
  for (uint8_t address : {0x3C, 0x3D}) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() != 0) continue;
    m_ready = m_oled.begin(SSD1306_SWITCHCAPVCC, address, false, false);
    if (m_ready) {
      m_oled.setTextColor(SSD1306_WHITE);
      m_oled.setTextWrap(false);
      LOGD("[PANEL] SSD1306 128x64 at 0x%02X\n", address);
      return true;
    }
  }
  LOGW("[PANEL] SSD1306 unavailable at 0x3C/0x3D (SDA GPIO%d, SCL GPIO%d)\n", sdaPin, sclPin);
  return false;
}


void FrontPanel::showBoot() {
  draw("LanDeck", local("Connecting to Wi-Fi", "正在连接网络"), "", "", "");
}

void FrontPanel::beginSetupGuide() {
  m_setupStage = SetupStage::JoinHotspot;
  m_setupStep = 1;
  m_setupShowPassword = false;
  m_setupGuideDismissed = false;
  m_setupQrState = QrState::NotEncoded;
  m_refreshNeeded = true;
}

void FrontPanel::enterSetup() {
  if (!m_setupActive || m_updateScreen) {
    m_setupActive = true;
    m_updateScreen = false;
    m_playHeld = false;
    m_playPending = false;
    keepAwake();
  }
}

void FrontPanel::showSetup(SetupStage stage, const char* apName, const char* password, const char* ip) {
  enterSetup();
  if (stage != m_setupStage || m_setupUnavailable) {
    m_setupStage = stage;
    switch (stage) {
      case SetupStage::JoinHotspot: m_setupStep = 1; break;
      case SetupStage::OpenPage: m_setupStep = 2; break;
      case SetupStage::Success: m_setupStep = 4; break;
      default: m_setupStep = 3; break;
    }
    m_setupShowPassword = false;
    m_refreshNeeded = true;
  }
  m_setupUnavailable = false;
  if (m_page != Page::Home) {
    showMenu(millis());
    return;
  }
  if (!m_ready) return;

  const char* address = ip ? ip : "";
  const char* holdHint = m_playHeld && millis() - m_playPressedAt >= kMenuHoldMs ? menuHint() : nullptr;
  if (m_setupStep == 4) {
    draw(local("4/4 Wi-Fi connected", "4/4 配网成功"),
         local("Join home Wi-Fi", "手机连回家中网络"), local("Then open in browser", "在浏览器输入"),
         address, holdHint ? holdHint : local("PLAY Done", "PLAY 完成"));
    return;
  }
  if (m_setupStep == 3) {
    const char* instruction = local("Select your network", "选择家中的网络");
    const char* detail = local("Enter Wi-Fi password", "输入无线网密码");
    if (stage == SetupStage::Connecting) {
      instruction = local("Connecting...", "正在连接网络");
      detail = local("Please wait", "请稍候");
    } else if (stage == SetupStage::ConnectionFailed || stage == SetupStage::SaveFailed) {
      instruction = stage == SetupStage::SaveFailed ? local("Save failed", "保存失败")
                                                   : local("Connection failed", "连接失败");
      detail = local("Retry on your phone", "在手机上重试");
    }
    draw(local("3/4 Choose Wi-Fi", "3/4 选择家中网络"), instruction, detail, "",
         holdHint ? holdHint : local("PREV Back", "PREV 上一步"));
    return;
  }
  if (m_setupStep == 2) {
    const char* title = local("2/4 Open setup page", "2/4 打开配网页");
    if (strcmp(m_setupQrAddress, address) != 0) {
      snprintf(m_setupQrAddress, sizeof(m_setupQrAddress), "%s", address);
      SetupQr::encodeAddress(address, m_setupAddressQr);
      m_refreshNeeded = true;
    }
    if (SetupQr::size(m_setupAddressQr)) {
      drawSetupQr(m_setupAddressQr, title, local("Scan to open", "扫码打开网页"), address, "PREV / NEXT");
    } else {
      draw(title, local("Type in browser", "在浏览器输入"), address,
           local("Stay on device Wi-Fi", "保持连接设备热点"), holdHint ? holdHint : "PREV / NEXT");
    }
    return;
  }

  if (m_setupQrState == QrState::NotEncoded) {
    m_setupQrState = SetupQr::encodeHotspot(apName, password, m_setupHotspotQr)
                       ? QrState::Ready : QrState::Unavailable;
  }
  if (!m_setupShowPassword && m_setupQrState == QrState::Ready) {
    drawSetupQr(m_setupHotspotQr, local("1/4 Join hotspot", "1/4 连接设备热点"),
                local("Scan to join", "扫码连接"), local("PLAY: pass", "PLAY 看密码"),
                local("NEXT: go on", "NEXT 下一步"));
    return;
  }
  char nameLine[32], passLine[32];
  snprintf(nameLine, sizeof(nameLine), "%s %.16s", local("Name", "名称"), apName ? apName : "");
  snprintf(passLine, sizeof(passLine), "%s %.16s", local("Pass", "密码"), password ? password : "");
  draw(local("1/4 Join hotspot", "1/4 连接设备热点"), nameLine, passLine,
       m_setupQrState == QrState::Ready ? local("PLAY Show QR", "PLAY 看扫码") : "",
       holdHint ? holdHint : local("NEXT Continue", "NEXT 下一步"));
}

void FrontPanel::drawSetupQr(const SetupQr::Matrix& matrix, const char* title, const char* instruction,
                            const char* detail, const char* navigation) {
  if (m_screenOff) return;
  const bool menuHeld = m_playHeld && millis() - m_playPressedAt >= kMenuHoldMs;
  const char* hint = menuHeld ? local("Release menu", "松手进菜单") : navigation;
  const char* const lines[] = {title, local("Phone camera", "用手机相机"), instruction, detail, hint};
  bool changed = !m_setupQrVisible || m_refreshNeeded;
  for (size_t i = 0; i < sizeof(lines) / sizeof(*lines); ++i) {
    if (strcmp(m_lines[i], lines[i]) == 0) continue;
    snprintf(m_lines[i], sizeof(m_lines[i]), "%s", lines[i]);
    changed = true;
  }
  if (!changed) return;
  m_setupQrVisible = true;
  m_refreshNeeded = false;
  m_oled.clearDisplay();
  m_oled.setTextSize(1);
  drawText(title, 0, 0, kScreenWidth);
  m_oled.drawFastHLine(0, 12, kScreenWidth, SSD1306_WHITE);
  constexpr uint8_t top = 14;
  const uint8_t size = SetupQr::size(matrix);
  const uint8_t tileSize = size + 2 * SetupQr::QuietZone;
  m_oled.fillRect(0, top, tileSize, tileSize, SSD1306_WHITE);
  for (uint8_t y = 0; y < size; ++y) {
    for (uint8_t x = 0; x < size; ++x) {
      if (SetupQr::isDark(matrix, x, y)) {
        m_oled.drawPixel(x + SetupQr::QuietZone, top + y + SetupQr::QuietZone, SSD1306_BLACK);
      }
    }
  }
  for (uint8_t i = 1; i < sizeof(lines) / sizeof(*lines); ++i) {
    drawText(lines[i], tileSize + 5, top + (i - 1) * kTextHeight, kScreenWidth);
  }
  m_oled.display();
}

void FrontPanel::showSetupUnavailable() {
  enterSetup();
  m_setupUnavailable = true;
  if (m_page != Page::Home) {
    showMenu(millis());
    return;
  }
  draw(local("Setup unavailable", "配网不可用"), local("Restart to retry", "重启设备后重试"),
       "", "", menuHint());
}

void FrontPanel::showError() {
  m_setupActive = false;
  m_updateScreen = false;
  keepAwake();
  const uint32_t now = millis();
  if (m_page != Page::Home) {
    showMenu(now);
    return;
  }
  char address[32];
  formatWebAddress(address);
  const char* message = feedback(now);
  draw(local("Audio error", "音频故障"), address, local("See serial log", "查看串口日志"), "",
       *message ? message : menuHint());
}

void FrontPanel::enterMaintenance() {
  if (!m_updateScreen) {
    m_updateScreen = true;
    m_waitForRelease = true;
    open(Page::Home);
    keepAwake();
  }
}

void FrontPanel::showUpdate(uint8_t percent, bool resetting) {
  enterMaintenance();
  const int boundedPercent = min(int(percent), 100);
  char progress[12];
  snprintf(progress, sizeof(progress), "%d%%", boundedPercent);
  draw(resetting ? local("Factory reset", "恢复出厂") : local("Updating", "固件更新"),
       resetting ? local("Restarting", "正在重启") : updateLabel(), "",
       progress, local("Keep power on", "请保持通电"), boundedPercent);
}

void FrontPanel::showRoleRestart() {
  enterMaintenance();
  draw(local("Mode change", "切换角色"), local("Restarting", "正在重启"), "", "", "");
}

void FrontPanel::pollKeys(ControlPanel* control) {
  const uint32_t now = millis();
  if ((control != nullptr) != m_running) {
    m_running = control != nullptr;
    m_lastInput = now;
  }
  const bool homePlay = control && control->panelRadioAvailable() && m_page == Page::Home &&
                        !m_setupActive && !m_updateScreen && !m_waitForRelease && !m_screenOff && !m_saver;
  const PlayContext context = !homePlay ? PlayContext::Other :
                              control->panelRadioMode() ? PlayContext::HomeRadio : PlayContext::HomePhone;
  if ((m_playHeld || m_playPending) && context != m_playContext) {
    // Consume an in-flight second press even if it is still debouncing.
    const KeyState& play = m_keys[Play];
    if (play.rawPressed || play.stablePressed) m_waitForRelease = true;
    m_playHeld = false;
    m_playPending = false;
  }
  bool anyPressed = false;
  for (uint8_t i = 0; i < KeyCount; ++i) {
    KeyState& key = m_keys[i];
    const bool pressed = digitalRead(kButtonPins[i]) == LOW;
    if (pressed != key.rawPressed) {
      key.rawPressed = pressed;
      key.changedAt = now;
    }
    if (pressed != key.stablePressed && now - key.changedAt >= kDebounceMs) {
      key.stablePressed = pressed;
      m_lastInput = now;
      if (!m_waitForRelease && !m_updateScreen) {
        if (pressed && (m_screenOff || m_saver)) {
          setScreenOff(false);
          stopSaver();
          m_refreshNeeded = true;
          m_waitForRelease = true;
          LOGD("[PANEL] Screen awake\n");
        } else if (i == Play && (m_ready || homePlay)) {
          if (pressed) {
            m_playPressedAt = key.changedAt;
            m_playHeld = true;
            m_playContext = context;
            m_refreshNeeded = true;
          } else if (m_playHeld) {
            m_playHeld = false;
            m_refreshNeeded = true;
            releasePlay(m_setupActive ? nullptr : control, now);
          }
        } else if (pressed) {
          press(static_cast<Key>(i), m_setupActive ? nullptr : control, now);
        }
      }
    }
    anyPressed = anyPressed || key.rawPressed || key.stablePressed;
  }

  if (!anyPressed) m_waitForRelease = false;
  if (m_playPending && now - m_playReleasedAt >= kPlayDoubleClickMs) {
    const KeyState& play = m_keys[Play];
    // A second press inside the window can still be debouncing or held.
    const bool secondPress = (m_playHeld && m_playPressedAt - m_playReleasedAt < kPlayDoubleClickMs) ||
                             (play.rawPressed && play.changedAt - m_playReleasedAt < kPlayDoubleClickMs);
    if (!secondPress) {
      m_playPending = false;
      press(Play, control, now);
    }
  }
  repeatVolume(control, now);

  if (control && !m_setupActive && !m_updateScreen && !anyPressed && m_page == Page::Home) {
    updateScreenPower(now);
  }
}

void FrontPanel::press(Key key, ControlPanel* control, uint32_t now) {
  LOGD("[PANEL] Key %s, GPIO%d\n", kButtonNames[key], kButtonPins[key]);
  if (m_page != Page::Home && key != VolumeUp && key != VolumeDown) {
    const uint8_t previousSelection = m_selection;
    navigate(key, control, now);
    if (key == Play || m_selection != previousSelection) {
      m_focusMotion = key == Play ? Focus::Confirming : Focus::Moving;
      m_focusMotionAt = now;
      m_refreshNeeded = true;
    }
    return;
  }
  if (m_page == Page::Home && m_setupActive) {
    if (!m_setupUnavailable) navigateSetup(key);
    return;
  }
  if (!control) {
    return;
  }

  switch (key) {
    case VolumeUp:
    case VolumeDown:
      if (adjustVolume(key, *control, now)) {
        m_volumeRepeatKey = key;
        m_volumeRepeatAt = m_keys[key].changedAt + kVolumeHoldMs;
      }
      return;
    case Next:
      if (!control->panelNext()) {
        showFeedback(control->panelRadioMode() ? local("Cannot change station", "暂无法切台")
                                              : local("No queued next", "没有下一曲"), now);
      }
      break;
    case Previous:
      if (!control->panelPrevious()) {
        showFeedback(control->panelRadioMode() ? local("Cannot change station", "暂无法切台")
                                              : local("No previous track", "没有上一曲"), now);
      }
      break;
    case Play:
      if (!control->panelToggle()) showFeedback(local("No source to play", "暂无音源"), now);
      break;
    case KeyCount:
      break;
  }
  m_refreshNeeded = true;
}

void FrontPanel::navigateSetup(Key key) {
  if (m_setupStep == 4) {
    if (key == Play) m_setupGuideDismissed = true;
    return;
  }
  if (key == Play) {
    m_setupShowPassword = m_setupStep != 1 || !m_setupShowPassword;
    m_setupStep = 1;
  } else if (key == Next && m_setupStep < 3) {
    ++m_setupStep;
  } else if (key == Previous && m_setupStep > 1) {
    --m_setupStep;
    m_setupShowPassword = false;
  } else {
    return;
  }
  m_refreshNeeded = true;
}

bool FrontPanel::adjustVolume(Key key, ControlPanel& control, uint32_t now) {
  if (!control.panelVolume(key == VolumeUp ? kVolumeStep : -kVolumeStep)) {
    showFeedback(local("Volume unavailable", "音量不可调"), now);
    return false;
  }
  m_refreshNeeded = true;
  return true;
}

void FrontPanel::repeatVolume(ControlPanel* control, uint32_t now) {
  if (m_volumeRepeatKey == KeyCount) return;
  if (!control || m_setupActive || m_updateScreen || m_waitForRelease) {
    m_volumeRepeatKey = KeyCount;
    return;
  }

  const KeyState& held = m_keys[m_volumeRepeatKey];
  const KeyState& opposite = m_keys[m_volumeRepeatKey == VolumeUp ? VolumeDown : VolumeUp];
  if (!held.stablePressed || opposite.rawPressed || opposite.stablePressed) {
    m_volumeRepeatKey = KeyCount;
    return;
  }
  if (!held.rawPressed || int32_t(now - m_volumeRepeatAt) < 0) return;

  // Schedule from the current tick so a delayed loop never queues multiple steps.
  m_volumeRepeatAt = now + kVolumeRepeatMs;
  if (!adjustVolume(m_volumeRepeatKey, *control, now)) m_volumeRepeatKey = KeyCount;
}

void FrontPanel::releasePlay(ControlPanel* control, uint32_t now) {
  const uint32_t releasedAt = m_keys[Play].changedAt;
  if (releasedAt - m_playPressedAt >= kMenuHoldMs) {
    m_playPending = false;
    if (!m_ready) {
      if (m_playContext != PlayContext::Other) press(Play, control, now);
    } else if (m_page == Page::Home) {
      open(Page::Menu);
    } else {
      back();
    }
    return;
  }
  if (m_playContext == PlayContext::Other) {
    press(Play, control, now);
  } else if (m_playPending) {
    m_playPending = false;
    if (control->panelSetRadioMode(m_playContext == PlayContext::HomePhone)) open(Page::Home);
    else showFeedback(local("Cannot switch source", "暂无法切换音源"), now);
  } else {
    m_playPending = true;
    m_playReleasedAt = releasedAt;
  }
}

void FrontPanel::back() {
  if (m_displayEditing) {
    m_displayEditing = false;
    m_refreshNeeded = true;
    return;
  }
  switch (m_page) {
    case Page::Home: break;
    case Page::Menu: open(Page::Home); break;
    case Page::Update: open(Page::System, 0); break;
    case Page::Reset: open(Page::System, 1); break;
    case Page::Network: open(Page::Menu, 0); break;
    case Page::Display: open(Page::Menu, 1); break;
    case Page::System: open(Page::Menu, 2); break;
    case Page::AudioSource: open(Page::Menu, 3); break;
  }
}

void FrontPanel::moveSelection(Key key, uint8_t count) {
  if (key == Next) m_selection = (m_selection + 1) % count;
  if (key == Previous) m_selection = (m_selection + count - 1) % count;
  m_refreshNeeded = true;
}

void FrontPanel::navigate(Key key, ControlPanel* control, uint32_t now) {
  switch (m_page) {
    case Page::Menu: {
      const Page pages[] = {Page::Network, Page::Display, Page::System,
                            m_radioAvailable ? Page::AudioSource : Page::Home, Page::Home};
      if (key == Play) {
        const Page page = pages[m_selection];
        open(page, page == Page::AudioSource && control && control->panelRadioMode() ? 1 : 0);
      } else {
        moveSelection(key, m_radioAvailable ? 5 : 4);
      }
      break;
    }
    case Page::AudioSource: {
      if (key != Play) {
        moveSelection(key, 3);
      } else if (m_selection == 2) {
        back();
      } else if (control && control->panelSetRadioMode(m_selection == 1)) {
        open(Page::Home);
      } else {
        showFeedback(local("Cannot switch source", "暂无法切换音源"), now);
      }
      break;
    }
    case Page::Network:
      if (key != Play) {
        moveSelection(key, 2);
      } else if (m_selection == 1) {
        back();
      } else if (m_setupActive || (m_callbacks.wifiSetup && m_callbacks.wifiSetup())) {
        open(Page::Home);
      } else {
        showFeedback(local("Setup failed", "暂无法配网"), now);
      }
      break;
    case Page::Display:
      editDisplay(key, now);
      break;
    case Page::System:
      if (key != Play) moveSelection(key, 3);
      else if (m_selection == 2) back();
      else open(m_selection == 0 ? Page::Update : Page::Reset);
      break;
    case Page::Update:
      if (key != Play) {
        moveSelection(key, 4);
      } else if (m_selection == 0) {
        const bool requested = m_updateState != FirmwareUpdate::State::Disabled &&
                               m_callbacks.checkUpdate && m_callbacks.checkUpdate();
        showFeedback(requested ? local("Checking", "正在检查")
                               : local("Check unavailable", "暂无法检查"), now);
      } else if (m_selection == 1) {
        if (m_updateState != FirmwareUpdate::State::Disabled && m_callbacks.setAutoUpdate) {
          if (!m_callbacks.setAutoUpdate(!m_autoUpdate)) {
            showFeedback(local("Save failed", "保存失败"), now);
          }
        }
      } else if (m_selection == 2) {
        const bool stopped = control && control->panelStop();
        showFeedback(stopped ? local("Stopped", "已停止播放")
                             : local("Stop unavailable", "暂无法停播"), now);
      } else {
        back();
      }
      break;
    case Page::Reset:
      if (key != Play) moveSelection(key, 2);
      else if (m_selection == 0) back();
      else if (m_callbacks.factoryReset) m_callbacks.factoryReset();
      break;
    case Page::Home:
      break;
  }
}

void FrontPanel::editDisplay(Key key, uint32_t now) {
  if (!m_displayEditing) {
    if (key != Play) {
      moveSelection(key, 5);
    } else if (m_selection == 4) {
      back();
    } else {
      m_displayDraft = m_displayPrefs;
      m_displayEditing = true;
      m_refreshNeeded = true;
    }
    return;
  }
  if (key == Play) {
    if (m_callbacks.saveDisplay && !m_callbacks.saveDisplay(m_displayDraft)) {
      showFeedback(local("Save failed", "保存失败"), now);
      return;
    }
    m_displayEditing = false;
    setDisplay(m_displayDraft);
    m_refreshNeeded = true;
    return;
  }

  const int direction = key == Next ? 1 : -1;
  switch (m_selection) {
    case 0:
      m_displayDraft.language = m_displayDraft.language == DisplayLanguage::Chinese
          ? DisplayLanguage::English : DisplayLanguage::Chinese;
      break;
    case 1:
      m_displayDraft.enabled = !m_displayDraft.enabled;
      break;
    case 2: {
      const int next = int(m_displayDraft.animationSeconds) + 5 * direction;
      const int limit = int(m_displayDraft.blankSeconds) - 1;
      const int bounded = constrain(next, 0, limit);
      m_displayDraft.animationSeconds = bounded < 5 ? 0 : bounded;
      break;
    }
    case 3: {
      const int minimum = max(15, int(m_displayDraft.animationSeconds) + 1);
      const int next = int(m_displayDraft.blankSeconds) + 15 * direction;
      m_displayDraft.blankSeconds = constrain(next, minimum, 3600);
      break;
    }
  }
  m_refreshNeeded = true;
}

void FrontPanel::open(Page page, uint8_t selection) {
  m_playHeld = false;
  m_playPending = false;
  m_page = page;
  m_selection = selection;
  m_displayEditing = false;
  m_feedback = "";
  m_refreshNeeded = true;
}


void FrontPanel::setUpdateStatus(const FirmwareUpdate::Status& status) {
  m_autoUpdate = status.enabled;
  m_updateState = status.state;
  snprintf(m_currentVersion, sizeof(m_currentVersion), "%s", status.currentVersion);
}

const char* FrontPanel::updateLabel() const {
  using State = FirmwareUpdate::State;
  switch (m_updateState) {
    case State::Disabled: return local("OTA unavailable", "更新不可用");
    case State::Idle: return local("Firmware", "固件");
    case State::Checking: return local("Checking", "正在检查");
    case State::UpToDate: return local("Up to date", "已是最新");
    case State::WaitingForIdle: return local("Waiting to stop", "等待停播");
    case State::Downloading: return local("Writing update", "正在写入");
    case State::Rebooting: return local("Restarting", "正在重启");
    case State::VerifyingBoot: return local("Testing update", "正在试运行");
    case State::RolledBack: return local("Rolled back", "已回退");
    case State::Blocked: return local("Version blocked", "版本已禁用");
    case State::Error: return local("Update failed", "更新失败");
  }
  return "";
}

void FrontPanel::setWebCode(const char* code) {
  snprintf(m_webCode, sizeof(m_webCode), "%s", code ? code : "");
}

void FrontPanel::setAudioLevel(uint8_t level, uint32_t sampledAt) {
  m_audioLevel = level;
  m_audioSampledAt = sampledAt;
}

void FrontPanel::keepAwake() {
  m_lastInput = millis();
  stopSaver();
  setScreenOff(false);
}

void FrontPanel::updateScreenPower(uint32_t now) {
  if (!m_ready || m_screenOff || !m_displayPrefs.enabled) return;
  const uint32_t idleMs = now - m_lastInput;
  if (idleMs >= 1000UL * m_displayPrefs.blankSeconds) {
    setScreenOff(true);
  } else if (!m_saver && m_displayPrefs.animationSeconds > 0 &&
             idleMs >= 1000UL * m_displayPrefs.animationSeconds) {
    m_saver = true;
    m_saverReset = true;
    open(Page::Home);
  }
}

void FrontPanel::setScreenOff(bool off) {
  if (!m_ready || m_screenOff == off) return;
  m_screenOff = off;
  if (off) {
    stopSaver();
    open(Page::Home);
  }
  m_oled.ssd1306_command(off ? SSD1306_DISPLAYOFF : SSD1306_DISPLAYON);
  m_refreshNeeded = true;
}

void FrontPanel::showFeedback(const char* message, uint32_t now) {
  m_feedback = message;
  m_feedbackAt = now;
}

const char* FrontPanel::feedback(uint32_t now) const {
  return now - m_feedbackAt < kFeedbackMs ? m_feedback : "";
}


void FrontPanel::showPlayback(const ControlPanel& control, Source* source) {
  if (m_setupActive || m_updateScreen) {
    m_setupActive = false;
    m_updateScreen = false;
    m_refreshNeeded = true;
    keepAwake();
  }
  m_radioAvailable = control.panelRadioAvailable();
  if (!m_ready) return;
  const uint32_t now = millis();
  if (m_saver) updateScreenPower(now);
  if (m_screenOff) return;
  if (m_saver) {
    showSaver(now);
    return;
  }
  if (focusExpired(now)) {
    m_focusMotion = Focus::Normal;
    m_refreshNeeded = true;
  }
  if (!m_refreshNeeded && now - m_lastRefresh < kRefreshMs) return;
  m_lastRefresh = now;
  if (m_page != Page::Home) {
    showMenu(now);
    return;
  }

  const char* message = feedback(now);
  const char* hint = *message ? message : menuHint();
  const bool connected = WiFi.status() == WL_CONNECTED;
  const bool radio = m_radioAvailable && control.panelRadioMode();
  const char* state = control.panelStateLabel();
  const bool playing = strcmp(state, "PLAYING") == 0;
  const bool paused = strcmp(state, "PAUSED") == 0;
  if (!playing && !paused && control.panelPlaybackRecovering()) {
    draw(local("Recovering playback", "正在恢复播放"),
         connected ? local("Reopening audio", "正在打开音源") : local("Reconnecting Wi-Fi", "正在重新联网"),
         "", "", hint);
    return;
  }
  if (control.panelPlaybackRecoveryFailed()) {
    draw(local("Ready to play", "等待投播"), local("Please play again", "请重新播放"), "", "", hint);
    return;
  }
  if (!connected && !radio && !playing) {
    draw(paused ? local("Paused", "已暂停") : local("Offline", "等待联网"),
         paused ? local("Reconnecting Wi-Fi", "正在重新联网") : "", "", "", hint);
    return;
  }

  char network[32], volumeText[36];
  formatWebAddress(network);
  const int volume = control.panelVolumePct();
  snprintf(volumeText, sizeof(volumeText), "%s %d%%",
           control.panelMuted() ? local("Muted", "静音") : local("Vol", "音量"), volume);

  const char* title = local("Ready", "待机");
  if (playing) title = local("Playing", "播放中");
  else if (paused) title = local("Paused", "已暂停");
  else if (strcmp(state, "BUFFERING") == 0) title = local("Buffering", "缓冲中");

  if (radio) {
    const String station = control.panelRadioStationName();
    char name[64];
    formatStationName(station.c_str(), station.length() ? local("Custom station", "自定义电台")
                                                        : local("No station", "暂无电台"), name);
    if (!playing) {
      if (!connected) title = local("Offline", "等待联网");
      else if (control.panelRadioFailed()) title = local("Station unavailable", "电台连接失败");
      else if (control.panelRadioReconnecting()) title = local("Reconnecting", "正在重连");
    }
    const bool holdingForMenu = m_playHeld && now - m_playPressedAt >= kMenuHoldMs;
    const char* radioHint = station.isEmpty() ? local("Add station online", "网页添加电台")
                                              : local("PREV/NEXT station", "PREV/NEXT 切台");
    const char* stationHint = *message || !connected || holdingForMenu
                                ? hint : radioHint;
    draw(local("Web radio", "网络电台"), name, title, connected ? network : "",
         stationHint, -1, volumeText);
    return;
  }

  char progress[40];
  const uint32_t position = source ? source->positionSec() : 0;
  const uint32_t duration = source ? source->durationSec() : 0;
  if (strcmp(state, "READY") == 0) {
    snprintf(progress, sizeof(progress), "%s", source ? local("Waiting for DLNA", "等待投播")
                                                        : local("Waiting for host", "等待主机"));
  } else if (duration > 0) {
    snprintf(progress, sizeof(progress), "%u:%02u / %u:%02u",
             (unsigned)(position / 60), (unsigned)(position % 60),
             (unsigned)(duration / 60), (unsigned)(duration % 60));
  } else if (source && (playing || paused)) {
    const char* kind = source->streamKind() == Source::StreamKind::Live
                         ? local("Live", "直播") : local("Streaming", "流媒体");
    snprintf(progress, sizeof(progress), "%u:%02u %s",
             (unsigned)(position / 60), (unsigned)(position % 60), kind);
  } else if (playing) {
    snprintf(progress, sizeof(progress), "%s", local("Receiving audio", "正在接收"));
  } else {
    progress[0] = '\0';
  }

  if (m_radioAvailable) {
    const bool waiting = strcmp(state, "READY") == 0;
    draw(local("Phone DLNA", "手机投播"), waiting ? progress : title, waiting ? "" : progress,
         network, hint, -1, volumeText);
  } else {
    draw(title, progress, network, "", hint, -1, volumeText);
  }
}

void FrontPanel::stopSaver() {
  if (!m_saver) return;
  oledSavers.stop();
  m_saver = false;
  m_focusMotion = Focus::Normal;
  m_refreshNeeded = true;
}

uint8_t FrontPanel::smoothAudioLevel(uint32_t now) {
  uint32_t elapsed = now - m_audioEnvelopeAt;
  if (elapsed >= 16) {
    m_audioEnvelopeAt = now;
    const float target = now - m_audioSampledAt <= kFreshAudioMs ? m_audioLevel : 0;
    const float response = target > m_audioEnvelope ? 100.0f : 350.0f;
    m_audioEnvelope += (target - m_audioEnvelope) * (elapsed / (response + elapsed));
  }
  return static_cast<uint8_t>(m_audioEnvelope + 0.5f);
}

void FrontPanel::showSaver(uint32_t now) {
  if (m_saverReset || m_saverRevision != oledSavers.revision()) {
    oledSavers.stop();
    m_saverStartedAt = now;
    m_saverHasFrame = false;
    m_saverReset = false;
    m_audioEnvelopeAt = now;
    m_audioEnvelope = 0;
    if (oledSavers.kind() == OledSaverKind::Imported) {
      oledSavers.start(now);
    } else if (oledSavers.kind() == OledSaverKind::Life) {
      m_life.start(esp_random());
    }
    m_saverRevision = oledSavers.revision();
  }

  const uint8_t level = smoothAudioLevel(now);
  switch (oledSavers.kind()) {
    case OledSaverKind::Imported: {
      const uint8_t* frame = oledSavers.tick(now, level);
      if (!frame) return;
      memcpy(m_oled.getBuffer(), frame, 128 * 64 / 8);
      break;
    }
    case OledSaverKind::Life:
      if (m_saverHasFrame && now - m_lastSaverFrame < OledLife::kFrameMs) return;
      if (m_saverHasFrame) m_life.advance();
      m_life.draw(m_oled.getBuffer());
      break;
    case OledSaverKind::Fish:
      if (m_saverHasFrame && now - m_lastSaverFrame < kFishFrameMs) return;
      drawFish(now - m_saverStartedAt);
      break;
  }
  m_lastSaverFrame = now;
  m_saverHasFrame = true;
  m_oled.display();
  m_refreshNeeded = false;
}

void FrontPanel::drawFish(uint32_t elapsed) {
  const float phase = kTau * (elapsed % kFishTripMs) / kFishTripMs;
  const float position = sinf(phase);
  const float travel = cosf(phase);
  const int centerX = lroundf(64 + 40 * position);
  const int centerY = lroundf(32 + 3 * sinf(2 * phase + 0.6f));
  const float heightScale = 0.78f + 0.37f * (1 - position * position);
  const float widthScale = heightScale * (0.55f + 0.45f * fminf(1, 4 * fabsf(travel)));
  const int direction = travel >= 0 ? 1 : -1;
  const auto x = [=](int local) { return centerX + direction * lroundf(local * widthScale); };
  const auto y = [=](int local) { return centerY + lroundf(local * heightScale); };
  const float strength = m_audioEnvelope / 255.0f;
  const float tailPhase = kTau * (elapsed % 960) / 960;
  const int tailBend = lroundf((1.5f + 2 * strength) * sinf(tailPhase));

  m_oled.clearDisplay();
  m_oled.fillTriangle(x(-9), y(0), x(-18), y(-6 + tailBend), x(-15), y(tailBend), SSD1306_WHITE);
  m_oled.fillTriangle(x(-9), y(0), x(-15), y(tailBend), x(-18), y(6 + tailBend), SSD1306_WHITE);
  m_oled.fillTriangle(x(-6), y(-4), x(-3), y(-10), x(3), y(-5), SSD1306_WHITE);
  m_oled.fillTriangle(x(-7), y(9), x(-3), y(4), x(2), y(5), SSD1306_WHITE);

  const int firstColumn = ceilf(-11 * widthScale);
  const int lastColumn = floorf(13 * widthScale);
  for (int column = firstColumn; column <= lastColumn; ++column) {
    const float relative = (column / widthScale - 1) / 12;
    const int radius = lroundf(6 * heightScale * sqrtf(fmaxf(0, 1 - relative * relative)));
    m_oled.drawFastVLine(centerX + direction * column, centerY - radius, 2 * radius + 1,
                        SSD1306_WHITE);
  }
  if (widthScale >= 0.65f) {
    int lastY = y(0);
    for (int column = -7; column <= 4; ++column) {
      const int wave = lroundf((0.35f + 2.4f * strength) * sinf(tailPhase + column * 0.55f));
      const int nextY = y(wave);
      if (column > -7) m_oled.drawLine(x(column - 1), lastY, x(column), nextY, SSD1306_BLACK);
      lastY = nextY;
    }
  }
  m_oled.drawPixel(x(8), y(-2), SSD1306_BLACK);
}

bool FrontPanel::focusExpired(uint32_t now) const {
  return m_focusMotion != Focus::Normal &&
         now - m_focusMotionAt >= (m_focusMotion == Focus::Confirming ? kConfirmMs : kFocusMoveMs);
}


void FrontPanel::showMenu(uint32_t now) {
  const char* previous = local("Back", "返回");
  switch (m_page) {
    case Page::Menu: {
      const char* rows[] = {local("Network", "网络"), local("Display", "屏幕"),
                            local("System", "系统"),
                            m_radioAvailable ? local("Audio source", "音源") : previous, previous};
      drawList(local("Menu", "菜单"), rows, m_radioAvailable ? 5 : 4, "PREV NEXT PLAY");
      break;
    }
    case Page::AudioSource: {
      const char* rows[] = {local("Phone DLNA", "手机投播"), local("Internet radio", "网络电台"), previous};
      const char* message = feedback(now);
      drawList(*message ? message : local("Audio source", "音源"), rows, 3,
               *message ? "" : local("PLAY OK", "PLAY 确认"));
      break;
    }
    case Page::Network: {
      char address[32], code[36];
      formatWebAddress(address);
      snprintf(code, sizeof(code), "%s %.6s", local("Web PIN", "网页验证码"),
               *m_webCode ? m_webCode : "--");
      const char* networkAction = local("Set up Wi-Fi", "配置无线");
      if (m_setupActive) {
        networkAction = m_setupUnavailable ? local("View status", "查看状态")
                                           : local("Show setup", "查看配网");
      }
      const char* rows[] = {address, code, networkAction, previous};
      const char* message = feedback(now);
      drawList(local("Network", "网络"), rows, 4, *message ? message : local("PLAY OK", "PLAY 确认"), 2);
      break;
    }
    case Page::Display: {
      char language[44], saver[40], animation[40], blank[40];
      const DisplayPrefs& value = m_displayEditing ? m_displayDraft : m_displayPrefs;
      snprintf(language, sizeof(language), "%s %s", local("Language", "语言"),
               value.language == DisplayLanguage::Chinese ? "中文" : "English");
      snprintf(saver, sizeof(saver), "%s %s", local("Screen saver", "空闲屏保"),
               value.enabled ? local("On", "开") : local("Off", "关"));
      if (value.animationSeconds) {
        snprintf(animation, sizeof(animation), "%s %us", local("Animation", "动画"), (unsigned)value.animationSeconds);
      } else {
        snprintf(animation, sizeof(animation), "%s %s", local("Animation", "动画"), local("Off", "关"));
      }
      snprintf(blank, sizeof(blank), "%s %us", local("Sleep", "熄屏"), (unsigned)value.blankSeconds);
      const char* rows[] = {language, saver, animation, blank, previous};
      const char* message = feedback(now);
      drawList(local("Display", "屏幕"), rows, 5,
               *message ? message : (m_displayEditing ? local("PLAY Save", "PLAY 保存")
                                                      : local("PLAY OK", "PLAY 确认")));
      break;
    }
    case Page::System: {
      const char* rows[] = {local("Firmware update", "固件更新"), local("Factory reset", "恢复出厂"), previous};
      drawList(local("System", "系统"), rows, 3, local("PLAY OK", "PLAY 确认"));
      break;
    }
    case Page::Update: {
      char automatic[40];
      snprintf(automatic, sizeof(automatic), "%s %s", local("Auto update", "自动更新"),
               m_autoUpdate ? local("On", "开") : local("Off", "关"));
      const char* rows[] = {local("Check update", "检查更新"), automatic,
                            local("Stop playback", "停止播放"), previous};
      const char* message = feedback(now);
      drawList(*message ? message : updateLabel(), rows, 4,
               *m_currentVersion ? m_currentVersion : "--");
      break;
    }
    case Page::Reset: {
      const char* rows[] = {local("Clear Wi-Fi/settings", "清除网络和设置"),
                            local("Cancel", "取消"), local("Erase and restart", "清除并重启")};
      drawList(local("Factory reset", "恢复出厂"), rows, 3, local("PLAY OK", "PLAY 确认"), 1);
      break;
    }
    case Page::Home: break;
  }
}

void FrontPanel::drawList(const char* title, const char* const* rows, uint8_t count,
                          const char* hint, uint8_t firstSelectable) {
  const uint8_t selected = m_selection + firstSelectable;
  const uint8_t first = selected < kVisibleRows ? 0 : selected - kVisibleRows + 1;
  const char* lines[kVisibleRows] = {"", "", "", ""};
  for (uint8_t i = 0; i < kVisibleRows && first + i < count; ++i) {
    lines[i] = rows[first + i];
  }
  if (m_playHeld && millis() - m_playPressedAt >= kMenuHoldMs) {
    hint = m_displayEditing ? local("Release cancel", "松手取消") : local("Release back", "松手返回");
  }
  draw(title, lines[0], lines[1], lines[2], lines[3], -1, hint, selected - first);
}

void FrontPanel::drawText(const char* text, uint8_t x, uint8_t y, uint8_t right) {
  while (*text) {
    const uint16_t codepoint = nextCharacter(text);
    const uint8_t width = characterWidth(codepoint);
    if (x + width > right) break;
    if (const auto* glyph = codepoint < 0x80 ? nullptr : findGlyph(codepoint)) {
      m_oled.drawBitmap(x, y, glyph->bitmap, 12, 12, SSD1306_WHITE);
    } else {
      const char character[] = {static_cast<char>(codepoint < 0x80 ? codepoint : '?'), '\0'};
      m_oled.setCursor(x, y + 2);
      m_oled.print(character);
    }
    x += width;
  }
}

void FrontPanel::draw(const char* title, const char* line1, const char* line2, const char* line3,
                      const char* footer, int percent, const char* hint, int8_t focusedRow) {
  if (!m_ready || m_screenOff) return;
  if (focusExpired(millis())) m_focusMotion = Focus::Normal;
  const char* const lines[] = {title, line1, line2, line3, footer, hint};
  const bool hasFocus = focusedRow >= 0 || m_focusMotion == Focus::Confirming;
  Focus focus = hasFocus ? m_focusMotion : Focus::Normal;
  if (focusedRow >= 0 && m_displayEditing && focus != Focus::Confirming) focus = Focus::Editing;
  bool changed = m_setupQrVisible || m_refreshNeeded || m_lastPercent != percent ||
                 m_lastFocusedRow != focusedRow || m_lastFocus != focus;
  for (uint8_t i = 0; i < sizeof(lines) / sizeof(*lines); ++i) {
    if (strcmp(m_lines[i], lines[i]) != 0) {
      snprintf(m_lines[i], sizeof(m_lines[i]), "%s", lines[i]);
      changed = true;
    }
  }
  if (!changed) return;
  m_setupQrVisible = false;
  m_refreshNeeded = false;
  m_lastPercent = percent;
  m_lastFocusedRow = focusedRow;
  m_lastFocus = focus;

  m_oled.clearDisplay();
  m_oled.setTextSize(1);
  const uint16_t titleWidth = textWidth(title);
  const uint16_t hintWidth = textWidth(hint);
  const bool fits = hintWidth > 0 && titleWidth + 4 + hintWidth <= kScreenWidth;
  const uint8_t split = fits ? kScreenWidth - hintWidth : kScreenWidth;
  drawText(title, 0, 0, fits ? split - 4 : split);
  if (fits) drawText(hint, split, 0, kScreenWidth);
  m_oled.drawFastHLine(0, 12, kScreenWidth, SSD1306_WHITE);

  const uint8_t textStart = focusedRow >= 0 ? 7 : 0;
  for (uint8_t row = 0; row < kVisibleRows; ++row) {
    drawText(lines[row + 1], textStart, 14 + row * kTextHeight, kScreenWidth);
  }
  if (focus == Focus::Confirming) m_oled.drawFastHLine(0, 13, 8, SSD1306_WHITE);
  if (focusedRow >= 0) {
    const int y = 16 + focusedRow * kTextHeight;
    if (focus == Focus::Editing) {
      m_oled.drawRect(1, y, 5, 5, SSD1306_WHITE);
      m_oled.drawPixel(3, y + 2, SSD1306_WHITE);
    } else if (focus == Focus::Confirming) {
      m_oled.fillRect(1, y, 5, 5, SSD1306_WHITE);
    } else {
      const int x = focus == Focus::Moving ? 0 : 1;
      m_oled.drawFastVLine(x, y, 5, SSD1306_WHITE);
      m_oled.drawFastVLine(x + 1, y + 1, 3, SSD1306_WHITE);
      m_oled.drawPixel(x + 2, y + 2, SSD1306_WHITE);
    }
  }
  if (percent >= 0) {
    m_oled.drawRect(42, 40, 86, 8, SSD1306_WHITE);
    m_oled.fillRect(44, 42, 82 * percent / 100, 4, SSD1306_WHITE);
  }
  m_oled.display();
}
