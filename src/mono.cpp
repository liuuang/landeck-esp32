// Three audio roles share the network, front panel, Web and OTA lifecycle.
#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <new>
#include "audio_level.h"
#include "control.h"
#include "device_web.h"
#include "firmware_update.h"
#include "front_panel.h"
#include "lcd12864.h"
#include "logx.h"
#include "loop_watchdog.h"
#include "oled_saver.h"
#include "player.h"
#include "radio.h"
#include "role_runtime.h"
#include "settings.h"
#include "wifi_mgr.h"

namespace {
// The decoder's timing-only I²S never drives the physical DAC pins.
constexpr int DummyBck = 4, DummyWs = 5;
constexpr int DisplaySda = 40, DisplayScl = 41;
constexpr char ResetNamespace[] = "reset_req";
constexpr char ResetKey[] = "pending";
enum class RestartAction : uint8_t { None, FactoryReset, RoleChange };
using PlaybackAccess = ControlPanel::PlaybackAccess;

Player player;
ControlPanel control;
FrontPanel panel;
LCD12864 legacyDisplay{DisplaySda, DisplayScl};
WifiMgr wifi;
Settings settings;
RadioCatalog radio;
FirmwareUpdate update;
DeviceWeb web(control.webServer(), settings, wifi, update);
SourceURL* source = nullptr;
DeviceRole activeRole = DeviceRole::Single;
bool settingsOk = false;
bool audioOk = false;
bool oledOk = false;
RestartAction restartAction = RestartAction::None;
uint32_t restartRequestedAt = 0;
IPAddress mdnsAddress;
String mdnsName;
bool setupGuideActive = false;
bool setupSucceeded = false;
bool stationWasReady = false;
uint32_t setupClosedAt = 0;

bool restartPending() { return restartAction != RestartAction::None; }

bool restartAllowed() {
  return !restartPending() && !update.busy() &&
         update.status().state != FirmwareUpdate::State::VerifyingBoot;
}

void applyPlaybackAccess(PlaybackAccess access) {
  const bool enabled = access == PlaybackAccess::Available;
  control.setPlaybackAccess(access);
  if (activeRole == DeviceRole::Host) LanDeckHost::setNetworkEnabled(enabled);
  if (activeRole == DeviceRole::Slave) {
    static IPAddress receiverAddress;
    const IPAddress address = enabled ? WiFi.localIP() : IPAddress();
    if (address != receiverAddress) {
      LanDeckReceiver::setNetworkEnabled(false);
      receiverAddress = address;
      LanDeckReceiver::setNetworkEnabled(receiverAddress != IPAddress());
    }
  }
}

void scheduleRestart(RestartAction action) {
  restartAction = action;
  restartRequestedAt = millis();
  applyPlaybackAccess(PlaybackAccess::Maintenance);
}

bool applyPendingReset() {
  Preferences intent;
  if (!intent.begin(ResetNamespace, false)) return false;
  if (!intent.getBool(ResetKey, false)) return true;
  if (!WifiMgr::eraseSavedProfiles() || !settings.factoryReset() || !oledSavers.factoryReset()) return false;
  if (!update.resetPreferences()) return false;
  return intent.remove(ResetKey);
}

ControlPanel::FactoryResetResult requestFactoryReset() {
  using Result = ControlPanel::FactoryResetResult;
  if (!restartAllowed()) return Result::Busy;
  Preferences intent;
  if (!intent.begin(ResetNamespace, false) || !intent.putBool(ResetKey, true)) {
    LOGE("[RESET] Could not store factory reset request\n");
    return Result::StorageError;
  }
  scheduleRestart(RestartAction::FactoryReset);
  return Result::Scheduled;
}

bool requestRoleChange(DeviceRole role) {
  if (!restartAllowed() || role == activeRole || !control.flushVolumeSave() || !settings.saveRole(role)) return false;
  scheduleRestart(RestartAction::RoleChange);
  return true;
}

bool requestWifiSetup() {
  if (restartPending() || update.busy() || !wifi.requestSetup()) return false;
  applyPlaybackAccess(PlaybackAccess::Maintenance);
  return true;
}

void refreshMdns(bool connected) {
  const IPAddress address = connected ? WiFi.localIP() : IPAddress();
  static IPAddress lastAttempt;
  static uint32_t attemptAt = 0;
  if (address == mdnsAddress && address != IPAddress()) return;
  if (mdnsAddress != IPAddress()) MDNS.end();
  mdnsAddress = IPAddress();
  if (address == IPAddress() || mdnsName.isEmpty()) {
    lastAttempt = IPAddress();
    return;
  }
  const uint32_t now = millis();
  if (address == lastAttempt && now - attemptAt < 5000) return;
  lastAttempt = address;
  attemptAt = now;
  if (MDNS.begin(mdnsName.c_str())) {
    mdnsAddress = address;
    MDNS.addService("http", "tcp", 80);
  }
}

bool refreshNetworkServices() {
  static uint32_t linkEpoch = 0;
  static IPAddress stationAddress;
  const bool connected = wifi.stationReady();
  const IPAddress address = connected ? WiFi.localIP() : IPAddress();
  const uint32_t epoch = wifi.linkEpoch();
  if (connected && !update.busy() && !restartPending() &&
      (epoch != linkEpoch || (stationAddress != IPAddress() && address != stationAddress))) {
    // A disconnect and a new lease can both arrive before the next main loop.
    applyPlaybackAccess(PlaybackAccess::Offline);
    refreshMdns(false);
  }
  linkEpoch = epoch;
  stationAddress = address;
  if (connected) stationWasReady = true;
  const bool maintenance = update.busy() || restartPending() || (!connected && wifi.intentionalSetup());
  applyPlaybackAccess(maintenance ? PlaybackAccess::Maintenance :
                      connected ? PlaybackAccess::Available : PlaybackAccess::Offline);
  refreshMdns(connected);
  return connected;
}

String deviceHostname() {
  String name = wifi.apSsid();
  name.toLowerCase();
  if (name.startsWith("landeck-") && name.length() == 14) return name;

  // Fall back to the station MAC when reading the factory AP identity failed.
  uint8_t mac[6];
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return String();
  char fallback[15];
  snprintf(fallback, sizeof(fallback), "landeck-%02x%02x%02x",
           static_cast<unsigned>(mac[3]), static_cast<unsigned>(mac[4]), static_cast<unsigned>(mac[5]));
  return fallback;
}

const char* updateLabel(FirmwareUpdate::State state) {
  switch (state) {
    case FirmwareUpdate::State::Disabled:       return "No update channel";
    case FirmwareUpdate::State::Checking:      return "Checking...";
    case FirmwareUpdate::State::UpToDate:      return "Up to date";
    case FirmwareUpdate::State::WaitingForIdle: return "Waiting for stop";
    case FirmwareUpdate::State::Downloading:   return "Writing firmware";
    case FirmwareUpdate::State::Rebooting:     return "Restarting";
    case FirmwareUpdate::State::VerifyingBoot: return "Testing new version";
    case FirmwareUpdate::State::RolledBack:     return "Previous version";
    case FirmwareUpdate::State::Blocked:        return "Version blocked";
    case FirmwareUpdate::State::Error:          return "Update failed";
    case FirmwareUpdate::State::Idle:           return "Ready";
  }
  return "";
}

void showLegacyDisplay(const FirmwareUpdate::Status& status, bool maintenance, bool setupUnavailable) {
  if (!legacyDisplay.i2cAddr()) return;
  static uint32_t lastRefresh;
  const uint32_t now = millis();
  if (now - lastRefresh < 600) return;
  lastRefresh = now;
  if (maintenance) {
    legacyDisplay.printRow(0, "MAINTENANCE");
    const char* message = updateLabel(status.state);
    if (restartAction == RestartAction::FactoryReset) message = "Factory reset";
    else if (restartAction == RestartAction::RoleChange) message = "Changing mode";
    legacyDisplay.printRow(1, message);
    legacyDisplay.printRow(2, "");
    legacyDisplay.printRow(3, "");
  } else if (setupUnavailable) {
    legacyDisplay.printRow(0, "SETUP ERROR");
    legacyDisplay.printRow(1, "Restart to retry");
    legacyDisplay.printRow(2, "");
    legacyDisplay.printRow(3, "");
  } else if (wifi.provisioning()) {
    const bool connected = wifi.handingOff();
    const String password = wifi.apPassword();
    legacyDisplay.printRow(0, connected ? "WI-FI CONNECTED" : wifi.apSsid().c_str());
    legacyDisplay.printRow(1, connected ? wifi.ip().c_str() : wifi.apIp().c_str());
    legacyDisplay.printRow(2, connected ? "Open device IP" : password.c_str());
    legacyDisplay.printRow(3, "");
  } else {
    legacyDisplay.printRow(0, audioOk ? control.panelStateLabel() : "AUDIO ERR");
    legacyDisplay.printRow(1, wifi.connected() ? wifi.ip().c_str() : "OFFLINE");
    char row[17];
    snprintf(row, sizeof(row), "VOL %d%%", control.panelVolumePct());
    legacyDisplay.printRow(2, row);
    legacyDisplay.printRow(3, "See serial log");
  }
}

void syncSetupGuide() {
  const bool apActive = wifi.provisioning();
  if (apActive != setupGuideActive) {
    setupGuideActive = apActive;
    web.resetSetupVisit();
    if (apActive) {
      setupSucceeded = false;
      panel.beginSetupGuide();
    } else {
      setupClosedAt = millis();
    }
  }
  if (!wifi.connected() || (!apActive && millis() - setupClosedAt >= 120000)) {
    setupSucceeded = false;
  } else if (apActive && wifi.handingOff() &&
             (web.setupPortalVisited() || WiFi.softAPgetStationNum() > 0 ||
              wifi.userConnection() == WifiMgr::UserConnection::Connected)) {
    setupSucceeded = true;
  }
}

void updatePanel() {
  using Stage = FrontPanel::SetupStage;
  using Connection = WifiMgr::UserConnection;
  const auto status = update.status();
  panel.setDisplay(settings.display());
  panel.setUpdateStatus(status);
  const bool maintenance = update.busy() || restartPending();
  const bool setupUnavailable = !wifi.setupIdentityAvailable() && !wifi.connected() && !wifi.connecting();
  if (restartAction == RestartAction::FactoryReset) {
    panel.showUpdate(100, true);
  } else if (restartAction == RestartAction::RoleChange) {
    panel.showRoleRestart();
  } else if (maintenance || status.state == FirmwareUpdate::State::VerifyingBoot) {
    panel.showUpdate(status.progress);
  } else if (setupSucceeded && !panel.setupGuideDismissed()) {
    panel.showSetup(Stage::Success, nullptr, nullptr, wifi.ip().c_str());
  } else if (setupUnavailable) {
    panel.showSetupUnavailable();
  } else if (setupGuideActive && !wifi.handingOff()) {
    const String password = wifi.apPassword();
    if (password.isEmpty()) {
      panel.showSetupUnavailable();
    } else {
      Stage stage = Stage::JoinHotspot;
      if (web.setupPortalVisited()) {
        switch (wifi.userConnection()) {
          case Connection::Pending: stage = Stage::Connecting; break;
          case Connection::Failed: stage = Stage::ConnectionFailed; break;
          case Connection::SaveFailed: stage = Stage::SaveFailed; break;
          default: stage = Stage::Configure; break;
        }
      } else if (WiFi.softAPgetStationNum() > 0) {
        stage = Stage::OpenPage;
      }
      panel.showSetup(stage, wifi.apSsid().c_str(), password.c_str(), wifi.apIp().c_str());
    }
  } else if (!stationWasReady && wifi.recovering()) {
    panel.showBoot();
  } else if (audioOk) {
    const auto sample = audioLevel.latest();
    panel.setAudioLevel(sample.level, sample.at);
    panel.showPlayback(control, source);
  } else {
    panel.showError();
  }
  panel.pollKeys(!maintenance && !wifi.intentionalSetup() && audioOk ? &control : nullptr);
  showLegacyDisplay(status, maintenance, setupUnavailable);
}

bool startAudio(const AppSettings& saved) {
  if (activeRole == DeviceRole::Slave) return LanDeckReceiver::begin(saved.volumePct);

  source = new (std::nothrow) SourceURL(DummyBck, DummyWs, I2S_PIN_NO_CHANGE, activeRole == DeviceRole::Single);
  if (!source) return false;
  if (activeRole == DeviceRole::Host) return LanDeckHost::begin(*source);

  Player::Config config;
  config.targetMs = saved.targetMs;
  config.startMs = saved.startMs;
  config.gainCeilQ16 = settings.gainCeilQ16();
  config.limitTh = settings.limitThAbs();
  return player.begin(config, source);
}

void appendDiagnostics(String& details) {
  const bool online = wifi.stationReady();
  char line[320];
  snprintf(line, sizeof(line),
           "Wi-Fi %s · RSSI %ld dBm · 信道 %ld\n掉线次数 %u · 最近原因 %u\n",
           online ? "已连接" : "未连接",
           (long)(online ? WiFi.RSSI() : 0), (long)(online ? WiFi.channel() : 0),
           (unsigned)wifi.linkEpoch(), (unsigned)wifi.lastDisconnectReason());
  details += line;
  if (!audioOk) {
    details += F("音频初始化失败\n");
    return;
  }
  if (source) {
    const uint32_t lastPcm = source->lastDecodedPcmMs();
    char age[16] = "—";
    if (lastPcm) snprintf(age, sizeof(age), "%u", (unsigned)(millis() - lastPcm));
    snprintf(line, sizeof(line), "音源压缩缓冲 %u B · 距上次解码 PCM %s ms\n",
             (unsigned)source->bufferedBytes(), age);
    details += line;
  }
  if (activeRole == DeviceRole::Host) {
    snprintf(line, sizeof(line), "UDP 音频发送失败 %u 次\n", (unsigned)LanDeckHost::sendFailures());
  } else if (activeRole == DeviceRole::Slave) {
    const auto st = LanDeckReceiver::stats();
    snprintf(line, sizeof(line),
             "接收端缓冲 %u ms · 欠载 %u · 重缓冲 %u\n"
             "I²S 短写 %u · 零写入 %u · 待写 %u B · 最大输出间隔 %u us\n"
             "UDP 序号缺口 %u · 分片缺口 %u · 乱序或重复 %u · 缓冲丢包 %u\n",
             (unsigned)st.bufferMs, (unsigned)st.under, (unsigned)st.rebufferCount,
             (unsigned)st.shortWrites, (unsigned)st.zeroWrites, (unsigned)st.pendingBytes,
             (unsigned)st.outputGapMaxUs, (unsigned)st.sequenceGaps, (unsigned)st.offsetGaps,
             (unsigned)st.outOfOrder, (unsigned)st.ringDrops);
  } else {
    const auto st = player.stats();
    snprintf(line, sizeof(line),
             "采样率 %u Hz · PCM 缓冲 %u / %u ms\n"
             "欠载 %u · 重缓冲 %u · 丢弃帧 %u · 背压 %u · 限幅 %u\n"
             "I²S 短写 %u · 零写入 %u · 待写 %u B · 最大输出间隔 %u us · DSP 峰值 %u us\n",
             (unsigned)st.sampleRate, (unsigned)st.ringMs, (unsigned)st.targetMs,
             (unsigned)st.under, (unsigned)st.rebufferCount, (unsigned)st.drop,
             (unsigned)st.backpressure, (unsigned)st.limitBlocks, (unsigned)st.shortWrites,
             (unsigned)st.zeroWrites, (unsigned)st.pendingBytes, (unsigned)st.outputGapMaxUs,
             (unsigned)st.dspMaxUs);
  }
  details += line;
}

#if LOG_LEVEL >= 2
void logPlaybackDiagnostics() {
  static uint32_t lastLogged = 0;
  const uint32_t now = millis();
  if (now - lastLogged < 1000 || !audioOk) return;
  const char* state = control.panelStateLabel();
  if (strcmp(state, "PLAYING") && strcmp(state, "BUFFERING")) return;
  lastLogged = now;
  String details;
  if (!details.reserve(520)) return;
  appendDiagnostics(details);
  LOGD("[DIAG] %u ms\n%s", (unsigned)now, details.c_str());
}
#endif

}  // namespace

