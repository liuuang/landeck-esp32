#include "wifi_mgr.h"
#include "logx.h"

#include <Preferences.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <nvs.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

namespace {
constexpr char NvsNamespace[] = "wifi";
// Keep device credentials outside the namespace cleared by factory reset.
constexpr char IdentityNamespace[] = "deviceident";
constexpr char SetupPasswordKey[] = "ap_pass";
constexpr char DevicePasswordAlphabet[] = "346789ACDEFHJKMNPRTXY";
constexpr char ProfilesKey[] = "profiles";
constexpr char LegacySsidKey[] = "ssid";
constexpr char LegacyPasswordKey[] = "pwd";
constexpr uint32_t ReplyGraceMs = 500;
constexpr uint32_t DisconnectGraceMs = 150;
constexpr uint32_t DisconnectTimeoutMs = 1000;
constexpr uint32_t ApRetryMs = 3000;
constexpr uint32_t ScanTimeoutMs = 7000;
constexpr uint32_t ScanRetryMs = 450;
constexpr uint32_t ScanStopTimeoutMs = 1000;
constexpr uint8_t UserScanAttempts = 2;
constexpr uint32_t SavedRetryMs[] = {5000, 10000, 20000, 30000};
constexpr char ApStartFailure[] = "配网热点启动失败，正在重试";
constexpr char ApStopFailure[] = "关闭配网热点失败，正在重试";
constexpr char IdentityFailure[] = "设备配网凭据不可用";
constexpr char NoApFailure[] = "未找到 Wi-Fi，请检查路由器和信号";
constexpr char AuthFailure[] = "Wi-Fi 验证失败，请检查密码和路由器加密方式";
constexpr char DhcpFailure[] = "已连接路由器，但未获得 IP 地址";
constexpr char LinkFailure[] = "连接 Wi-Fi 超时，请检查路由器和信号";
constexpr char PreviousLinkFailure[] = "未能断开当前 Wi-Fi，请重试";

const char* connectionFailure(uint8_t reason, bool associated) {
  if (associated) return DhcpFailure;
  switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
      return NoApFailure;
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return AuthFailure;
    default:
      return LinkFailure;
  }
}

void generateDevicePassword(char* password, size_t length) {
  constexpr unsigned Symbols = sizeof(DevicePasswordAlphabet) - 1;
  constexpr unsigned Limit = 256U / Symbols * Symbols;
  // Wi-Fi is already running and feeding hardware entropy into the RNG.
  for (size_t i = 0; i < length;) {
    const unsigned sample = esp_random() & 0xffU;
    if (sample < Limit) password[i++] = DevicePasswordAlphabet[sample % Symbols];
  }
  password[length] = '\0';
}
}

bool WifiMgr::begin(const Config& config) {
  m_config = config;
  m_userConnection = UserConnection::None;
  m_userConnectionIp = String();
  m_setupIdentityAvailable = !config.useDeviceIdentity;
  std::memset(m_apPassword, 0, sizeof(m_apPassword));
  m_apSsid = config.apSsid ? config.apSsid : "";
  // Reserve seven bytes for '-' and the six-digit factory MAC suffix.
  const size_t maxNameLength = config.useDeviceIdentity ? 25 : 32;
  if (m_apSsid.isEmpty() || m_apSsid.length() > maxNameLength) {
    m_apSsid = config.useDeviceIdentity ? "LanDeck" : "Marshall-Base-Setup";
  }

  m_storageHealthy = loadProfiles();
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  WiFi.setSleep(false);
  WiFi.onEvent([this](WiFiEvent_t event, WiFiEventInfo_t info) {
    portENTER_CRITICAL(&m_radioMux);
    switch (event) {
      case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        m_radioEvents.associated = true;
        break;
      case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        m_radioEvents.associated = true;
        m_radioEvents.hasIp = true;
        ++m_radioEvents.ipCount;
        break;
      case ARDUINO_EVENT_WIFI_SCAN_DONE:
        ++m_radioEvents.scanDoneCount;
        m_radioEvents.scanStatus = info.wifi_scan_done.status;
        m_radioEvents.scanRecords = info.wifi_scan_done.number;
        break;
      case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        m_radioEvents.reason = info.wifi_sta_disconnected.reason;
        ++m_radioEvents.disconnectCount;
        [[fallthrough]];
      case ARDUINO_EVENT_WIFI_STA_STOP:
      case ARDUINO_EVENT_WIFI_STA_LOST_IP:
        if (m_radioEvents.hasIp) {
          ++m_radioEvents.linkEpoch;
          m_radioEvents.lostReason = event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED
                                    ? m_radioEvents.reason : 0;
        }
        m_radioEvents.hasIp = false;
        if (event != ARDUINO_EVENT_WIFI_STA_LOST_IP) m_radioEvents.associated = false;
        break;
      default:
        break;
    }
    portEXIT_CRITICAL(&m_radioMux);
  });
  m_initialized = WiFi.mode(WIFI_STA);
  if (!m_initialized) {
    m_status = "Wi-Fi 初始化失败";
    return false;
  }
  if (m_config.useDeviceIdentity) {
    m_setupIdentityAvailable = loadSetupIdentity();
    if (!m_setupIdentityAvailable) LOGE("[WIFI] %s\n", IdentityFailure);
  }
  m_status = m_storageHealthy ? "正在启动 Wi-Fi" : "读取已保存网络失败";
  changePhase(Phase::StartRecovery);
  return healthy() && m_setupIdentityAvailable;
}

