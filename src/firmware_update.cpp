#include "firmware_update.h"
#include "firmware_release_defaults.h"

#include <Preferences.h>
#include <ctime>
#include <esp_flash.h>
#include <esp_http_client.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <nvs.h>
#include "logx.h"

// Arduino's WiFiClientSecure ships a different header with the same name.
// esp_http_client uses the SDK certificate bundle and its native attach function.
extern "C" esp_err_t esp_crt_bundle_attach(void* config);

// Signed releases override these defaults with the tag version and release channel.
#ifndef DLNA_OTA_BASE_URL
#define DLNA_OTA_BASE_URL LANDECK_OFFICIAL_OTA_URL
#endif
#ifndef DLNA_OTA_PUBLIC_KEY_PEM
#define DLNA_OTA_PUBLIC_KEY_PEM LANDECK_OFFICIAL_OTA_PUBLIC_KEY
#endif
#ifndef DLNA_OTA_TLS_CA_PEM
#define DLNA_OTA_TLS_CA_PEM ""
#endif
#ifndef DLNA_OTA_NTP_SERVER
#define DLNA_OTA_NTP_SERVER "pool.ntp.org"
#endif

// The Arduino 2.0.17 core otherwise validates a pending app before setup().
extern "C" bool verifyRollbackLater() { return true; }

