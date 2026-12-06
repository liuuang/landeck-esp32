#include "settings.h"
#include <Preferences.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

using TaskHandle_t = void*;
using portMUX_TYPE = int;
using esp_err_t = int;
using nvs_handle_t = unsigned;
using std::min;
#define portMUX_INITIALIZER_UNLOCKED 0
void portENTER_CRITICAL(portMUX_TYPE*) {}
void portEXIT_CRITICAL(portMUX_TYPE*) {}

// Seed a verified candidate without starting the ESP network/flash worker.
#define private public
#include "firmware_update.h"
#undef private

namespace {
constexpr auto ExpectedRole = static_cast<DeviceRole>(LANDECK_DEFAULT_ROLE);
constexpr char kVersion[] = "1.0.0", kNamespace[] = "fw_ota", kFailedKey[] = "failed";
constexpr char kTrialKey[] = "trial";
constexpr esp_err_t ESP_OK = 0, ESP_ERR_NVS_NOT_FOUND = -1, ESP_FAIL = -2;
constexpr int NVS_READONLY = 0;
uint32_t nowMs = 0;
uint32_t notifications = 0;
uint32_t prepareCalls = 0;
uint32_t releasedUploads = 0;
uint32_t flashesStarted = 0, bytesWritten = 0, bootSwitches = 0, reboots = 0;
const uint8_t* stagedImage = nullptr;
const uint8_t* incomingManifest = nullptr;
time_t wallClock = std::time(nullptr);
bool storageReadable = true;
const char* recordedFailure = nullptr;
Settings settings;

uint32_t millis() { return nowMs; }
time_t testTime(time_t*) { return wallClock; }
bool psramFound() { return true; }
void heap_caps_free(void* bytes) {
  ++releasedUploads;
  std::free(bytes);
}
esp_err_t nvs_open(const char* name, int mode, nvs_handle_t* history) {
  assert(std::strcmp(name, kNamespace) == 0 && mode == NVS_READONLY);
  *history = 1;
  return storageReadable ? ESP_OK : ESP_FAIL;
}
esp_err_t nvs_get_str(nvs_handle_t history, const char* key, char* result, size_t* length) {
  assert(history == 1 && std::strcmp(key, kFailedKey) == 0);
  if (!recordedFailure) return ESP_ERR_NVS_NOT_FOUND;
  const size_t bytes = std::strlen(recordedFailure) + 1;
  if (bytes > *length) return ESP_FAIL;
  std::memcpy(result, recordedFailure, bytes);
  *length = bytes;
  return ESP_OK;
}
void nvs_close(nvs_handle_t history) { assert(history == 1); }
bool verifySignature(const uint8_t* manifest, size_t length, const uint8_t* signature, size_t size) {
  assert(incomingManifest && manifest != incomingManifest && std::memcmp(manifest, incomingManifest, length) == 0);
  return size == 1 && signature[0] == 0x5a;
}

struct esp_partition_t {
  uint32_t address;
  size_t size;
  const char* label;
};
constexpr esp_partition_t currentSlot{0x10000, FirmwareUpdate::MaxUploadFirmwareBytes, "ota_0"};
constexpr esp_partition_t standbySlot{0x310000, FirmwareUpdate::MaxUploadFirmwareBytes, "ota_1"};
enum esp_ota_img_states_t { ESP_OTA_IMG_VALID, ESP_OTA_IMG_UNDEFINED };
using esp_ota_handle_t = unsigned;
struct TrialRecord { uint32_t address; char version[32]; };

bool usableSlot(const esp_partition_t* partition) { return partition == &currentSlot || partition == &standbySlot; }
const esp_partition_t* esp_ota_get_running_partition() { return &currentSlot; }
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t* running) {
  assert(running == &currentSlot);
  return &standbySlot;
}
esp_err_t esp_ota_get_state_partition(const esp_partition_t*, esp_ota_img_states_t* state) {
  *state = ESP_OTA_IMG_VALID;
  return ESP_OK;
}
esp_err_t esp_ota_begin(const esp_partition_t* target, size_t size, esp_ota_handle_t* transfer) {
  assert(target == &standbySlot && size == 24);
  ++flashesStarted;
  *transfer = 1;
  return ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t transfer, const uint8_t* bytes, size_t size) {
  assert(transfer == 1 && bytes != stagedImage && std::memcmp(bytes, stagedImage, size) == 0);
  bytesWritten += size;
  return ESP_OK;
}
esp_err_t esp_ota_abort(esp_ota_handle_t) { assert(false); return ESP_FAIL; }
esp_err_t esp_ota_end(esp_ota_handle_t transfer) { assert(transfer == 1); return ESP_OK; }
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* target) {
  assert(target == &standbySlot && bytesWritten == 24);
  Preferences prefs;
  assert(prefs.begin(kNamespace, true));
  TrialRecord record{};
  assert(prefs.getBytes(kTrialKey, &record, sizeof(record)) == sizeof(record));
  assert(record.address == standbySlot.address && std::strcmp(record.version, "1.0.1") == 0);
  ++bootSwitches;
  return ESP_OK;
}