void audio_process_extern(int16_t* buffer, uint16_t frames, bool* continueI2S) {
  if (activeRole == DeviceRole::Single) player.onExternalPCM(buffer, frames, continueI2S);
  // Host relies on the decoder's I²S timing and patched PCM callback, as before.
  else if (continueI2S) {
    *continueI2S = activeRole == DeviceRole::Host && source && source->acceptsDecoderPCM();
  }
}

void setup() {
  Serial.begin(115200);
#if LOG_LEVEL < 2
  // FirmwareUpdate reports the outcome once at the application level.
  esp_log_level_set("esp-tls", ESP_LOG_NONE);
  esp_log_level_set("TRANSPORT_BASE", ESP_LOG_NONE);
  esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
#endif
  const bool allowBootAutoPlay = LoopWatchdog::prepareBoot();
  // Release builds can have a different default role from this USB-flashed build.
  update.begin([]() { return settings.saveRole(activeRole); });
  const bool resetOk = applyPendingReset();
  settingsOk = settings.begin() && resetOk;
  activeRole = settings.role();
  if (!resetOk) LOGE("[RESET] Could not finish factory reset\n");
  else if (!settingsOk) LOGE("[SET] Initialization failed\n");
  oledSavers.begin();

  FrontPanel::ActionCallbacks actions;
  actions.wifiSetup = requestWifiSetup;
  actions.factoryReset = []() { requestFactoryReset(); };
  actions.checkUpdate = []() { return update.request(); };
  actions.saveDisplay = [](const DisplaySettings& value) { return settings.saveDisplay(value); };
  actions.setAutoUpdate = [](bool enabled) { return update.setEnabled(enabled); };
  panel.configure(actions, settings.display());
  oledOk = panel.begin(DisplaySda, DisplayScl);
  panel.showBoot();
  if (!oledOk && legacyDisplay.begin()) legacyDisplay.clear();

  WifiMgr::Config wifiConfig;
  wifiConfig.apSsid = "LanDeck";
  wifiConfig.useDeviceIdentity = true;
  wifi.begin(wifiConfig);
  mdnsName = deviceHostname();
  web.setLanHostname(mdnsName);

  const AppSettings& saved = settings.get();
  audioOk = startAudio(saved);
  if (!audioOk) LOGE("[PLAYER] Audio initialization failed\n");

  control.attach(audioOk ? source : nullptr, LanDeckHost::distribution(),
                 audioOk && activeRole == DeviceRole::Host ? LanDeckHost::setVolumePct : nullptr);
  if (audioOk && source && radio.begin()) control.attachRadio(radio, allowBootAutoPlay);
  control.attachServices(audioOk && activeRole == DeviceRole::Single ? &player : nullptr, &settings, &wifi);
  ControlPanel::ReceiverControls receiver;
  if (audioOk && activeRole == DeviceRole::Slave) {
    receiver.volumePct = LanDeckReceiver::volumePct;
    receiver.setVolumePct = LanDeckReceiver::setVolumePct;
    receiver.isPlaying = LanDeckReceiver::isPlaying;
    receiver.sampleRate = LanDeckReceiver::sampleRate;
    receiver.hostAddress = LanDeckReceiver::hostAddress;
  }
  control.attachDeviceRole(activeRole, requestRoleChange, receiver);
  control.attachAdministration([](bool write) { return web.authorize(write); }, requestFactoryReset);
  ControlPanel::WebLoginControls webLogin;
  webLogin.appendForm = [](String& page, bool expanded, const char* message) {
    web.appendSecurityForm(page, expanded, message);
  };
  webLogin.save = [](const char*& message) { return web.saveSecurity(message); };
  control.attachWebLogin(webLogin);
  web.setDiagnostics(appendDiagnostics);
  web.begin();
  panel.setWebCode(web.code());
  if (!oledOk) LOGI("[WEB] Settings login code %s\n", web.code());
  control.begin(saved.deviceName);
  control.applySettingsNow();
  LoopWatchdog::begin();
}