namespace {

#if defined(LANDECK_OTA_OFFLINE) && LANDECK_OTA_OFFLINE
constexpr bool kDevelopmentBuild = true;
constexpr char kBaseUrl[] = "";
constexpr char kUpdateKey[] = "";
#else
constexpr bool kDevelopmentBuild = false;
constexpr char kBaseUrl[] = DLNA_OTA_BASE_URL;
constexpr char kUpdateKey[] = DLNA_OTA_PUBLIC_KEY_PEM;
#endif

#ifdef DLNA_FW_VERSION
constexpr bool kLocalBuild = false;
constexpr char kVersion[] = DLNA_FW_VERSION;
#else
constexpr bool kLocalBuild = true;
constexpr char kVersion[] = LANDECK_LOCAL_OTA_BASELINE;
#endif

constexpr char kTlsCa[] = DLNA_OTA_TLS_CA_PEM;
constexpr char kNamespace[] = "fw_ota";
constexpr char kAutoKey[] = "enabled";
constexpr char kCheckedKey[] = "checked";
constexpr char kFailedKey[] = "failed";
constexpr char kTrialKey[] = "trial";
constexpr uint32_t kSlotSize = 0x300000;
constexpr uint32_t kWeekSeconds = 7 * 24 * 60 * 60;
constexpr uint32_t kIdleMs = 30000;
constexpr uint32_t kHealthMs = 30000;
constexpr uint32_t kTrialMs = 60000;
constexpr uint32_t kHealthGapMs = 2000;
constexpr uint32_t kMaintenanceLeadMs = 100;
constexpr uint32_t kRetryMs = 5 * 60 * 1000;
constexpr uint32_t kReadTimeoutMs = 8000;
constexpr uint32_t kDownloadTimeoutMs = 120000;
constexpr time_t kClockFloor = 1735689600;  // 2025-01-01 UTC

struct TrialRecord {
  uint32_t address;
  char version[32];
};

bool due(uint32_t now, uint32_t deadline) {
  return deadline == 0 || static_cast<int32_t>(now - deadline) >= 0;
}

bool parseVersion(const char* version, uint32_t (&parts)[3]) {
  for (unsigned i = 0; i < 3; ++i) {
    if (*version < '0' || *version > '9') return false;
    if (*version == '0' && version[1] >= '0' && version[1] <= '9') return false;
    uint32_t value = 0;
    do {
      const uint32_t digit = *version++ - '0';
      if (value > (UINT32_MAX - digit) / 10) return false;
      value = value * 10 + digit;
    } while (*version >= '0' && *version <= '9');
    parts[i] = value;
    if (i != 2 && *version++ != '.') return false;
  }
  return *version == '\0';
}

bool newerVersion(const char* candidate) {
  uint32_t candidateParts[3], currentParts[3];
  if (!parseVersion(candidate, candidateParts) || !parseVersion(kVersion, currentParts)) return false;
  for (unsigned i = 0; i < 3; ++i) {
    if (candidateParts[i] != currentParts[i]) return candidateParts[i] > currentParts[i];
  }
  return false;
}

String httpsOrigin(const String& url) {
  if (!url.startsWith("https://") || url.length() > 3072) return String();
  for (unsigned i = 0; i < url.length(); ++i) {
    if (static_cast<uint8_t>(url[i]) <= ' ' || url[i] == '\\' || url[i] == '#') return String();
  }
  int end = url.indexOf('/', 8);
  if (end < 0) end = url.length();
  String authority = url.substring(8, end);
  if (!authority.length()) return String();
  bool port = false;
  for (unsigned i = 0; i < authority.length(); ++i) {
    const char c = authority[i];
    if (c == ':' && !port && i && i + 1 < authority.length()) {
      port = true;
      continue;
    }
    if ((c >= '0' && c <= '9') || (!port &&
        ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-'))) continue;
    return String();
  }
  authority.toLowerCase();
  if (authority.endsWith(":443")) authority.remove(authority.length() - 4);
  return "https://" + authority;
}

bool trustedUrl(const String& url) {
  const String origin = httpsOrigin(url);
  if (!origin.length()) return false;
  const String base = httpsOrigin(kBaseUrl);
  if (origin == base) return true;
  if (base != "https://github.com" && base != "https://api.github.com") return false;
  return origin == "https://github.com" || origin == "https://api.github.com" ||
         origin == "https://release-assets.githubusercontent.com" ||
         origin == "https://objects.githubusercontent.com" ||
         origin == "https://github-releases.githubusercontent.com";
}

String assetUrl(const char* asset, const char* version = nullptr) {
  String base(kBaseUrl);
  if (base.endsWith("/")) base.remove(base.length() - 1);
  // Pin the binary to the version whose manifest was verified. A new release
  // might otherwise replace the latest alias while this device waits for idle.
  constexpr char latest[] = "/releases/latest/download";
  if (version && httpsOrigin(base) == "https://github.com" && base.endsWith(latest)) {
    base.remove(base.length() - (sizeof(latest) - 1));
    base += "/releases/download/v";
    base += version;
  }
  if (!base.endsWith("/")) base += '/';
  return base + asset;
}

class Response {
public:
  ~Response() { close(); }

  bool open(String url) {
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
      if (!trustedUrl(url)) return false;

      esp_http_client_config_t config{};
      config.url = url.c_str();
      config.timeout_ms = kReadTimeoutMs;
      config.disable_auto_redirect = true;
      config.event_handler = onHeader;
      config.user_data = this;
      config.user_agent = "DLNA-ESP32-FirmwareUpdate";
      if (kTlsCa[0]) config.cert_pem = kTlsCa;
      else config.crt_bundle_attach = esp_crt_bundle_attach;
      m_http = esp_http_client_init(&config);
      if (!m_http) return false;
      if (esp_http_client_open(m_http, 0) != ESP_OK) return false;
      m_length = esp_http_client_fetch_headers(m_http);
      if (m_length < 0) return false;
      const int code = esp_http_client_get_status_code(m_http);
      if (code == 200) return true;
      if (!(code == 301 || code == 302 || code == 303 || code == 307 || code == 308) ||
          !m_location.length()) return false;

      String target = m_location;
      if (target.startsWith("/") && !target.startsWith("//")) target = httpsOrigin(url) + target;
      close();
      url = target;
    }
    return false;
  }

  int read(void* bytes, size_t count) {
    return esp_http_client_read(m_http, static_cast<char*>(bytes), count);
  }

  int length() const { return m_length; }

  bool complete() const { return esp_http_client_is_complete_data_received(m_http); }

private:
  esp_http_client_handle_t m_http = nullptr;
  String m_location;
  int m_length = -1;

  void close() {
    if (m_http) esp_http_client_cleanup(m_http);
    m_http = nullptr;
    m_location = "";
  }

  static esp_err_t onHeader(esp_http_client_event_t* event) {
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
        !strcasecmp(event->header_key, "location")) {
      auto* self = static_cast<Response*>(event->user_data);
      if (strlen(event->header_value) <= 3072) self->m_location = event->header_value;
    }
    return ESP_OK;
  }
};

bool readSmall(const char* name, uint8_t* bytes, size_t capacity, size_t& size) {
  Response response;
  if (!response.open(assetUrl(name)) || response.length() > static_cast<int>(capacity)) return false;
  size = 0;
  const uint32_t started = millis();
  while (size < capacity && millis() - started < kReadTimeoutMs) {
    int count = response.read(bytes + size, capacity - size);
    if (count <= 0) break;
    size += count;
    if (response.length() > 0 && size == static_cast<size_t>(response.length())) break;
  }
  if (size == capacity) {
    uint8_t extra;
    if (response.read(&extra, 1) != 0) return false;
  }
  return size > 0 && response.complete();
}

bool verifySignature(const uint8_t* bytes, size_t size, const uint8_t* signature, size_t signatureSize) {
  unsigned char digest[32];
  if (!signatureSize || signatureSize > 80 || mbedtls_sha256_ret(bytes, size, digest, 0) != 0) return false;
  mbedtls_pk_context key;
  mbedtls_pk_init(&key);
  const int parse = mbedtls_pk_parse_public_key(&key, reinterpret_cast<const uint8_t*>(kUpdateKey),
                                               sizeof(kUpdateKey));
  const bool valid = parse == 0 && mbedtls_pk_can_do(&key, MBEDTLS_PK_ECDSA) &&
      mbedtls_pk_ec(key)->grp.id == MBEDTLS_ECP_DP_SECP256R1 &&
      mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, digest, sizeof(digest), signature, signatureSize) == 0;
  mbedtls_pk_free(&key);
  return valid;
}