bool WifiMgr::loadSetupIdentity() {
  uint8_t mac[6];
  if (esp_efuse_mac_get_default(mac) != ESP_OK) return false;
  char ssid[33];
  const int length = std::snprintf(ssid, sizeof(ssid), "%s-%02X%02X%02X", m_apSsid.c_str(),
                                   static_cast<unsigned>(mac[3]), static_cast<unsigned>(mac[4]),
                                   static_cast<unsigned>(mac[5]));
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(ssid)) return false;
  m_apSsid = ssid;
  if (m_apSsid.length() != static_cast<size_t>(length)) return false;

  nvs_handle_t nvs;
  if (nvs_open(IdentityNamespace, NVS_READWRITE, &nvs) != ESP_OK) return false;
  char password[sizeof(m_apPassword)] = {};
  size_t size = sizeof(password);
  const esp_err_t result = nvs_get_str(nvs, SetupPasswordKey, password, &size);
  bool valid = result == ESP_OK && size == sizeof(password) &&
               password[DevicePasswordLength] == '\0' &&
               std::strspn(password, DevicePasswordAlphabet) == DevicePasswordLength;
  if (result == ESP_ERR_NVS_NOT_FOUND) {
    generateDevicePassword(password, DevicePasswordLength);
    valid = nvs_set_str(nvs, SetupPasswordKey, password) == ESP_OK && nvs_commit(nvs) == ESP_OK;
  }
  nvs_close(nvs);
  if (valid) std::memcpy(m_apPassword, password, sizeof(m_apPassword));
  return valid;
}

bool WifiMgr::validCredentials(const String& ssid, const String& password) {
  if (!ssid.length() || ssid.length() > 32 || password.length() > 64 ||
      ssid.length() != std::strlen(ssid.c_str()) ||
      password.length() != std::strlen(password.c_str())) {
    return false;
  }
  if (password.isEmpty()) return true;
  if (password.length() < 8) return false;
  if (password.length() < 64) return true;
  for (size_t i = 0; i < password.length(); ++i) {
    const char c = password[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
          (c >= 'A' && c <= 'F'))) {
      return false;
    }
  }
  return true;
}

bool WifiMgr::loadProfiles() {
  Preferences nvs;
  if (!nvs.begin(NvsNamespace, false)) return false;
  if (nvs.isKey(ProfilesKey)) {
    if (nvs.getBytesLength(ProfilesKey) != sizeof(m_store) ||
        nvs.getBytes(ProfilesKey, &m_store, sizeof(m_store)) != sizeof(m_store) ||
        m_store.version != 1 || m_store.count > MaxProfiles) {
      m_store = ProfileStore{};
      return false;
    }
    for (size_t i = 0; i < m_store.count; ++i) {
      const Profile& profile = m_store.profiles[i];
      if (!std::memchr(profile.ssid, 0, sizeof(profile.ssid)) ||
          !std::memchr(profile.password, 0, sizeof(profile.password)) ||
          !validCredentials(profile.ssid, profile.password) ||
          findProfile(profile.ssid) != static_cast<int>(i)) {
        m_store = ProfileStore{};
        return false;
      }
    }
    return true;
  }

  if (!nvs.isKey(LegacySsidKey)) return true;
  const String ssid = nvs.getString(LegacySsidKey);
  const String password = nvs.isKey(LegacyPasswordKey)
                        ? nvs.getString(LegacyPasswordKey) : String();
  if (ssid.isEmpty()) return true;
  if (!validCredentials(ssid, password)) return false;

  Profile& profile = m_store.profiles[0];
  ssid.toCharArray(profile.ssid, sizeof(profile.ssid));
  password.toCharArray(profile.password, sizeof(profile.password));
  m_store.count = 1;
  if (nvs.putBytes(ProfilesKey, &m_store, sizeof(m_store)) != sizeof(m_store)) return false;
  return true;
}