static void loopOnce() {
  if (restartPending() && millis() - restartRequestedAt >= 350) ESP.restart();
  wifi.loop();
  syncSetupGuide();
  refreshNetworkServices();

  if (audioOk && ((activeRole == DeviceRole::Single && player.takeTrackEnded()) ||
                 (activeRole == DeviceRole::Host && LanDeckHost::takeTrackEnded()))) {
    control.onTrackEnded();
  }
  control.loop();
  const bool connected = refreshNetworkServices();
  bool stopped;
  if (activeRole == DeviceRole::Slave) {
    stopped = LanDeckReceiver::idleForUpdate();
  } else if (update.immediateInstallInProgress()) {
    // Maintenance can queue the radio to resume if installing fails. Wait for the
    // stopped source and its remaining PCM, independently of that queued intent.
    stopped = !source || !source->isRunning();
    if (stopped && audioOk && activeRole == DeviceRole::Single) {
      const auto output = player.stats();
      stopped = !output.playing && !output.ringBytes && !output.pendingBytes;
    }
  } else {
    stopped = control.idleForUpdate();
  }
  update.tick(connected && !restartPending(), stopped,
              settingsOk && wifi.healthy() && audioOk && !restartPending());
  const bool playable = connected && !update.busy() && !restartPending();
  if (connected && !playable) applyPlaybackAccess(PlaybackAccess::Maintenance);
  updatePanel();

  // The receiver also drains/mutes its DAC when waiting for Wi-Fi or maintenance.
  if (audioOk && activeRole == DeviceRole::Slave) LanDeckReceiver::loop();
#if LOG_LEVEL >= 2
  logPlaybackDiagnostics();
#endif
  if (!audioOk || !playable) return;
  if (activeRole == DeviceRole::Single) player.loop();
  else if (activeRole == DeviceRole::Host) LanDeckHost::loop();
}

void loop() {
  loopOnce();
  LoopWatchdog::progress();
}