bool readField(const char*& cursor, const char* prefix, char* value, size_t size) {
  const size_t prefixSize = strlen(prefix);
  if (strncmp(cursor, prefix, prefixSize)) return false;
  const char* begin = cursor + prefixSize;
  const char* end = strchr(begin, '\n');
  if (!end || end == begin || static_cast<size_t>(end - begin) >= size) return false;
  const size_t count = end - begin;
  memcpy(value, begin, count);
  value[count] = '\0';
  cursor = end + 1;
  return true;
}

int hexDigit(char digit) {
  if (digit >= '0' && digit <= '9') return digit - '0';
  if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
  return -1;
}

bool parseManifest(const char* cursor, char (&version)[32], uint32_t& size, uint8_t (&digest)[32]) {
  constexpr char header[] = "DLNA-OTA/1\n";
  if (strncmp(cursor, header, sizeof(header) - 1)) return false;
  cursor += sizeof(header) - 1;
  char target[32], layout[32], sizeText[12], hash[65];
  uint32_t parts[3];
  if (!readField(cursor, "version=", version, sizeof(version)) || !parseVersion(version, parts) ||
      !readField(cursor, "target=", target, sizeof(target)) || strcmp(target, "esp32s3-n16r8-mono") ||
      !readField(cursor, "layout=", layout, sizeof(layout)) || strcmp(layout, "dual-ota-3mb-v1") ||
      !readField(cursor, "size=", sizeText, sizeof(sizeText)) ||
      !readField(cursor, "sha256=", hash, sizeof(hash)) || strlen(hash) != 64 || *cursor) return false;
  size = 0;
  for (const char* digit = sizeText; *digit; ++digit) {
    if (*digit < '0' || *digit > '9' || size > kSlotSize / 10) return false;
    size = size * 10 + (*digit - '0');
  }
  if (size < 24 || size > kSlotSize) return false;
  for (unsigned i = 0; i < 32; ++i) {
    int high = hexDigit(hash[2 * i]), low = hexDigit(hash[2 * i + 1]);
    if (high < 0 || low < 0) return false;
    digest[i] = (high << 4) | low;
  }
  return true;
}