// Test doubles give the valid image the signed digest without a host ESP SDK.
struct mbedtls_sha256_context { bool matches = true; };
void mbedtls_sha256_init(mbedtls_sha256_context*) {}
int mbedtls_sha256_starts_ret(mbedtls_sha256_context*, int) { return 0; }
int mbedtls_sha256_update_ret(mbedtls_sha256_context* hash, const uint8_t* bytes, size_t size) {
  assert(stagedImage && bytes != stagedImage && reinterpret_cast<uintptr_t>(bytes) % 4 == 0);
  hash->matches &= std::all_of(bytes, bytes + size, [](uint8_t byte) { return byte == 0xe9; });
  return 0;
}
int mbedtls_sha256_finish_ret(mbedtls_sha256_context* hash, uint8_t* digest) {
  std::memset(digest, hash->matches ? 0x11 : 0, 32);
  return 0;
}
void mbedtls_sha256_free(mbedtls_sha256_context*) {}

struct Response {
  bool open(const char*, const char*) { assert(false); return false; }
  int length() const { return 0; }
  int read(void*, size_t) { assert(false); return -1; }
  bool complete() const { return false; }
};
struct TestEsp { void restart() { ++reboots; } } ESP;
uint32_t pdMS_TO_TICKS(uint32_t delay) { return delay; }
void vTaskDelay(uint32_t delay) { assert(delay >= 500); }
void xTaskNotifyGive(TaskHandle_t) {
  Preferences prefs;
  assert(prefs.begin("app", true));
  assert(prefs.getUChar("role", 255) == static_cast<uint8_t>(ExpectedRole));
  ++notifications;
}
void configTime(int, int, const char*, const char*) { assert(false); }

bool prepareRole() {
  ++prepareCalls;
  return settings.saveRole(settings.role());
}
}

void FirmwareUpdate::finishTrial(bool) { assert(false); }

#define DLNA_OTA_NTP_SERVER "localhost"
#define time testTime
#include "logx.h"
#include "install_gate_methods.inc"
#undef time