bool WifiMgr::writeProfiles(const ProfileStore& store) {
  Preferences nvs;
  if (!nvs.begin(NvsNamespace, false) ||
      nvs.putBytes(ProfilesKey, &store, sizeof(store)) != sizeof(store)) {
    m_storageHealthy = false;
    return false;
  }
  m_store = store;
  m_storageHealthy = true;
  // Older builds on the other OTA slot can still reconnect to the most recent network.
  if (store.count) {
    nvs.putString(LegacyPasswordKey, store.profiles[0].password);
    nvs.putString(LegacySsidKey, store.profiles[0].ssid);
  } else {
    if (nvs.isKey(LegacySsidKey)) nvs.remove(LegacySsidKey);
    if (nvs.isKey(LegacyPasswordKey)) nvs.remove(LegacyPasswordKey);
  }
  return true;
}

int WifiMgr::findProfile(const char* ssid) const {
  for (size_t i = 0; i < m_store.count; ++i) {
    if (std::strcmp(m_store.profiles[i].ssid, ssid) == 0) return static_cast<int>(i);
  }
  return -1;
}

bool WifiMgr::remember(const Profile& profile) {
  const int index = findProfile(profile.ssid);
  if (index == 0 && std::strcmp(m_store.profiles[0].password, profile.password) == 0 &&
      m_storageHealthy) {
    return true;
  }
  if (index < 0 && m_store.count == MaxProfiles) return false;

  std::unique_ptr<ProfileStore> next(new (std::nothrow) ProfileStore(m_store));
  if (!next) return false;
  const size_t end = index >= 0 ? static_cast<size_t>(index) : next->count++;
  for (size_t i = end; i > 0; --i) next->profiles[i] = next->profiles[i - 1];
  next->profiles[0] = profile;
  return writeProfiles(*next);
}

String WifiMgr::profileSsid(size_t index) const {
  return index < m_store.count ? String(m_store.profiles[index].ssid) : String();
}