bool usableSlot(const esp_partition_t* partition) {
  if (!partition || partition->type != ESP_PARTITION_TYPE_APP || partition->size != kSlotSize) return false;
  return (partition->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 && partition->address == 0x10000) ||
         (partition->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 && partition->address == 0x310000);
}

bool expectedLayout() {
  uint32_t flashSize;
  const esp_partition_t* otaData = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr);
  return esp_flash_get_physical_size(nullptr, &flashSize) == ESP_OK && flashSize == 0x1000000 &&
         otaData && otaData->address == 0xe000 && otaData->size == 0x2000;
}

const esp_partition_t* slotAt(uint32_t address) {
  const auto subtype = address == 0x10000 ? ESP_PARTITION_SUBTYPE_APP_OTA_0 :
                       address == 0x310000 ? ESP_PARTITION_SUBTYPE_APP_OTA_1 :
                       ESP_PARTITION_SUBTYPE_ANY;
  return subtype == ESP_PARTITION_SUBTYPE_ANY ? nullptr :
      esp_partition_find_first(ESP_PARTITION_TYPE_APP, subtype, nullptr);
}

}  // namespace

const char* FirmwareUpdate::stateName(State state) {
  switch (state) {
    case State::Disabled: return "disabled";
    case State::Idle: return "idle";
    case State::Checking: return "checking";
    case State::UpToDate: return "up_to_date";
    case State::WaitingForIdle: return "waiting_for_idle";
    case State::Downloading: return "downloading";
    case State::Rebooting: return "rebooting";
    case State::VerifyingBoot: return "verifying_boot";
    case State::RolledBack: return "rolled_back";
    case State::Blocked: return "blocked";
    case State::Error: return "error";
  }
  return "error";
}

void FirmwareUpdate::publish(State state, const char* detail, uint8_t progress, const char* version) {
  portENTER_CRITICAL(&m_statusLock);
  m_status.state = state;
  m_status.progress = progress;
  snprintf(m_status.detail, sizeof(m_status.detail), "%s", detail);
  if (version) snprintf(m_status.availableVersion, sizeof(m_status.availableVersion), "%s", version);
  portEXIT_CRITICAL(&m_statusLock);
  if (state == State::Error) LOGE("[OTA] %s\n", detail);
}

FirmwareUpdate::Status FirmwareUpdate::status() const {
  portENTER_CRITICAL(&m_statusLock);
  Status snapshot = m_status;
  portEXIT_CRITICAL(&m_statusLock);
  snapshot.enabled = enabled();
  snapshot.configured = m_configured;
  snapshot.available = m_worker != nullptr;
  return snapshot;
}

bool FirmwareUpdate::enabled() const { return m_enabled.load(); }
bool FirmwareUpdate::busy() const { return m_busy.load(); }

bool FirmwareUpdate::setEnabled(bool enabled) {
  if (!m_configured || !m_worker || !m_storageOk) return false;
  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) return false;
  if (!prefs.putBool(kAutoKey, enabled)) return false;
  m_enabled.store(enabled);
  return true;
}

bool FirmwareUpdate::resetPreferences() {
  // Only remove the user preference so that boot-trial and failure guards survive.
  nvs_handle_t prefs;
  if (nvs_open(kNamespace, NVS_READWRITE, &prefs) != ESP_OK) return false;
  const esp_err_t result = nvs_erase_key(prefs, kAutoKey);
  const bool cleared = result == ESP_ERR_NVS_NOT_FOUND || (result == ESP_OK && nvs_commit(prefs) == ESP_OK);
  nvs_close(prefs);
  if (cleared) m_enabled.store(m_configured && m_worker && m_storageOk);
  return cleared;
}