void checkLocalUpload() {
  using Result = FirmwareUpdate::UploadResult;
  using State = FirmwareUpdate::State;
  using Job = FirmwareUpdate::Job;
  FirmwareUpdate update;
  update.m_worker = &update;
  update.m_configured = true;
  update.m_storageOk = true;
  update.m_prepareInstall = prepareRole;
  prepareCalls = 0;
  notifications = 0;
  wallClock = 0;
  auto submit = [&](const char* version, uint8_t signature = 0x5a, size_t imageSize = 24) {
    const std::string manifest = std::string("DLNA-OTA/1\nversion=") + version +
        "\ntarget=esp32s3-n16r8-mono\nlayout=dual-ota-3mb-v1\nsize=24\nsha256=" + std::string(64, '1') + '\n';
    const size_t offset = FirmwareUpdate::UploadHeaderBytes + manifest.size() + 1;
    auto* bytes = static_cast<uint8_t*>(std::malloc(offset + imageSize));
    assert(bytes);
    bytes[0] = static_cast<uint8_t>(manifest.size() >> 8);
    bytes[1] = static_cast<uint8_t>(manifest.size());
    bytes[2] = 0;
    bytes[3] = 1;
    std::memcpy(bytes + FirmwareUpdate::UploadHeaderBytes, manifest.data(), manifest.size());
    bytes[offset - 1] = signature;
    std::memset(bytes + offset, 0xe9, imageSize);
    incomingManifest = bytes + FirmwareUpdate::UploadHeaderBytes;
    const auto result = update.stageLocalUpload(bytes, offset + imageSize);
    incomingManifest = nullptr;
    if (result != Result::Accepted) std::free(bytes);
    return result;
  };
  const auto tickAt = [&](uint32_t at, bool connected = true) {
    nowMs = at;
    update.tick(connected, true, true);
  };

  assert(update.localUploadAvailable() && !update.localUploadBusy() && !update.enabled());
  uint8_t oversizedManifest[] = {2, 0, 0, 1, 0};
  assert(update.stageLocalUpload(oversizedManifest, sizeof(oversizedManifest)) == Result::Invalid);
  assert(submit("1.0.1", 0x5a, 23) == Result::Invalid);
  assert(submit("1.0.1", 0x5a, 25) == Result::Invalid);
  assert(submit("1.0.1", 0x00) == Result::Rejected);
  assert(submit("1.0.0") == Result::Rejected);
  recordedFailure = "1.0.1";
  assert(submit("1.0.1") == Result::Rejected);
  recordedFailure = nullptr;
  storageReadable = false;
  assert(submit("1.0.1") == Result::StorageError);
  storageReadable = true;
  update.m_job.store(Job::Check);
  assert(submit("1.0.1") == Result::Busy);
  update.m_job.store(Job::None);
  update.m_requested.store(true);  // A manual online check could be waiting for NTP.
  assert(submit("1.0.1") == Result::Accepted);
  assert(update.status().state == State::WaitingForIdle && !update.m_requested.load());
  assert(update.localUploadBusy());
  assert(update.m_localUpload.load()[update.m_localImageOffset] == 0xe9);
  assert(submit("1.0.2") == Result::Busy && releasedUploads == 0);

  tickAt(10);
  constexpr uint32_t idleAt = 10 + kIdleMs;
  tickAt(idleAt - 1);
  assert(!update.busy() && notifications == 0);
  tickAt(idleAt);
  assert(update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt + kMaintenanceLeadMs, false);
  assert(!update.busy() && update.m_localUpload.load() && releasedUploads == 0);

  constexpr uint32_t secondStart = idleAt + kMaintenanceLeadMs + 1;
  tickAt(secondStart);
  Preferences::rejectRoleWrite = true;
  tickAt(secondStart + kMaintenanceLeadMs);
  Preferences::rejectRoleWrite = false;
  assert(!update.busy() && prepareCalls == 1 && notifications == 0);
  assert(update.status().state == State::Error && !update.m_localUpload.load());
  assert(!update.m_candidateReady.load() && releasedUploads == 1);

  assert(submit("1.0.1") == Result::Accepted);
  constexpr uint32_t thirdStart = secondStart + kMaintenanceLeadMs + 1;
  tickAt(thirdStart);
  tickAt(thirdStart + kMaintenanceLeadMs);
  assert(update.busy() && prepareCalls == 2 && notifications == 1 && update.m_job.load() == Job::Install);
  update.m_localUpload.load()[update.m_localImageOffset] = 0;
  stagedImage = update.m_localUpload.load() + update.m_localImageOffset;
  update.installRelease();
  assert(flashesStarted == 0 && bytesWritten == 0 && bootSwitches == 0 && reboots == 0);
  assert(releasedUploads == 2 && !update.busy() && update.status().state == State::Error);
  update.m_job.store(Job::None);

  assert(submit("1.0.1") == Result::Accepted);
  constexpr uint32_t fourthStart = thirdStart + kMaintenanceLeadMs + 1;
  tickAt(fourthStart);
  tickAt(fourthStart + kMaintenanceLeadMs);
  stagedImage = update.m_localUpload.load() + update.m_localImageOffset;
  update.installRelease();
  assert(prepareCalls == 3 && notifications == 2);
  assert(flashesStarted == 1 && bytesWritten == 24 && bootSwitches == 1 && reboots == 1);
  assert(releasedUploads == 3 && update.status().state == State::Rebooting);
  std::printf("PASS: local OTA envelope guards, ownership, and role gate without network time\n");
  std::printf("PASS: local OTA SHA rejection before erasure, standby write, trial record, and reboot\n");
}

