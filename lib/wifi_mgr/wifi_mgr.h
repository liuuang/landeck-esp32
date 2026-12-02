#pragma once

#include <Arduino.h>

// Drives the Wi-Fi radio and saved profiles. The caller owns the HTTP server
// and calls every public operation from the same task as loop().
class WifiMgr {
public:
  static constexpr size_t MaxProfiles = 32;

  struct Config {
    const char* apSsid = "Marshall-Base-Setup";
    uint32_t connectTimeoutMs = 12000;
    uint32_t recoveryBudgetMs = 30000;
    uint32_t handoffMs = 20000;
    uint32_t manualSetupIdleTimeoutMs = 600000;
    // Treat apSsid as a brand prefix and retain the device's setup password.
    bool useDeviceIdentity = false;
  };

  enum class RequestResult { Accepted, Busy, Invalid, Full, NotFound, StorageError };
  enum class UserConnection { None, Pending, Connected, Failed, SaveFailed };
  enum class ScanState { Idle, Pending, Complete, Failed };

  struct ScanResult {
    String ssid;
    int32_t rssi = 0;
    bool secure = false;
  };

  // Initializes the radio, loads profiles and schedules connection or setup.
  bool begin(const Config& config);
  void loop();

  bool healthy() const { return m_initialized && m_storageHealthy; }
  bool connected() const;
  bool connecting() const;
  bool stationReady() const;
  bool intentionalSetup() const;
  bool recovering() const;
  uint32_t linkEpoch() const { return m_radioState.linkEpoch; }
  uint8_t lastDisconnectReason() const { return m_radioState.lostReason; }
  UserConnection userConnection() const { return m_userConnection; }
  const String& userConnectionIp() const { return m_userConnectionIp; }
  bool handingOff() const { return m_phase == Phase::Handoff; }
  bool provisioning() const { return m_apActive; }
  bool setupIdentityAvailable() const { return m_setupIdentityAvailable; }
  String ip() const;
  String apIp() const;
  String apSsid() const { return m_apSsid; }
  String apPassword() const { return m_apActive ? String(m_apPassword) : String(); }
  String statusText() const { return m_status; }

  bool requestSetup();
  bool canCancelSetup() const;
  bool cancelSetup();

  RequestResult requestConnect(const String& ssid, const String& password);
  RequestResult requestConnectSaved(const String& ssid);
  RequestResult forgetProfile(const String& ssid);
  RequestResult forgetAll();
  static bool eraseSavedProfiles();  // Before radio startup during factory reset.

  size_t profileCount() const { return m_store.count; }
  String profileSsid(size_t index) const;
  String savedSsid() const { return profileSsid(0); }

  bool requestScan();
  ScanState scanState() const { return m_userScan; }
  bool scanInProgress() const { return m_userScan == ScanState::Pending; }
  size_t scanCount() const { return m_scanCount; }
  bool scanResult(size_t index, ScanResult& result) const;

private:
  struct Profile {
    char ssid[33] = {};
    char password[65] = {};
  };

  // Single versioned NVS blob prevents separate key writes from exposing
  // mismatched profile credentials after a power loss.
  struct ProfileStore {
    uint8_t version = 1;
    uint8_t count = 0;
    Profile profiles[MaxProfiles];
  };

  enum class Phase {
    Idle, StartRecovery, ScanSaved, TrySaved, QueueConnect, TryUser,
    EnterSetup, ExitSetup, Handoff
  };
  enum class Attempt { Waiting, Online, Failed };
  enum class RadioScan { Idle, Running, Stopping };

  // The Arduino event task only publishes this snapshot. All radio commands,
  // profile writes and phase changes run from the caller's task.
  struct RadioState {
    uint32_t linkEpoch = 0;
    uint32_t disconnectCount = 0;
    uint32_t ipCount = 0;
    uint32_t scanDoneCount = 0;
    uint32_t scanStatus = 0;
    uint8_t scanRecords = 0;
    uint8_t reason = 0;
    uint8_t lostReason = 0;
    bool associated = false;
    bool hasIp = false;
  };

  static constexpr size_t MaxScanResults = 64;
  static constexpr size_t DevicePasswordLength = 12;

  Config m_config;
  ProfileStore m_store;
  ScanResult m_scanResults[MaxScanResults];
  Profile m_pendingProfile;
  Profile m_attemptProfile;
  String m_apSsid;
  String m_preferredSsid;
  String m_stationSsid;
  String m_userConnectionIp;
  UserConnection m_userConnection = UserConnection::None;
  ScanState m_userScan = ScanState::Idle;
  RadioScan m_radioScan = RadioScan::Idle;
  char m_apPassword[DevicePasswordLength + 1] = {};
  const char* m_status = "尚未初始化";
  const char* m_recoveryError = nullptr;
  const char* m_attemptFailure = nullptr;
  Phase m_phase = Phase::Idle;
  uint32_t m_phaseAt = 0;
  uint32_t m_attemptAt = 0;
  uint32_t m_recoveryAt = 0;
  uint32_t m_retryAt = 0;
  uint32_t m_retryDelay = 0;
  uint32_t m_attemptDisconnectCount = 0;
  uint32_t m_attemptIpCount = 0;
  uint32_t m_apActivityAt = 0;
  uint32_t m_scanAt = 0;
  uint32_t m_scanQueuedAt = 0;
  uint32_t m_scanDoneAtStart = 0;
  size_t m_scanCount = 0;
  size_t m_orderCount = 0;
  size_t m_profilesTried = 0;
  size_t m_recoveryCursor = 0;
  int m_recoveryPreferred = -1;
  uint8_t m_backoffStep = 0;
  uint8_t m_userScanAttempts = 0;
  uint8_t m_profileOrder[MaxProfiles] = {};
  bool m_visible[MaxProfiles] = {};
  bool m_initialized = false;
  bool m_storageHealthy = true;
  bool m_setupIdentityAvailable = true;
  bool m_apActive = false;
  bool m_manualAp = false;
  bool m_userHandoff = false;
  bool m_userRecovery = false;
  bool m_attemptStarted = false;
  bool m_attemptWaitForDisconnect = false;
  bool m_tryingPreferred = false;
  bool m_autoScanStarted = false;
  bool m_scanPassive = false;
  portMUX_TYPE m_radioMux = portMUX_INITIALIZER_UNLOCKED;
  RadioState m_radioEvents;
  RadioState m_radioState;

  bool loadProfiles();
  bool loadSetupIdentity();
  bool writeProfiles(const ProfileStore& store);
  bool remember(const Profile& profile);
  int findProfile(const char* ssid) const;
  static bool validCredentials(const String& ssid, const String& password);
  void changePhase(Phase phase);
  bool backgroundRecovery() const;
  bool canStartUserOperation() const;
  void interruptBackgroundRecovery();
  void resetRetry();
  void startScan(bool passive);
  void stopScan();
  void pollScan(uint32_t now);
  void collectScan(int16_t count);
  void finishScanAttempt(bool succeeded, size_t found);
  void beginRecovery();
  void orderSavedAlternatives();
  void finishRecoveryRound();
  void finishSavedConnection();
  void tryNextProfile();
  void beginAttempt(const Profile& profile, Phase phase, bool disconnectFirst);
  Attempt pollAttempt();
  void finishUserAttempt(Attempt result);
  void enterSetup();
  void exitSetup();
};