bool FirmwareUpdate::request() {
  if (!m_worker || !m_configured || m_trialPending.load() || busy()) return false;
  m_requested.store(true);
  return true;
}

void FirmwareUpdate::begin(PrepareInstall prepareInstall) {
  m_prepareInstall = prepareInstall;
  snprintf(m_status.currentVersion, sizeof(m_status.currentVersion), "%s", kVersion);
  m_status.localBuild = kLocalBuild;
  uint32_t parts[3];
  m_configured = kBaseUrl[0] && kUpdateKey[0] && strlen(kVersion) < sizeof(m_status.currentVersion)
                 && httpsOrigin(kBaseUrl).length() && parseVersion(kVersion, parts);
  if (kDevelopmentBuild) {
    m_status.channel = Channel::Development;
  } else if (m_configured) {
    m_status.channel = !strcmp(kBaseUrl, LANDECK_OFFICIAL_OTA_URL) &&
                       !strcmp(kUpdateKey, LANDECK_OFFICIAL_OTA_PUBLIC_KEY)
                         ? Channel::Official : Channel::Custom;
  }

  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t firstState;
  const bool hasState = running && esp_ota_get_state_partition(running, &firstState) == ESP_OK;
  const bool trial = hasState && firstState == ESP_OTA_IMG_PENDING_VERIFY;
  m_trialPending.store(trial);
  bool rolledBack = false;
  char failedVersion[32]{};

  Preferences prefs;
  m_storageOk = prefs.begin(kNamespace, false);
  if (m_storageOk) {
    m_enabled.store(m_configured && prefs.getBool(kAutoKey, true));
    m_lastCheck.store(prefs.getUInt(kCheckedKey, 0));
    TrialRecord record{};
    if (!trial && prefs.isKey(kTrialKey) && prefs.getBytesLength(kTrialKey) == sizeof(record) &&
        prefs.getBytes(kTrialKey, &record, sizeof(record)) == sizeof(record)) {
      record.version[sizeof(record.version) - 1] = '\0';
      if (!running || running->address != record.address) {
        const esp_partition_t* candidate = slotAt(record.address);
        esp_ota_img_states_t candidateState;
        if (candidate && esp_ota_get_state_partition(candidate, &candidateState) == ESP_OK &&
            (candidateState == ESP_OTA_IMG_ABORTED || candidateState == ESP_OTA_IMG_INVALID)) {
          rolledBack = prefs.putString(kFailedKey, record.version) > 0;
          snprintf(failedVersion, sizeof(failedVersion), "%s", record.version);
        }
      }
      if (!failedVersion[0] || rolledBack) prefs.remove(kTrialKey);
    }
    prefs.end();
  }

  if (m_configured && m_storageOk && expectedLayout() && usableSlot(running) &&
      (!failedVersion[0] || rolledBack) &&
      (!hasState || firstState != ESP_OTA_IMG_NEW)) {
    if (xTaskCreate(workerEntry, "fw_update", 10240, this, 1, &m_worker) != pdPASS) {
      m_worker = nullptr;
      m_enabled.store(false);
    }
  } else {
    m_enabled.store(false);
  }

  if (trial) {
    publish(State::VerifyingBoot, "Checking this firmware after its first boot");
    esp_timer_create_args_t timer{};
    timer.callback = trialExpired;
    timer.arg = this;
    timer.name = "fw_trial";
    if (esp_timer_create(&timer, &m_trialTimer) != ESP_OK ||
        esp_timer_start_once(m_trialTimer, static_cast<uint64_t>(kTrialMs) * 1000) != ESP_OK) {
      LOGE("[OTA] Could not start the trial timer\n");
      finishTrial(false);
    }
  } else if (rolledBack) {
    publish(State::RolledBack, "Bootloader restored the last working firmware", 0, failedVersion);
  } else if (failedVersion[0]) {
    m_enabled.store(false);
    publish(State::Error, "Could not persist the failed firmware version", 0, failedVersion);
  } else if (m_worker) {
    publish(State::Idle, "Ready to check for firmware");
  } else if (m_configured) {
    publish(State::Error, "Updater needs usable OTA slots, storage and a working bootloader");
  } else if (kDevelopmentBuild) {
    publish(State::Disabled, "Online updates are disabled in this development build");
  } else {
    publish(State::Disabled, "Release URL or signing key is not configured");
  }
}

