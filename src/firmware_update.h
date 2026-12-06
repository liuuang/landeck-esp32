#pragma once

#include <Arduino.h>
#include <atomic>
#include <esp_ota_ops.h>
#include <esp_timer.h>

class FirmwareUpdate {
public:
  enum class State : uint8_t {
    Disabled, Idle, Checking, UpToDate, WaitingForIdle, Downloading,
    Rebooting, VerifyingBoot, RolledBack, Blocked, Error
  };

  enum class Channel : uint8_t { Unconfigured, Official, Custom, Development };
  enum class UploadResult : uint8_t { Accepted, Busy, Invalid, Rejected, StorageError };

  static constexpr size_t UploadHeaderBytes = 4;
  static constexpr size_t MaxUploadManifestBytes = 511;
  static constexpr size_t MaxUploadSignatureBytes = 81;
  static constexpr size_t MaxUploadFirmwareBytes = 0x300000;
  static constexpr size_t MaxUploadBytes = UploadHeaderBytes + MaxUploadManifestBytes +
                                           MaxUploadSignatureBytes + MaxUploadFirmwareBytes;

  struct Status {
    State state = State::Disabled;
    Channel channel = Channel::Unconfigured;
    char currentVersion[32]{};
    char availableVersion[32]{};
    char detail[96]{};
    uint8_t progress = 0;
    bool enabled = false;
    bool configured = false;
    bool available = false;
    bool localBuild = false;
    bool canInstallNow = false;
  };

  using PrepareInstall = bool (*)();
  // The app loop runs this callback before the worker installs a release.
  void begin(PrepareInstall prepareInstall = nullptr);
  // The application must keep calling tick in its normal AND provisioning loops.
  void tick(bool connected, bool stopped, bool localHealthy);
  bool enabled() const;
  bool setEnabled(bool enabled);
  bool resetPreferences();
  bool request();
  bool requestInstallNow(const char* version);
  bool immediateInstallInProgress() const { return m_installNow.load(); }
  bool localUploadAvailable() const;
  bool localUploadBusy() const;
  // Takes ownership of the heap_caps_malloc buffer only on Accepted.
  UploadResult stageLocalUpload(uint8_t* bytes, size_t length);
  bool busy() const;
  Status status() const;
  static const char* stateName(State);

private:
  struct Manifest {
    char version[32]{};
    uint32_t size = 0;
    uint8_t sha256[32]{};
  };

  enum class Job : uint8_t { None, Check, StageUpload, PrepareInstall, Install };

  mutable portMUX_TYPE m_statusLock = portMUX_INITIALIZER_UNLOCKED;
  Status m_status;
  TaskHandle_t m_worker = nullptr;
  PrepareInstall m_prepareInstall = nullptr;
  esp_timer_handle_t m_trialTimer = nullptr;
  std::atomic<Job> m_job{Job::None};
  std::atomic<bool> m_enabled{false}, m_busy{false}, m_requested{false};
  std::atomic<bool> m_connected{false}, m_idleReady{false};
  std::atomic<bool> m_stopped{false}, m_localHealthy{false}, m_installNow{false};
  std::atomic<bool> m_trialPending{false}, m_bootCheckDue{true};
  std::atomic<bool> m_candidateReady{false}, m_candidateManual{false};
  std::atomic<uint8_t*> m_localUpload{nullptr};
  size_t m_localImageOffset = 0;
  std::atomic<uint32_t> m_lastCheck{0}, m_checkRetryAt{0}, m_installRetryAt{0};
  Manifest m_candidate;
  bool m_configured = false;
  bool m_storageOk = false;
  bool m_trackingIdle = false, m_trackingHealth = false, m_clockStarted = false;
  uint32_t m_idleSince = 0, m_healthySince = 0, m_lastHealthTick = 0, m_installStarted = 0;
  uint32_t m_clockStartedAt = 0;

  void publish(State state, const char* detail, uint8_t progress = 0, const char* version = nullptr);
  bool claim(Job job);
  void discardLocalUpload();
  bool installAllowed() const;
  void checkRelease();
  void installRelease();
  void finishTrial(bool accepted);
  void worker();
  static void workerEntry(void* instance);
  static void trialExpired(void* instance);
};