void checkImmediateInstall() {
  using Job = FirmwareUpdate::Job;
  using State = FirmwareUpdate::State;
  constexpr char version[] = "1.0.1";
  FirmwareUpdate update;
  update.m_worker = &update;
  update.m_configured = true;
  update.m_storageOk = true;
  update.m_prepareInstall = prepareRole;
  std::memcpy(update.m_candidate.version, version, sizeof(version));
  update.m_candidateReady.store(true);
  update.publish(State::WaitingForIdle, "Verified", 0, version);
  prepareCalls = notifications = 0;

  auto tickAt = [&](uint32_t at, bool stopped, bool connected = true, bool healthy = true) {
    nowMs = at;
    update.tick(connected, stopped, healthy);
  };
  tickAt(10, false, false);
  assert(!update.status().canInstallNow && !update.requestInstallNow(version));
  tickAt(11, false, true, false);
  assert(!update.status().canInstallNow && !update.requestInstallNow(version));
  tickAt(12, false);
  assert(update.status().canInstallNow && !update.enabled());
  assert(!update.requestInstallNow("1.0.2") && update.m_job.load() == Job::None);
  update.m_installRetryAt.store(20);
  assert(!update.status().canInstallNow && !update.requestInstallNow(version));
  tickAt(20, false);
  update.m_job.store(Job::Check);
  assert(!update.status().canInstallNow && !update.requestInstallNow(version));
  update.m_job.store(Job::None);
  uint8_t localUpload = 0;
  update.m_localUpload.store(&localUpload);
  assert(!update.status().canInstallNow && !update.requestInstallNow(version));
  update.m_localUpload.store(nullptr);

  assert(update.requestInstallNow(version));
  assert(update.busy() && update.immediateInstallInProgress() && !update.requestInstallNow(version));
  tickAt(20 + kMaintenanceLeadMs, false);
  assert(update.busy() && !update.installAllowed() && prepareCalls == 0 && notifications == 0);
  tickAt(20 + kImmediateStopTimeoutMs, false);
  assert(!update.busy() && !update.immediateInstallInProgress() && update.m_job.load() == Job::None);
  assert(prepareCalls == 0 && notifications == 0);

  assert(update.requestInstallNow(version));
  tickAt(nowMs + 1, true, false);
  assert(!update.busy() && !update.immediateInstallInProgress() && notifications == 0);
  tickAt(nowMs + 1, true);

  assert(update.requestInstallNow(version));
  tickAt(nowMs + kMaintenanceLeadMs - 1, true);
  assert(update.busy() && !update.m_idleReady.load() && notifications == 0);
  tickAt(nowMs + 1, true);
  assert(update.m_job.load() == Job::Install && update.installAllowed() && !update.m_idleReady.load());
  assert(prepareCalls == 1 && notifications == 1);
  tickAt(nowMs + 1, false);
  assert(!update.installAllowed());
  update.installRelease();
  assert(!update.busy() && !update.immediateInstallInProgress() && update.status().state == State::Error);
  assert(!update.requestInstallNow(version));
  std::puts("PASS: Immediate OTA guards, maintenance lead, silence and role persistence without 30-second idle");
}

int main() {
  assert(settings.begin() && settings.role() == ExpectedRole);
  FirmwareUpdate update;
  update.m_worker = &update;
  update.m_enabled.store(true);
  update.m_bootCheckDue.store(false);
  update.m_lastCheck.store(std::time(nullptr));
  update.m_candidateReady.store(true);
  update.m_prepareInstall = prepareRole;

  auto tickAt = [&](uint32_t at, bool connected = true) {
    nowMs = at;
    update.tick(connected, true, true);
  };
  constexpr uint32_t idleAt = 10 + kIdleMs;
  tickAt(10);
  tickAt(idleAt - 1);
  assert(!update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt);
  assert(update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt + kMaintenanceLeadMs - 1);
  assert(update.busy() && prepareCalls == 0 && notifications == 0);
  tickAt(idleAt + kMaintenanceLeadMs, false);
  assert(!update.busy() && prepareCalls == 0 && notifications == 0);

  constexpr uint32_t secondStart = idleAt + kMaintenanceLeadMs + 1;
  tickAt(secondStart);
  assert(update.busy() && prepareCalls == 0);
  Preferences::rejectRoleWrite = true;
  constexpr uint32_t failedAt = secondStart + kMaintenanceLeadMs;
  tickAt(failedAt);
  assert(!update.busy() && prepareCalls == 1 && notifications == 0);
  assert(update.status().state == FirmwareUpdate::State::Error);
  assert(update.m_job.load() == FirmwareUpdate::Job::None);

  tickAt(failedAt + kRetryMs - 1);
  assert(!update.busy() && prepareCalls == 1 && notifications == 0);
  Preferences::rejectRoleWrite = false;
  tickAt(failedAt + kRetryMs);
  assert(update.busy() && prepareCalls == 1 && notifications == 0);
  tickAt(failedAt + kRetryMs + kMaintenanceLeadMs);
  assert(update.busy() && prepareCalls == 2 && notifications == 1);
  assert(update.m_job.load() == FirmwareUpdate::Job::Install);

  std::printf("PASS: OTA gate (default role %d), write failure, backoff and install notification\n",
              static_cast<int>(ExpectedRole));
  checkLocalUpload();
  checkImmediateInstall();
}