void FirmwareUpdate::finishTrial(bool accepted) {
  bool pending = true;
  if (!m_trialPending.compare_exchange_strong(pending, false)) return;
  if (accepted) {
    const esp_err_t result = esp_ota_mark_app_valid_cancel_rollback();
    if (result == ESP_OK) {
      if (m_trialTimer) esp_timer_stop(m_trialTimer);
      Preferences prefs;
      if (prefs.begin(kNamespace, false)) prefs.remove(kTrialKey);
      publish(m_worker ? State::Idle : State::Disabled, "Firmware boot check passed");
      LOGI("[OTA] Firmware %s marked healthy\n", kVersion);
      return;
    }
    LOGE("[OTA] Firmware validation failed: %s\n", esp_err_to_name(result));
  }

  m_busy.store(true);
  m_enabled.store(false);
  if (!esp_ota_check_rollback_is_possible()) {
    publish(State::Error, "Boot check failed and no working rollback slot is available");
    m_busy.store(false);
    return;
  }
  Preferences prefs;
  if (prefs.begin(kNamespace, false)) prefs.putString(kFailedKey, kVersion);
  publish(State::Rebooting, "Boot check failed, restoring the previous firmware");
  LOGE("[OTA] Rolling back firmware %s\n", kVersion);
  const esp_err_t result = esp_ota_mark_app_invalid_rollback_and_reboot();
  LOGD("[OTA] Rollback API failed: %s\n", esp_err_to_name(result));
  publish(State::Error, "Could not mark the firmware invalid");
  m_busy.store(false);
}

void FirmwareUpdate::trialExpired(void* instance) {
  static_cast<FirmwareUpdate*>(instance)->finishTrial(false);
}

bool FirmwareUpdate::installAllowed() const {
  return m_connected.load() && m_idleReady.load() && !m_trialPending.load() &&
         (enabled() || m_candidateManual.load());
}

void FirmwareUpdate::queue(Job job) {
  m_job.store(job);
  xTaskNotifyGive(m_worker);
}