bool WifiMgr::connected() const {
  return m_initialized && WiFi.status() == WL_CONNECTED &&
         WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

bool WifiMgr::connecting() const {
  return m_phase != Phase::Idle && m_phase != Phase::Handoff && !backgroundRecovery();
}

bool WifiMgr::stationReady() const {
  return m_radioState.hasIp && connected() &&
         (m_phase == Phase::Handoff || (m_phase == Phase::Idle && !intentionalSetup()));
}

bool WifiMgr::intentionalSetup() const {
  return m_manualAp || m_userHandoff || m_userRecovery ||
         m_phase == Phase::QueueConnect || m_phase == Phase::TryUser;
}

bool WifiMgr::recovering() const {
  return m_phase == Phase::StartRecovery || m_phase == Phase::ScanSaved ||
         m_phase == Phase::TrySaved ||
         ((m_phase == Phase::Idle || m_phase == Phase::EnterSetup) && m_retryDelay != 0);
}

bool WifiMgr::backgroundRecovery() const {
  return m_apActive && !m_userRecovery &&
         (m_phase == Phase::StartRecovery || m_phase == Phase::ScanSaved ||
          m_phase == Phase::TrySaved);
}

bool WifiMgr::canStartUserOperation() const {
  return m_initialized && (m_phase == Phase::Idle || backgroundRecovery()) && !scanInProgress();
}

void WifiMgr::interruptBackgroundRecovery() {
  if (!backgroundRecovery()) return;
  if (m_phase == Phase::ScanSaved) stopScan();
  if (m_phase == Phase::TrySaved && m_attemptStarted) WiFi.disconnect();
  m_attemptProfile = Profile{};
  m_attemptStarted = false;
  m_retryAt = millis();
  m_retryDelay = SavedRetryMs[0];
  changePhase(Phase::Idle);
}

void WifiMgr::resetRetry() {
  m_retryDelay = 0;
  m_backoffStep = 0;
  m_recoveryCursor = 0;
}

String WifiMgr::ip() const {
  return connected() ? WiFi.localIP().toString() : String();
}

String WifiMgr::apIp() const {
  return m_apActive ? WiFi.softAPIP().toString() : String();
}

void WifiMgr::changePhase(Phase phase) {
  m_phase = phase;
  m_phaseAt = millis();
}

WifiMgr::RequestResult WifiMgr::requestConnect(const String& ssid, const String& password) {
  if (!canStartUserOperation()) return RequestResult::Busy;
  if (!validCredentials(ssid, password)) return RequestResult::Invalid;
  if (findProfile(ssid.c_str()) < 0 && m_store.count == MaxProfiles) return RequestResult::Full;

  interruptBackgroundRecovery();
  m_pendingProfile = Profile{};
  ssid.toCharArray(m_pendingProfile.ssid, sizeof(m_pendingProfile.ssid));
  password.toCharArray(m_pendingProfile.password, sizeof(m_pendingProfile.password));
  m_userConnection = UserConnection::Pending;
  m_userConnectionIp = String();
  m_preferredSsid = connected() ? WiFi.SSID() : String();
  m_recoveryError = nullptr;
  m_userHandoff = false;
  m_apActivityAt = millis();
  m_status = "正在验证网络连接";
  changePhase(Phase::QueueConnect);
  return RequestResult::Accepted;
}

WifiMgr::RequestResult WifiMgr::requestConnectSaved(const String& ssid) {
  if (!validCredentials(ssid, "")) return RequestResult::Invalid;
  const int index = findProfile(ssid.c_str());
  if (index < 0) return RequestResult::NotFound;
  return requestConnect(ssid, m_store.profiles[index].password);
}

WifiMgr::RequestResult WifiMgr::forgetProfile(const String& ssid) {
  if (!canStartUserOperation()) return RequestResult::Busy;
  if (!validCredentials(ssid, "")) return RequestResult::Invalid;
  const int index = findProfile(ssid.c_str());
  if (index < 0) return RequestResult::NotFound;
  std::unique_ptr<ProfileStore> next(new (std::nothrow) ProfileStore(m_store));
  if (!next) return RequestResult::StorageError;
  --next->count;
  for (size_t i = static_cast<size_t>(index); i < next->count; ++i) {
    next->profiles[i] = next->profiles[i + 1];
  }
  next->profiles[next->count] = Profile{};
  if (!writeProfiles(*next)) return RequestResult::StorageError;

  interruptBackgroundRecovery();
  m_apActivityAt = millis();
  if (ssid == m_stationSsid || (connected() && ssid == WiFi.SSID())) {
    m_preferredSsid = String();
    m_recoveryError = nullptr;
    m_userRecovery = true;
    resetRetry();
    changePhase(Phase::StartRecovery);
  }
  return RequestResult::Accepted;
}

WifiMgr::RequestResult WifiMgr::forgetAll() {
  if (!canStartUserOperation()) return RequestResult::Busy;
  m_storageHealthy = eraseSavedProfiles();
  if (!m_storageHealthy) return RequestResult::StorageError;
  interruptBackgroundRecovery();
  for (Profile& profile : m_store.profiles) profile = Profile{};
  m_store.count = 0;
  m_preferredSsid = String();
  m_recoveryError = nullptr;
  resetRetry();
  m_apActivityAt = millis();
  if (!m_apActive && connected()) m_status = "已连接 Wi-Fi";
  return RequestResult::Accepted;
}

bool WifiMgr::eraseSavedProfiles() {
  Preferences nvs;
  return nvs.begin(NvsNamespace, false) && nvs.clear();
}

bool WifiMgr::requestSetup() {
  if (!m_initialized || m_phase == Phase::QueueConnect || m_phase == Phase::TryUser ||
      m_phase == Phase::Handoff || m_phase == Phase::StartRecovery || m_phase == Phase::ExitSetup) {
    return false;
  }
  if (!m_setupIdentityAvailable) {
    m_status = IdentityFailure;
    return false;
  }
  m_apActivityAt = millis();
  if (!m_apActive) {
    if (scanInProgress()) return false;
    m_manualAp = true;
    m_recoveryError = nullptr;
    if (m_phase == Phase::TrySaved && m_attemptStarted) WiFi.disconnect();
    if (m_phase == Phase::ScanSaved) stopScan();
    m_status = "正在开启配网热点";
    changePhase(Phase::EnterSetup);
  }
  return true;
}

bool WifiMgr::canCancelSetup() const {
  return m_apActive && m_manualAp && m_phase == Phase::Idle && !scanInProgress();
}

bool WifiMgr::cancelSetup() {
  if (!canCancelSetup()) return false;
  changePhase(Phase::ExitSetup);
  return true;
}

bool WifiMgr::requestScan() {
  if (scanInProgress()) return true;
  if (!canStartUserOperation()) return false;
  interruptBackgroundRecovery();
  m_userScan = ScanState::Pending;
  m_userScanAttempts = 0;
  m_scanPassive = false;
  m_scanQueuedAt = m_apActivityAt = millis();
  return true;
}

bool WifiMgr::scanResult(size_t index, ScanResult& result) const {
  if (index >= m_scanCount) return false;
  result = m_scanResults[index];
  return true;
}

void WifiMgr::startScan(bool passive) {
  // The installed Arduino scanner leaves home-channel dwell uninitialized.
  // Its event handler still collects records for a driver-started async scan.
  wifi_scan_config_t config{};
  config.scan_type = passive ? WIFI_SCAN_TYPE_PASSIVE : WIFI_SCAN_TYPE_ACTIVE;
  config.scan_time.active.min = 100;
  config.scan_time.active.max = 240;
  config.scan_time.passive = 300;
  config.home_chan_dwell_time = 30;
  WiFi.scanDelete();
  m_scanDoneAtStart = m_radioState.scanDoneCount;
  if (scanInProgress()) ++m_userScanAttempts;
  const esp_err_t result = esp_wifi_scan_start(&config, false);
  if (result == ESP_OK) {
    m_scanAt = millis();
    m_radioScan = RadioScan::Running;
    return;
  }
  LOGW("[WIFI] Scan start failed: %s\n", esp_err_to_name(result));
  if (scanInProgress() && result == ESP_ERR_WIFI_STATE && !connected()) WiFi.disconnect();
  finishScanAttempt(false, 0);
}

void WifiMgr::stopScan() {
  if (m_radioScan != RadioScan::Running) return;
  esp_wifi_scan_stop();
  // Drain the stop event before starting another scan. The Arduino event
  // task reads the driver's records before it publishes our event snapshot.
  m_radioScan = RadioScan::Stopping;
  m_scanAt = millis();
}

void WifiMgr::pollScan(uint32_t now) {
  if (m_radioScan == RadioScan::Idle) return;
  if (m_radioState.scanDoneCount == m_scanDoneAtStart) {
    if (m_radioScan == RadioScan::Running && now - m_scanAt >= ScanTimeoutMs) {
      LOGW("[WIFI] Scan timed out\n");
      stopScan();
      finishScanAttempt(false, 0);
    } else if (m_radioScan == RadioScan::Stopping && now - m_scanAt >= ScanStopTimeoutMs) {
      // The driver may already be idle when a timed-out scan is stopped.
      m_radioScan = RadioScan::Idle;
    }
    return;
  }
  if (m_radioScan == RadioScan::Running) {
    const int16_t count = WiFi.scanComplete();
    if (m_radioState.scanStatus == 0 && count >= 0 && (count > 0 || !m_radioState.scanRecords)) {
      collectScan(count);
    } else {
      LOGW("[WIFI] Scan failed (driver %lu, reported %u, read %d)\n",
           static_cast<unsigned long>(m_radioState.scanStatus),
           static_cast<unsigned>(m_radioState.scanRecords), static_cast<int>(count));
      finishScanAttempt(false, 0);
    }
  }
  WiFi.scanDelete();
  m_radioScan = RadioScan::Idle;
}

void WifiMgr::collectScan(int16_t count) {
  size_t found = 0;
  for (int i = 0; i < count && i <= UINT8_MAX; ++i) {
    const String ssid = WiFi.SSID(static_cast<uint8_t>(i));
    if (ssid.isEmpty()) continue;
    if (m_phase == Phase::ScanSaved) {
      const int profile = findProfile(ssid.c_str());
      if (profile >= 0) m_visible[profile] = true;
      continue;
    }
    const int32_t rssi = WiFi.RSSI(static_cast<uint8_t>(i));
    size_t slot = 0;
    while (slot < found && m_scanResults[slot].ssid != ssid) ++slot;
    if (slot == found) {
      if (found == MaxScanResults) break;
      ++found;
    } else if (m_scanResults[slot].rssi >= rssi) {
      continue;
    }
    ScanResult& result = m_scanResults[slot];
    result.ssid = ssid;
    result.rssi = rssi;
    result.secure = WiFi.encryptionType(static_cast<uint8_t>(i)) != WIFI_AUTH_OPEN;
  }
  finishScanAttempt(true, found);
}

void WifiMgr::finishScanAttempt(bool succeeded, size_t found) {
  if (!scanInProgress()) return;
  if ((!succeeded || !found) && m_userScanAttempts < UserScanAttempts) {
    // A passive pass can recover visible SSIDs that missed an active probe.
    m_scanPassive = succeeded;
    m_scanQueuedAt = millis();
    return;
  }
  m_userScan = succeeded ? ScanState::Complete : ScanState::Failed;
  if (succeeded) {
    m_scanCount = found;
    LOGD("[WIFI] Scan found %u visible networks\n", static_cast<unsigned>(found));
  }
}

void WifiMgr::beginRecovery() {
  m_retryDelay = 0;
  const int onlineProfile = connected() ? findProfile(WiFi.SSID().c_str()) : -1;
  if (onlineProfile >= 0) {
    m_attemptProfile = m_store.profiles[onlineProfile];
    finishSavedConnection();
    return;
  }
  if (!m_store.count) {
    if (m_radioState.associated || connected()) WiFi.disconnect();
    m_stationSsid = String();
    m_userRecovery = false;
    m_status = m_storageHealthy ? "等待配网" : "读取已保存网络失败，请重新配网";
    changePhase(Phase::EnterSetup);
    return;
  }
  m_recoveryAt = millis();
  m_recoveryPreferred = findProfile(m_preferredSsid.isEmpty() ? m_stationSsid.c_str() :
                                                               m_preferredSsid.c_str());
  if (m_recoveryPreferred < 0) m_recoveryPreferred = 0;
  m_preferredSsid = String();
  m_tryingPreferred = true;
  m_attemptFailure = nullptr;
  m_status = m_recoveryError ? m_recoveryError : "正在连接已保存的 Wi-Fi";
  beginAttempt(m_store.profiles[m_recoveryPreferred], Phase::TrySaved,
               m_radioState.associated || connected());
}

void WifiMgr::orderSavedAlternatives() {
  m_orderCount = 0;
  m_profilesTried = 0;
  for (bool visible : {true, false}) {
    for (size_t i = 0; i < m_store.count; ++i) {
      if (m_visible[i] == visible && static_cast<int>(i) != m_recoveryPreferred) {
        m_profileOrder[m_orderCount++] = static_cast<uint8_t>(i);
      }
    }
  }
  if (m_orderCount) m_recoveryCursor %= m_orderCount;
  if (!m_recoveryError) m_status = "正在连接已保存的 Wi-Fi";
  tryNextProfile();
}

void WifiMgr::finishRecoveryRound() {
  if (m_attemptStarted) WiFi.disconnect();
  m_attemptStarted = false;
  m_attemptProfile = Profile{};
  m_status = m_recoveryError ? m_recoveryError :
             m_attemptFailure ? m_attemptFailure : "已保存的网络暂不可用";
  m_recoveryError = nullptr;
  m_userRecovery = false;
  m_retryAt = millis();
  m_retryDelay = SavedRetryMs[m_backoffStep];
  if (m_backoffStep == 0) {
    LOGW("[WIFI] %s，%lu ms 后后台重试\n", m_status, static_cast<unsigned long>(m_retryDelay));
  } else {
    LOGD("[WIFI] %s，%lu ms 后后台重试\n", m_status, static_cast<unsigned long>(m_retryDelay));
  }
  if (size_t(m_backoffStep) + 1 < sizeof(SavedRetryMs) / sizeof(SavedRetryMs[0])) ++m_backoffStep;
  changePhase(!m_apActive && m_setupIdentityAvailable ? Phase::EnterSetup : Phase::Idle);
}

void WifiMgr::tryNextProfile() {
  if (m_profilesTried >= m_orderCount || millis() - m_recoveryAt >= m_config.recoveryBudgetMs) {
    finishRecoveryRound();
    return;
  }
  const Profile& profile = m_store.profiles[m_profileOrder[m_recoveryCursor]];
  ++m_profilesTried;
  m_recoveryCursor = (m_recoveryCursor + 1) % m_orderCount;
  beginAttempt(profile, Phase::TrySaved, m_attemptStarted);
}

void WifiMgr::beginAttempt(const Profile& profile, Phase phase, bool disconnectFirst) {
  if (disconnectFirst) WiFi.disconnect();
  m_attemptProfile = profile;
  m_attemptStarted = false;
  m_attemptWaitForDisconnect = disconnectFirst;
  changePhase(phase);
}

WifiMgr::Attempt WifiMgr::pollAttempt() {
  const uint32_t now = millis();
  const bool exhausted = m_phase == Phase::TrySaved && now - m_recoveryAt >= m_config.recoveryBudgetMs;
  if (!m_attemptStarted) {
    if (exhausted) return Attempt::Failed;
    if (m_attemptWaitForDisconnect && now - m_phaseAt < DisconnectGraceMs) return Attempt::Waiting;
    if (m_phase == Phase::TryUser && m_attemptWaitForDisconnect && m_radioState.associated) {
      if (now - m_phaseAt < DisconnectTimeoutMs) return Attempt::Waiting;
      m_attemptFailure = PreviousLinkFailure;
      return Attempt::Failed;
    }
    WiFi.setMinSecurity(m_attemptProfile.password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN);
    m_attemptAt = now;
    portENTER_CRITICAL(&m_radioMux);
    m_attemptDisconnectCount = m_radioEvents.disconnectCount;
    m_attemptIpCount = m_radioEvents.ipCount;
    portEXIT_CRITICAL(&m_radioMux);
    m_attemptStarted = true;
    // begin() returns the current asynchronous status on a successful start.
    // Give the driver and DHCP the full window, including its first-join retry.
    const auto status = WiFi.begin(m_attemptProfile.ssid, m_attemptProfile.password);
    LOGD("[WIFI] Connecting to %s (start status %d)\n", m_attemptProfile.ssid, (int)status);
  }
  // A lease from the original connection cannot validate an edited password.
  const bool freshIp = m_phase != Phase::TryUser || m_radioState.ipCount != m_attemptIpCount;
  if (freshIp && m_radioState.hasIp && connected() && WiFi.SSID() == m_attemptProfile.ssid) {
    return Attempt::Online;
  }

  if (now - m_attemptAt >= m_config.connectTimeoutMs || exhausted) {
    const uint8_t reason = m_radioState.disconnectCount == m_attemptDisconnectCount ? 0 : m_radioState.reason;
    m_attemptFailure = connectionFailure(reason, m_radioState.associated);
    LOGD("[WIFI] Connection to %s failed after %lu ms (%s, reason %u)\n", m_attemptProfile.ssid,
         static_cast<unsigned long>(now - m_attemptAt), m_attemptFailure, static_cast<unsigned>(reason));
    return Attempt::Failed;
  }
  return Attempt::Waiting;
}

void WifiMgr::finishSavedConnection() {
  m_stationSsid = m_attemptProfile.ssid;
  const bool saved = remember(m_attemptProfile);
  if (m_recoveryError) {
    m_status = "切换未完成，已连接到保存的网络";
  } else {
    m_status = saved ? "已连接 Wi-Fi" : "已连接 Wi-Fi，本次网络顺序未保存";
  }
  LOGI("[WIFI] 已连接 Wi-Fi（%s），IP %s\n", m_stationSsid.c_str(), ip().c_str());
  m_preferredSsid = String();
  m_recoveryError = nullptr;
  m_attemptProfile = Profile{};
  m_attemptStarted = false;
  m_userRecovery = false;
  resetRetry();
  if (m_apActive && (!m_manualAp || m_userHandoff)) changePhase(Phase::Handoff);
  else changePhase(m_manualAp && !m_apActive ? Phase::EnterSetup : Phase::Idle);
}

void WifiMgr::finishUserAttempt(Attempt result) {
  const bool saved = result == Attempt::Online && remember(m_attemptProfile);
  if (saved) {
    m_userConnection = UserConnection::Connected;
    m_userConnectionIp = ip();
    m_stationSsid = m_attemptProfile.ssid;
    m_status = "已连接并保存";
    m_preferredSsid = String();
    m_manualAp = false;
    m_userHandoff = m_apActive;
    resetRetry();
    changePhase(m_apActive ? Phase::Handoff : Phase::Idle);
  } else {
    m_userConnection = result == Attempt::Online ? UserConnection::SaveFailed : UserConnection::Failed;
    WiFi.disconnect();
    m_status = result == Attempt::Online
             ? "已验证网络，保存失败，请重试"
             : m_attemptFailure ? m_attemptFailure : LinkFailure;
    m_apActivityAt = millis();
    if (m_apActive && m_preferredSsid.isEmpty()) {
      if (m_store.count) {
        m_retryAt = millis();
        m_retryDelay = SavedRetryMs[0];
      }
      changePhase(Phase::Idle);
    } else {
      m_recoveryError = m_status;
      m_userRecovery = true;
      changePhase(Phase::StartRecovery);
    }
  }
  m_attemptProfile = Profile{};
  m_attemptStarted = false;
}

void WifiMgr::enterSetup() {
  if (!m_setupIdentityAvailable) {
    m_status = IdentityFailure;
    changePhase(Phase::Idle);
    return;
  }
  if (!m_apActive) {
    if (!m_config.useDeviceIdentity) {
      constexpr char Alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
      static_assert(sizeof(Alphabet) == 33, "AP passphrase alphabet must have 32 symbols");
      constexpr size_t LegacyPasswordLength = 10;
      for (size_t i = 0; i < LegacyPasswordLength; ++i) {
        m_apPassword[i] = Alphabet[esp_random() & 31U];
      }
    }
    m_apActive = WiFi.mode(WIFI_AP_STA) && WiFi.softAP(m_apSsid.c_str(), m_apPassword, 1, false, 4);
    if (!m_apActive) {
      WiFi.mode(WIFI_STA);
      m_status = ApStartFailure;
      if (!connected() && m_store.count && !m_retryDelay) {
        m_retryAt = millis();
        m_retryDelay = SavedRetryMs[0];
      }
      changePhase(Phase::EnterSetup);
      return;
    }
    m_apActivityAt = millis();
    m_userConnection = UserConnection::None;
    m_userConnectionIp = String();
    LOGI("[WIFI] 配网热点已开启，IP %s\n", apIp().c_str());
  }
  if (m_manualAp || m_status == ApStartFailure) {
    m_status = "配网热点已开启";
  }
  m_attemptProfile = Profile{};
  changePhase(Phase::Idle);
}

void WifiMgr::exitSetup() {
  if (!WiFi.mode(WIFI_STA)) {
    m_status = ApStopFailure;
    // Closing the AP may fail while the STA already has a valid lease.
    changePhase(m_phase == Phase::Handoff ? Phase::Handoff : Phase::ExitSetup);
    return;
  }
  m_apActive = false;
  m_manualAp = false;
  m_userHandoff = false;
  if (!m_config.useDeviceIdentity) std::memset(m_apPassword, 0, sizeof(m_apPassword));
  if (connected()) {
    m_status = "已连接 Wi-Fi";
    changePhase(Phase::Idle);
  } else {
    changePhase(Phase::StartRecovery);
  }
}

void WifiMgr::loop() {
  if (!m_initialized) return;
  const uint32_t previousEpoch = m_radioState.linkEpoch;
  portENTER_CRITICAL(&m_radioMux);
  m_radioState = m_radioEvents;
  portEXIT_CRITICAL(&m_radioMux);
  if (m_radioState.linkEpoch != previousEpoch && !intentionalSetup()) {
    LOGI("[WIFI] Station link lost (reason %u)\n", static_cast<unsigned>(m_radioState.lostReason));
  }
  pollScan(millis());
  const uint32_t now = millis();
  // Allow a preempted association to settle and wait for any stop event.
  if (scanInProgress() && m_radioScan == RadioScan::Idle &&
      now - m_scanQueuedAt >= (m_userScanAttempts ? ScanRetryMs : DisconnectGraceMs)) {
    startScan(m_scanPassive);
  }
  const uint32_t elapsed = now - m_phaseAt;
  const bool retryDue = m_retryDelay && now - m_retryAt >= m_retryDelay;
  switch (m_phase) {
    case Phase::Idle:
      if (connected() && canCancelSetup() && m_config.manualSetupIdleTimeoutMs &&
          now - m_apActivityAt >= m_config.manualSetupIdleTimeoutMs) {
        cancelSetup();
      } else if (!scanInProgress() && !connected() && (!m_retryDelay || retryDue) &&
                 (m_store.count || (!m_apActive && m_setupIdentityAvailable))) {
        beginRecovery();
      }
      break;
    case Phase::StartRecovery:
      if ((!m_userRecovery || elapsed >= ReplyGraceMs) && !scanInProgress()) beginRecovery();
      break;
    case Phase::ScanSaved:
      if (now - m_recoveryAt >= m_config.recoveryBudgetMs) {
        stopScan();
        finishRecoveryRound();
        break;
      }
      if (!m_autoScanStarted && m_radioScan == RadioScan::Idle && elapsed >= DisconnectGraceMs) {
        m_autoScanStarted = true;
        startScan(false);
      }
      if (m_autoScanStarted && m_radioScan == RadioScan::Idle) orderSavedAlternatives();
      break;
    case Phase::TrySaved: {
      const Attempt result = pollAttempt();
      if (result == Attempt::Online) {
        finishSavedConnection();
      } else if (result == Attempt::Failed) {
        if (m_tryingPreferred && m_store.count > 1 && now - m_recoveryAt < m_config.recoveryBudgetMs) {
          m_tryingPreferred = false;
          WiFi.disconnect();
          m_attemptStarted = false;
          m_autoScanStarted = false;
          std::memset(m_visible, 0, sizeof(m_visible));
          if (!m_recoveryError) m_status = "正在查找其他已保存的 Wi-Fi";
          changePhase(Phase::ScanSaved);
        } else if (m_tryingPreferred) {
          finishRecoveryRound();
        } else {
          tryNextProfile();
        }
      }
      break;
    }
    case Phase::QueueConnect:
      if (elapsed >= ReplyGraceMs) {
        beginAttempt(m_pendingProfile, Phase::TryUser, m_radioState.associated || connected());
        m_pendingProfile = Profile{};
      }
      break;
    case Phase::TryUser: {
      const Attempt result = pollAttempt();
      if (result != Attempt::Waiting) finishUserAttempt(result);
      break;
    }
    case Phase::EnterSetup:
      if (!scanInProgress() && elapsed >= (m_status == ApStartFailure ? ApRetryMs : ReplyGraceMs)) {
        enterSetup();
      } else if (m_status == ApStartFailure && retryDue && m_store.count && !connected()) {
        beginRecovery();
      }
      break;
    case Phase::ExitSetup:
      if (elapsed >= (m_status == ApStopFailure ? ApRetryMs : ReplyGraceMs)) exitSetup();
      break;
    case Phase::Handoff:
      if (!connected()) {
        m_preferredSsid = m_stationSsid;
        beginRecovery();
      } else if (elapsed >= (m_status == ApStopFailure ? ApRetryMs : m_config.handoffMs)) {
        exitSetup();
      }
      break;
  }
}