void FirmwareUpdate::tick(bool connected, bool stopped, bool localHealthy) {
  const uint32_t now = millis();
  if (m_trialPending.load()) {
    if (!localHealthy) {
      m_trackingHealth = false;
    } else if (!m_trackingHealth || now - m_lastHealthTick > kHealthGapMs) {
      m_trackingHealth = true;
      m_healthySince = now;
    } else if (now - m_healthySince >= kHealthMs) {
      finishTrial(true);
    }
    m_lastHealthTick = now;
    return;
  }

  m_connected.store(connected);
  if (!stopped || !localHealthy) {
    m_trackingIdle = false;
  } else if (!m_trackingIdle) {
    m_trackingIdle = true;
    m_idleSince = now;
  }
  const bool idle = m_trackingIdle && now - m_idleSince >= kIdleMs;
  m_idleReady.store(idle);
  if (m_preparingInstall) {
    if (!installAllowed()) {
      m_preparingInstall = false;
      m_busy.store(false);
    } else if (now - m_installStarted >= kMaintenanceLeadMs) {
      m_preparingInstall = false;
      if (m_prepareInstall && !m_prepareInstall()) {
        m_installRetryAt.store(millis() + kRetryMs);
        publish(State::Error, "Could not save the active device role before updating");
        m_busy.store(false);
      } else {
        queue(Job::Install);
      }
    }
    return;
  }
  if (!m_worker || !localHealthy || m_job.load() != Job::None) return;
  if (!connected || busy()) return;
  const bool wanted = m_requested.load();
  if (!wanted && !enabled() && !m_candidateManual.load()) return;
  const auto epoch = time(nullptr);
  if (epoch < kClockFloor) {
    if (!m_clockStarted) {
      configTime(0, 0, DLNA_OTA_NTP_SERVER, "time.cloudflare.com");
      m_clockStarted = true;
      m_clockStartedAt = now;
      publish(State::Checking, "Waiting for network time before checking for firmware");
    } else if (now - m_clockStartedAt >= kReadTimeoutMs && status().state == State::Checking) {
      publish(State::Error, "Network time is unavailable. The check will retry when time is known");
    }
    return;
  }
  const uint32_t last = m_lastCheck.load();
  const bool weekly = idle && (last == 0 || (epoch >= last && epoch - last >= kWeekSeconds));
  if (wanted || (enabled() && due(now, m_checkRetryAt.load()) && (m_bootCheckDue.load() || weekly))) {
    queue(Job::Check);
  } else if (m_candidateReady.load() && installAllowed() && due(now, m_installRetryAt.load())) {
    // Give the application loop time to lock transport commands before flash is touched.
    m_preparingInstall = true;
    m_installStarted = now;
    m_busy.store(true);
  }
}

void FirmwareUpdate::workerEntry(void* instance) {
  static_cast<FirmwareUpdate*>(instance)->worker();
}

void FirmwareUpdate::worker() {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    switch (m_job.load()) {
      case Job::Check: checkRelease(); break;
      case Job::Install: installRelease(); break;
      case Job::None: break;
    }
    m_job.store(Job::None);
  }
}

void FirmwareUpdate::checkRelease() {
  const bool manual = m_requested.exchange(false);
  m_checkRetryAt.store(millis() + kRetryMs);
  publish(State::Checking, "Checking the signed release manifest");

  uint8_t bytes[512], signature[81];
  size_t size = 0, sigSize = 0;
  if (!readSmall("manifest.txt", bytes, sizeof(bytes) - 1, size) ||
      !readSmall("manifest.sig", signature, sizeof(signature), sigSize)) {
    publish(State::Error, "Could not download the release manifest and signature");
    return;
  }
  bytes[size] = 0;
  Manifest candidate;
  if (memchr(bytes, 0, size) || !verifySignature(bytes, size, signature, sigSize) ||
      !parseManifest(reinterpret_cast<const char*>(bytes), candidate.version, candidate.size, candidate.sha256)) {
    publish(State::Error, "Release signature or manifest does not match this device");
    return;
  }

  const uint32_t epoch = time(nullptr);
  m_lastCheck.store(epoch);
  m_bootCheckDue.store(false);
  m_candidateReady.store(false);
  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) {
    publish(State::Error, "Could not read update history");
    return;
  }
  prefs.putUInt(kCheckedKey, epoch);
  const String failed = prefs.getString(kFailedKey);
  if (!newerVersion(candidate.version)) {
    publish(State::UpToDate, "No newer stable firmware is available", 0, candidate.version);
  } else if (failed == candidate.version) {
    publish(State::Blocked, "This release previously failed the boot check", 0, candidate.version);
  } else {
    m_candidate = candidate;
    m_candidateReady.store(true);
    m_candidateManual.store(manual);
    m_installRetryAt.store(0);
    publish(State::WaitingForIdle, "Release verified. Waiting until playback is stopped", 0, candidate.version);
  }
}

void FirmwareUpdate::installRelease() {
  const Manifest candidate = m_candidate;
  auto fail = [&](const char* message, bool retry = true) {
    if (!retry) m_candidateReady.store(false);
    m_installRetryAt.store(millis() + kRetryMs);
    publish(State::Error, message, 0, candidate.version);
    m_busy.store(false);
  };
  if (!installAllowed() || !m_candidateReady.load()) {
    fail("Playback resumed or the update was paused");
    return;
  }
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* target = esp_ota_get_next_update_partition(running);
  esp_ota_img_states_t runningState;
  if (!usableSlot(running) || !usableSlot(target) || target->address == running->address ||
      esp_ota_get_state_partition(running, &runningState) != ESP_OK ||
      (runningState != ESP_OTA_IMG_VALID && runningState != ESP_OTA_IMG_UNDEFINED) ||
      candidate.size > target->size) {
    fail("No safe inactive OTA slot is available", false);
    return;
  }

  publish(State::Downloading, "Downloading firmware to the inactive slot", 0, candidate.version);
  Response response;
  if (!response.open(assetUrl("firmware.bin", candidate.version)) ||
      (response.length() > 0 && static_cast<uint32_t>(response.length()) != candidate.size)) {
    fail("Firmware download could not start");
    return;
  }
  if (!installAllowed()) {
    fail("Playback resumed or the update was paused");
    return;
  }
  esp_ota_handle_t transfer;
  if (esp_ota_begin(target, candidate.size, &transfer) != ESP_OK) {
    fail("Could not open the inactive OTA slot");
    return;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  bool okay = mbedtls_sha256_starts_ret(&sha, 0) == 0;
  uint8_t chunk[2048], computed[32];
  uint32_t total = 0;
  uint8_t progress = 0;
  const uint32_t started = millis();
  while (okay && total < candidate.size && installAllowed() && millis() - started < kDownloadTimeoutMs) {
    const int count = response.read(chunk, min(sizeof(chunk), static_cast<size_t>(candidate.size - total)));
    if (count <= 0) {
      okay = false;
      break;
    }
    okay = esp_ota_write(transfer, chunk, count) == ESP_OK &&
           mbedtls_sha256_update_ret(&sha, chunk, count) == 0;
    total += count;
    const uint8_t next = total * 100 / candidate.size;
    if (next >= progress + 2) {
      progress = next;
      publish(State::Downloading, "Downloading firmware to the inactive slot", progress, candidate.version);
    }
  }
  // Reading once more consumes a chunked terminator and detects any cached surplus byte.
  if (okay && total == candidate.size) {
    const int extra = response.read(chunk, 1);
    okay = extra == 0 && response.complete();
  }
  const bool complete = okay && total == candidate.size && response.complete();
  const bool hashMatches = complete && mbedtls_sha256_finish_ret(&sha, computed) == 0 &&
                           memcmp(computed, candidate.sha256, sizeof(computed)) == 0;
  mbedtls_sha256_free(&sha);
  if (!complete || !hashMatches || !installAllowed()) {
    esp_ota_abort(transfer);
    if (complete && !hashMatches) fail("Firmware did not match the signed hash", false);
    else fail("Firmware download was interrupted");
    return;
  }
  if (esp_ota_end(transfer) != ESP_OK) {
    fail("Firmware image failed ESP32 boot validation", false);
    return;
  }

  TrialRecord record{};
  record.address = target->address;
  snprintf(record.version, sizeof(record.version), "%s", candidate.version);
  Preferences prefs;
  if (!prefs.begin(kNamespace, false) || prefs.putBytes(kTrialKey, &record, sizeof(record)) != sizeof(record)) {
    fail("Could not save the boot trial record", false);
    return;
  }
  if (!installAllowed() || esp_ota_set_boot_partition(target) != ESP_OK) {
    prefs.remove(kTrialKey);
    fail("The boot partition could not be switched");
    return;
  }
  prefs.end();

  publish(State::Rebooting, "Firmware verified. Restarting to check the new build", 100, candidate.version);
  LOGI("[OTA] Restarting to test firmware %s on %s\n", candidate.version, target->label);
  vTaskDelay(pdMS_TO_TICKS(500));
  ESP.restart();
}
