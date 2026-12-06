#include "device_web.h"

#include <WiFi.h>
#include <algorithm>
#include <cstdlib>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <memory>
#include <new>
#include <nvs.h>
#include "firmware_update.h"
#include "http_deadline.h"
#include "lan_deck_web_ui.h"
#include "oled_life.h"
#include "oled_saver.h"
#include "oled_saver_samples.h"
#include "settings.h"
#include "wifi_mgr.h"
#include "web_assets/dialog_script.h"
#include "web_assets/firmware_upload_script.h"
#include "web_assets/saver_script.h"
#include "web_assets/wifi_setup_script.h"
#include "web_assets/wifi_qr_decoder.h"

namespace {
constexpr char CookieName[] = "dlna_admin";
constexpr char DeviceHost[] = "marshall-base.local";
constexpr uint32_t SessionIdleMs = 30 * 60 * 1000UL;
constexpr uint32_t SessionLifetimeMs = 8 * 60 * 60 * 1000UL;
constexpr uint32_t LoginBlockMs = 60 * 1000UL;
constexpr uint8_t LoginFailures = 5;
constexpr uint32_t WifiAttemptLifetimeMs = 120000;
// Settings::factoryReset clears this namespace to restore the initial web access.
constexpr char SettingsNamespace[] = "app";
constexpr char LoginProtectionKey[] = "web_pin";
constexpr char SaverImportPath[] = "/display/saver-import";
// Arduino WebServer does not parse query arguments for raw request bodies.
constexpr char SaverImportRowPath[] = "/display/saver-import/row";
constexpr char SaverContentType[] = "application/x-lan-deck-oled";
constexpr char FirmwareUploadPath[] = "/update/upload";
constexpr char FirmwareInstallPath[] = "/update/install";
constexpr char FirmwareUploadContentType[] = "application/octet-stream";
constexpr char FirmwareUploadIncomplete[] = "没有收到完整的固件更新文件。";

const char FirmwareUpdateScript[] PROGMEM = R"OTAUI(
(() => {
  const panel = document.getElementById('firmware-update-panel');
  const feedback = document.getElementById('firmware-install-feedback');
  const connection = document.getElementById('firmware-update-connection');
  if (!panel || !window.fetch || !window.AbortController) return;
  let submitting = false;
  let refreshing = false;
  let revision = 0;

  async function request(url, options = {}) {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 5000);
    try {
      const response = await fetch(url, {...options, cache: 'no-store', signal: controller.signal});
      const type = response.headers.get('Content-Type') || '';
      return {response, type, body: await response.text()};
    } finally {
      clearTimeout(timer);
    }
  }

  async function refresh() {
    if (document.hidden || submitting || refreshing) return;
    const requestedRevision = revision;
    refreshing = true;
    try {
      const {response, type, body} = await request('/update/status');
      if (requestedRevision !== revision) return;
      if (!response.ok || response.redirected || !type.startsWith('text/html')) throw new Error();
      const next = new DOMParser().parseFromString(body, 'text/html').getElementById('firmware-update-state');
      if (!next) throw new Error();
      const current = document.getElementById('firmware-update-state');
      if (current.outerHTML !== next.outerHTML) {
        const focused = current.contains(document.activeElement);
        current.replaceWith(next);
        if (focused) (next.querySelector('button') || panel.querySelector('h2')).focus();
      }
      connection.hidden = true;
    } catch {
      if (requestedRevision === revision) connection.hidden = false;
    } finally {
      refreshing = false;
      if (!submitting && requestedRevision !== revision) refresh();
    }
  }

  panel.addEventListener('submit', async event => {
    const form = event.target;
    if (form.id !== 'firmware-install-now') return;
    event.preventDefault();
    const button = form.querySelector('button');
    if (submitting || button.getAttribute('aria-disabled') === 'true') return;
    const version = form.elements.namedItem('version').value;
    const body = new URLSearchParams({version, inline: '1'});
    submitting = true;
    ++revision;
    button.setAttribute('aria-disabled', 'true');
    feedback.hidden = false;
    feedback.className = 'status-pending';
    feedback.textContent = '正在请求更新…';
    let accepted = false;
    try {
      const reply = await request(form.action, {method: 'POST', body});
      accepted = reply.response.status === 202;
      const plain = reply.type.startsWith('text/plain');
      feedback.className = accepted ? 'status-pending' : 'status-error';
      if (reply.response.redirected && new URL(reply.response.url).pathname === '/login') {
        feedback.textContent = '网页登录已过期，请登录设备后再试。';
      } else {
        feedback.textContent = plain && reply.body ? reply.body :
          accepted ? '已安排更新。设备会停止播放并在安装后重启。' :
          '当前无法开始更新，请查看状态后重试。';
      }
    } catch {
      feedback.className = 'status-error';
      feedback.textContent = '暂未确认更新请求，请查看状态后再试。';
    } finally {
      submitting = false;
      if (!accepted) button.removeAttribute('aria-disabled');
      refresh();
    }
  });

  setInterval(refresh, 3000);
  document.addEventListener('visibilitychange', refresh);
})();
)OTAUI";


const char* wifiScanFeedback(const WifiMgr& wifi) {
  using Scan = WifiMgr::ScanState;
  if (wifi.scanState() == Scan::Failed) return "Wi-Fi 扫描未完成。请重试，或手动输入网络名称。";
  if (wifi.scanState() == Scan::Complete && !wifi.scanCount()) {
    return "这次没有找到 2.4 GHz Wi-Fi。请重试，隐藏网络可手动输入名称。";
  }
  return nullptr;
}

uint64_t uptimeMs() {
  return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}

String escapeHtml(const String& text) {
  return LanDeckWebUi::escapeHtml(text);
}

void appendJsonString(String& json, const String& text) {
  constexpr char Hex[] = "0123456789abcdef";
  json += '"';
  for (size_t i = 0; i < text.length(); ++i) {
    const unsigned char c = text[i];
    if (c == '"' || c == '\\') json += '\\';
    if (c < 0x20) {
      json += F("\\u00");
      json += Hex[c >> 4];
      json += Hex[c & 0x0f];
    } else json += static_cast<char>(c);
  }
  json += '"';
}

bool equalSecret(const String& received, const char* expected, size_t size) {
  if (received.length() != size) return false;
  uint8_t difference = 0;
  for (size_t i = 0; i < size; ++i) difference |= received[i] ^ expected[i];
  return difference == 0;
}

const char* nextPage(const String& next) {
  if (next == "/" || next == "/play" || next == "/stop" ||
      next == "/playback/control" || next == "/playback/volume") return "/";
  if (next == "/playback/url" || next == "/playback/url/save") return "/playback/url";
  if (next == "/playback/playlist") return "/playback/playlist";
  if (next == "/wifi" || next.startsWith("/wifi/")) return "/wifi";
  if (next == "/slaves" || next == "/slave/ctl") return "/slaves";
  if (next == "/security") return "/security";
  if (next == "/tuning" || next.startsWith("/tuning/")) return "/tuning";
  if (next == "/display" || next.startsWith("/display/")) return "/display";
  if (next == "/update" || next == "/update/check" || next == "/update/status" ||
      next == FirmwareUploadPath || next == FirmwareInstallPath) return "/update";
  if (next == "/radio" || next.startsWith("/radio/")) return "/radio";
  if (next == "/diagnostics") return "/diagnostics";
  return "/settings";
}

void appendCodeField(String& body) {
  body += F("<label>网页验证码<input name='code' type='password' inputmode='numeric' "
            "autocomplete='one-time-code' pattern='[0-9]{6}' minlength='6' maxlength='6' required></label>");
}

const char* codeError(int status) {
  return status == 429 ? "尝试次数过多，请稍等再试。" : "验证码不正确，请在设备上核对。";
}

bool validWifiAttempt(const String& id) {
  if (id.length() != 32) return false;
  for (unsigned i = 0; i < id.length(); ++i) {
    const char c = id[i];
    if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) return false;
  }
  return true;
}

bool readNumber(const String& arg, uint16_t& result) {
  if (arg.isEmpty() || arg.length() > 5) return false;
  unsigned long value = 0;
  for (unsigned i = 0; i < arg.length(); ++i) {
    if (arg[i] < '0' || arg[i] > '9') return false;
    value = value * 10 + (arg[i] - '0');
  }
  if (value > 65535) return false;
  result = static_cast<uint16_t>(value);
  return true;
}

const char* updateText(FirmwareUpdate::State state) {
  using State = FirmwareUpdate::State;
  switch (state) {
    case State::Disabled: return "更新服务尚未配置";
    case State::Idle: return "可以检查更新";
    case State::Checking: return "正在检查签名发布信息";
    case State::UpToDate: return "已是最新稳定版本";
    case State::WaitingForIdle: return "已确认新版本，等待停止播放";
    case State::Downloading: return "正在验证并写入固件";
    case State::Rebooting: return "正在重启";
    case State::VerifyingBoot: return "正在检查新版本能否正常运行";
    case State::RolledBack: return "已恢复到上一可用版本";
    case State::Blocked: return "当前发布版本此前未通过启动检查";
    case State::Error: return "更新检查或安装失败";
  }
  return "状态未知";
}
}

class SaverImportHandler final : public RequestHandler {
public:
  explicit SaverImportHandler(DeviceWeb& deviceWeb) : m_deviceWeb(deviceWeb) {}

  bool canHandle(HTTPMethod method, String uri) override {
    return method == HTTP_POST && canRaw(uri);
  }

  bool canRaw(String uri) override { return uri == SaverImportPath || uri == SaverImportRowPath; }

  void raw(WebServer& server, String, HTTPRaw& raw) override {
    switch (raw.status) {
      case RAW_START: {
        clear();
        if (!m_deviceWeb.canAcceptSaverUpload()) return;
        if (server.header("Content-Type") != SaverContentType) {
          m_failure = 415;
          return;
        }
        const int length = server.clientContentLength();
        if (length <= 0) return;
        if (size_t(length) > OledSaverLibrary::kMaxBytes) {
          m_failure = 413;
          return;
        }
        m_expected = size_t(length);
        m_buffer.reset(static_cast<uint8_t*>(heap_caps_malloc(
            m_expected, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!m_buffer) m_failure = 503;
        break;
      }
      case RAW_WRITE:
        if (!m_buffer) return;
        if (raw.currentSize > m_expected - m_size) {
          clear();
          m_failure = 413;
          return;
        }
        memcpy(m_buffer.get() + m_size, raw.buf, raw.currentSize);
        m_size += raw.currentSize;
        break;
      case RAW_END:
        m_finished = m_buffer && m_size == m_expected;
        break;
      case RAW_ABORTED:
        clear();
        break;
    }
  }

  bool handle(WebServer&, HTTPMethod method, String uri) override {
    if (!canHandle(method, uri)) return false;
    m_deviceWeb.importSaver(m_finished ? m_buffer.get() : nullptr, m_size, m_failure,
                            uri == SaverImportRowPath);
    clear();
    return true;
  }

private:
  struct ReleaseBuffer {
    void operator()(uint8_t* value) const { heap_caps_free(value); }
  };

  void clear() {
    m_buffer.reset();
    m_size = m_expected = 0;
    m_failure = 400;
    m_finished = false;
  }

  DeviceWeb& m_deviceWeb;
  std::unique_ptr<uint8_t, ReleaseBuffer> m_buffer;
  size_t m_size = 0;
  size_t m_expected = 0;
  int m_failure = 400;
  bool m_finished = false;
};

class FirmwareUploadHandler final : public RequestHandler {
public:
  explicit FirmwareUploadHandler(DeviceWeb& deviceWeb) : m_deviceWeb(deviceWeb) {}

  bool canHandle(HTTPMethod method, String uri) override {
    return method == HTTP_POST && canRaw(uri);
  }

  bool canRaw(String uri) override { return uri == FirmwareUploadPath; }

  void raw(WebServer& server, String, HTTPRaw& raw) override {
    switch (raw.status) {
      case RAW_START: {
        clear();
        const char* message = nullptr;
        if (const int status = m_deviceWeb.firmwareUploadAccess(message)) {
          m_deviceWeb.m_web.rejectRawUpload(status, message);
          return;
        }
        if (server.header("Content-Type") != FirmwareUploadContentType) {
          m_deviceWeb.m_web.rejectRawUpload(415, "请从固件更新页面选择并上传三个文件。");
          return;
        }
        const int length = server.clientContentLength();
        if (length < int(sizeof(m_prefix) + 3)) {
          m_deviceWeb.m_web.rejectRawUpload(400, FirmwareUploadIncomplete);
          return;
        }
        if (size_t(length) > FirmwareUpdate::MaxUploadBytes) {
          m_deviceWeb.m_web.rejectRawUpload(413, "固件更新文件超出大小限制。");
          return;
        }
        m_expected = size_t(length);
        break;
      }
      case RAW_WRITE:
        append(raw.buf, raw.currentSize);
        break;
      case RAW_END:
        break;
      case RAW_ABORTED:
        clear();
        break;
    }
  }

  bool handle(WebServer& server, HTTPMethod method, String uri) override {
    if (!canHandle(method, uri)) return false;
    const char* message = nullptr;
    int status = m_deviceWeb.firmwareUploadAccess(message);
    if (!status) {
      if (!m_buffer || m_size != m_expected) {
        status = 400;
        message = FirmwareUploadIncomplete;
      } else {
        using Result = FirmwareUpdate::UploadResult;
        switch (m_deviceWeb.m_update.stageLocalUpload(m_buffer.get(), m_size)) {
          case Result::Accepted:
            m_buffer.release();
            status = 202;
            message = "已接收固件更新，设备将在停止播放后验证并安装。";
            break;
          case Result::Busy:
            status = 409;
            message = "设备正在处理固件更新，请稍后查看更新状态。";
            break;
          case Result::Invalid:
            status = 400;
            message = "固件文件的格式或大小与清单不匹配，请重新选择同一发布版本的文件。";
            break;
          case Result::Rejected:
            status = 422;
            message = "签名或固件版本未通过验证，请核对发布渠道和版本。";
            break;
          case Result::StorageError:
            status = 503;
            message = "设备暂时无法保存更新状态，请稍后重试。";
            break;
        }
      }
    }
    clear();
    m_deviceWeb.noCache();
    server.send(status, "text/plain; charset=utf-8", message);
    return true;
  }

private:
  struct ReleaseBuffer {
    void operator()(uint8_t* value) const { free(value); }
  };

  void clear() {
    m_buffer.reset();
    m_size = m_expected = 0;
  }

  void append(const uint8_t* data, size_t bytes) {
    if (bytes > m_expected - m_size) {
      m_deviceWeb.m_web.rejectRawUpload(413, "固件更新文件超出申报大小。");
      return;
    }
    if (!m_buffer) {
      const size_t prefixBytes = std::min(bytes, sizeof(m_prefix) - m_size);
      memcpy(m_prefix + m_size, data, prefixBytes);
      m_size += prefixBytes;
      if (m_size < sizeof(m_prefix)) return;
      const size_t manifestBytes = (uint16_t(m_prefix[0]) << 8) | m_prefix[1];
      const size_t signatureBytes = (uint16_t(m_prefix[2]) << 8) | m_prefix[3];
      const size_t metadataBytes = sizeof(m_prefix) + manifestBytes + signatureBytes;
      if (!manifestBytes || !signatureBytes || metadataBytes >= m_expected) {
        m_deviceWeb.m_web.rejectRawUpload(400, FirmwareUploadIncomplete);
        return;
      }
      if (manifestBytes > FirmwareUpdate::MaxUploadManifestBytes ||
          signatureBytes > FirmwareUpdate::MaxUploadSignatureBytes ||
          m_expected - metadataBytes > FirmwareUpdate::MaxUploadFirmwareBytes) {
        m_deviceWeb.m_web.rejectRawUpload(413, "固件清单、签名或应用文件超出大小限制。");
        return;
      }
      m_buffer.reset(static_cast<uint8_t*>(heap_caps_malloc(m_expected, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
      if (!m_buffer) {
        m_deviceWeb.m_web.rejectRawUpload(503, "设备暂时没有足够的内存接收固件，请稍后重试。");
        return;
      }
      memcpy(m_buffer.get(), m_prefix, sizeof(m_prefix));
      data += prefixBytes;
      bytes -= prefixBytes;
    }
    memcpy(m_buffer.get() + m_size, data, bytes);
    m_size += bytes;
  }

  DeviceWeb& m_deviceWeb;
  std::unique_ptr<uint8_t, ReleaseBuffer> m_buffer;
  uint8_t m_prefix[FirmwareUpdate::UploadHeaderBytes]{};
  size_t m_size = 0;
  size_t m_expected = 0;
};

DeviceWeb::DeviceWeb(DeadlineWebServer& web, Settings& settings, WifiMgr& wifi, FirmwareUpdate& update)
    : m_web(web), m_settings(settings), m_wifi(wifi), m_update(update) {}

void DeviceWeb::begin() {
  snprintf(m_code, sizeof(m_code), "%06lu", static_cast<unsigned long>(esp_random() % 1000000));
  loadLoginProtection();
  invalidateSessions();
  m_web.on("/login", HTTP_GET, [this]() { loginPage(); });
  m_web.on("/login", HTTP_POST, [this]() { login(); });
  m_web.on("/logout", HTTP_POST, [this]() { logout(); });
  m_web.on("/security", HTTP_GET, [this]() { securityPage(); });
  m_web.on("/diagnostics", HTTP_GET, [this]() { diagnosticsPage(); });
  m_web.on("/assets/dialog.js", HTTP_GET, [this]() {
    if (!wifiAccess(false)) return;
    noCache();
    m_web.send_P(200, PSTR("application/javascript; charset=utf-8"), WebAssets::DialogScript);
  });
  m_web.on("/wifi", HTTP_GET, [this]() { wifiPage(); });
  m_web.on("/wifi/status", HTTP_GET, [this]() { wifiStatus(); });
  m_web.on("/wifi/connection", HTTP_GET, [this]() { wifiConnection(); });
  m_web.on("/assets/wifi-setup.js", HTTP_GET, [this]() {
    if (!wifiAccess(false)) return;
    noCache();
    m_web.send_P(200, PSTR("application/javascript; charset=utf-8"), WebAssets::WifiSetupScript);
  });
  m_web.on("/assets/wifi-qr.js", HTTP_GET, [this]() {
    if (!wifiAccess(false)) return;
    noCache();
    m_web.sendHeader("Content-Encoding", "gzip");
    m_web.send_P(200, PSTR("application/javascript; charset=utf-8"),
                 WebAssets::WifiQrDecoder, sizeof(WebAssets::WifiQrDecoder) - 1);
  });
  m_web.on("/wifi/scan", HTTP_POST, [this]() { wifiAction(WifiAction::Scan); });
  m_web.on("/wifi/connect", HTTP_POST, [this]() { wifiAction(WifiAction::Connect); });
  m_web.on("/wifi/connect-saved", HTTP_POST, [this]() { wifiAction(WifiAction::Saved); });
  m_web.on("/wifi/forget", HTTP_POST, [this]() { wifiAction(WifiAction::Forget); });
  m_web.on("/wifi/forget-all", HTTP_POST, [this]() { wifiAction(WifiAction::ForgetAll); });
  m_web.on("/wifi/setup", HTTP_POST, [this]() { wifiAction(WifiAction::Setup); });
  m_web.on("/wifi/cancel", HTTP_POST, [this]() { wifiAction(WifiAction::Cancel); });
  m_web.on("/display", HTTP_GET, [this]() { displayPage(); });
  m_web.on("/display", HTTP_POST, [this]() { saveDisplay(); });
  m_web.on("/display/saver-file", HTTP_GET, [this]() { sendSaverFile(false); });
  m_web.on("/display/saver-preview", HTTP_GET, [this]() { sendSaverFile(true); });
  m_web.on("/display/saver-select", HTTP_POST, [this]() { changeSaver(false); });
  m_web.on("/display/saver-delete", HTTP_POST, [this]() { changeSaver(true); });
  m_web.on("/display/saver-sample", HTTP_GET, [this]() {
    if (!authorize(false)) return;
    noCache();
    if (!m_web.hasArg("type")) {
      m_web.sendHeader("Content-Disposition", "attachment; filename=\"oled-examples.zip\"");
      m_web.send_P(200, PSTR("application/zip"), reinterpret_cast<const char*>(OledSaverSamples::kZip),
                   sizeof(OledSaverSamples::kZip));
      return;
    }
    const String type = m_web.arg("type");
    if (type != "frames" && type != "rule") {
      m_web.send(404, "text/plain; charset=utf-8", "找不到这个屏保示例。");
      return;
    }
    const bool frames = type == "frames";
    m_web.sendHeader("Content-Disposition", frames ? "attachment; filename=\"frames-demo.oled\""
                                                    : "attachment; filename=\"life-rule.oled\"");
    m_web.send_P(200, PSTR("text/plain; charset=utf-8"), frames ? OledSaverSamples::kFrames : OledSaverSamples::kRule);
  });
  m_web.addHandler(new SaverImportHandler(*this));
  m_web.on("/assets/saver.js", HTTP_GET, [this]() {
    if (!authorize(false)) return;
    noCache();
    m_web.send_P(200, PSTR("application/javascript; charset=utf-8"), WebAssets::SaverScript);
  });
  m_web.on("/update", HTTP_GET, [this]() { updatePage(); });
  m_web.on("/update", HTTP_POST, [this]() { updateAction(false); });
  m_web.on("/update/check", HTTP_POST, [this]() { updateAction(true); });
  m_web.on("/update/status", HTTP_GET, [this]() { updateStatus(); });
  m_web.on(FirmwareInstallPath, HTTP_POST, [this]() { updateInstallNow(); });
  m_web.on("/assets/firmware-update.js", HTTP_GET, [this]() {
    if (!authorize(false)) return;
    noCache();
    m_web.send_P(200, PSTR("application/javascript; charset=utf-8"), FirmwareUpdateScript);
  });
  m_web.on("/assets/firmware-upload.js", HTTP_GET, [this]() {
    if (!authorize(false)) return;
    noCache();
    m_web.send_P(200, PSTR("application/javascript; charset=utf-8"), WebAssets::FirmwareUploadScript);
  });
  auto* firmwareUpload = new FirmwareUploadHandler(*this);
  m_web.addHandler(firmwareUpload);
  m_web.setLargeRawUpload(*firmwareUpload, FirmwareUpdate::MaxUploadBytes);
}

void DeviceWeb::loadLoginProtection() {
  m_loginProtection = LoginProtection::Unavailable;
  nvs_handle_t nvs;
  esp_err_t result = nvs_open(SettingsNamespace, NVS_READONLY, &nvs);
  uint8_t enabled = 0;
  if (result == ESP_OK) {
    result = nvs_get_u8(nvs, LoginProtectionKey, &enabled);
    nvs_close(nvs);
  }
  if (result == ESP_ERR_NVS_NOT_FOUND || (result == ESP_OK && enabled == 0)) {
    m_loginProtection = LoginProtection::Off;
  } else if (result == ESP_OK && enabled == 1) {
    m_loginProtection = LoginProtection::On;
  }
}

bool DeviceWeb::saveLoginProtection(bool enabled) {
  nvs_handle_t nvs;
  if (nvs_open(SettingsNamespace, NVS_READWRITE, &nvs) != ESP_OK) return false;
  const bool saved = nvs_set_u8(nvs, LoginProtectionKey, enabled) == ESP_OK && nvs_commit(nvs) == ESP_OK;
  nvs_close(nvs);
  if (saved) m_loginProtection = enabled ? LoginProtection::On : LoginProtection::Off;
  return saved;
}

bool DeviceWeb::loginProtectionAvailable() {
  if (m_loginProtection != LoginProtection::Unavailable) return true;
  notice(503, "网页登录设置不可用", "设备无法读取网页登录设置，请重启设备后再试。", "/");
  return false;
}

void DeviceWeb::invalidateSessions() {
  for (Session& session : m_sessions) session = Session{};
}

bool DeviceWeb::isApClient() {
  return m_wifi.provisioning() && m_web.client().localIP().toString() == m_wifi.apIp();
}

String DeviceWeb::requestHost() {
  String host = m_web.hostHeader();
  host.toLowerCase();
  if (host.endsWith(":80")) host.remove(host.length() - 3);
  return host;
}

void DeviceWeb::setLanHostname(const String& hostname) {
  m_lanHost = hostname.isEmpty() ? String() : hostname + ".local";
}

bool DeviceWeb::validHost(bool ap) {
  const String host = requestHost();
  const String local = m_web.client().localIP().toString();
  if (ap) return host == local;
  return host == local || host == DeviceHost || (!m_lanHost.isEmpty() && host == m_lanHost);
}

bool DeviceWeb::sameOriginPost(bool ap) {
  if (m_web.method() != HTTP_POST || !validHost(ap)) return false;
  const String fetchSite = m_web.header("Sec-Fetch-Site");
  if (!fetchSite.isEmpty() && fetchSite != "same-origin") return false;
  // Match a known device host and scheme rather than trusting an arbitrary Host.
  const String origin = String("http://") + requestHost();
  const String supplied = m_web.header("Origin");
  if (!supplied.isEmpty()) return supplied == origin || supplied == origin + ":80";
  const String referer = m_web.header("Referer");
  return referer.startsWith(origin + '/') || referer.startsWith(origin + ":80/");
}

int DeviceWeb::checkLoginCode(const String& code) {
  const uint64_t now = uptimeMs();
  const uint64_t elapsed = now - m_lastFailure;
  if (m_loginFailures && elapsed >= LoginBlockMs) m_loginFailures = 0;
  if (m_loginFailures >= LoginFailures) {
    m_web.sendHeader("Retry-After", String(static_cast<unsigned>((LoginBlockMs - elapsed + 999) / 1000)));
    return 429;
  }
  if (!equalSecret(code, m_code, 6)) {
    ++m_loginFailures;
    m_lastFailure = now;
    return 401;
  }
  m_loginFailures = 0;
  return 200;
}

DeviceWeb::Session* DeviceWeb::findSession() {
  const String cookie = m_web.header("Cookie");
  const String prefix = String(CookieName) + '=';
  const uint64_t now = uptimeMs();
  int start = 0;
  while (start < static_cast<int>(cookie.length())) {
    int end = cookie.indexOf(';', start);
    if (end < 0) end = cookie.length();
    String item = cookie.substring(start, end);
    item.trim();
    if (item.startsWith(prefix)) {
      const String token = item.substring(prefix.length());
      for (Session& session : m_sessions) {
        if (session.token[0] && now - session.issuedAt < SessionLifetimeMs &&
            now - session.seenAt < SessionIdleMs && equalSecret(token, session.token, 32)) {
          session.seenAt = now;
          return &session;
        }
      }
    }
    start = end + 1;
  }
  return nullptr;
}

DeviceWeb::Session& DeviceWeb::newSession() {
  const uint64_t now = uptimeMs();
  Session* slot = &m_sessions[0];
  for (Session& session : m_sessions) {
    if (!session.token[0] || now - session.issuedAt >= SessionLifetimeMs ||
        now - session.seenAt >= SessionIdleMs) {
      slot = &session;
      break;
    }
    if (now - session.seenAt > now - slot->seenAt) slot = &session;
  }
  uint8_t random[16];
  esp_fill_random(random, sizeof(random));
  constexpr char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(random); ++i) {
    slot->token[2 * i] = digits[random[i] >> 4];
    slot->token[2 * i + 1] = digits[random[i] & 15];
  }
  slot->token[32] = '\0';
  slot->issuedAt = now;
  slot->seenAt = now;
  return *slot;
}

void DeviceWeb::issueSessionCookie() {
  const Session& session = newSession();
  m_web.sendHeader("Set-Cookie", String(CookieName) + '=' + session.token +
                    "; Path=/; HttpOnly; SameSite=Strict");
}

void DeviceWeb::clearSessionCookie() {
  m_web.sendHeader("Set-Cookie", String(CookieName) + "=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
}

void DeviceWeb::noCache() {
  m_web.sendHeader("Cache-Control", "no-store");
  m_web.sendHeader("Referrer-Policy", "same-origin");
  m_web.sendHeader("X-Content-Type-Options", "nosniff");
}

void DeviceWeb::redirect(const String& location, int status) {
  noCache();
  m_web.sendHeader("Location", location);
  m_web.send(status, "text/plain; charset=utf-8", "");
}

void DeviceWeb::sendPage(const char* title, const String& body, bool ap, int status,
                         const char* refreshPath, bool interactiveWifi) {
  using LanDeckWebUi::Page;
  const String& route = m_web.uri();
  Page pageTab = Page::Other;
  if (route.startsWith("/wifi")) pageTab = Page::Network;
  else if (route == "/display" || route.startsWith("/display/")) pageTab = Page::Display;
  else if (route.startsWith("/update")) pageTab = Page::Update;
  else if (route == "/diagnostics") pageTab = Page::Diagnostics;

  String page;
  page.reserve(body.length() + 3900);
  const DeviceRole role = m_settings.role();
  LanDeckWebUi::begin(page, title, pageTab, ap, refreshPath, false,
                     ap ? nullptr : m_settings.get().deviceName,
                     ap ? nullptr : LanDeckWebUi::roleLabel(role));
  page += body;
  LanDeckWebUi::end(page);
  noCache();
  m_web.sendHeader("X-Frame-Options", "DENY");
  const char* policy = interactiveWifi
      ? "default-src 'none'; script-src 'self'; connect-src 'self'; img-src blob:; "
        "style-src 'unsafe-inline'; form-action 'self'; base-uri 'none'; frame-ancestors 'none'"
      : (route == "/display" || route == "/update") && status == 200
          ? "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'unsafe-inline'; "
            "form-action 'self'; base-uri 'none'; frame-ancestors 'none'"
          : "default-src 'none'; style-src 'unsafe-inline'; "
            "form-action 'self'; base-uri 'none'; frame-ancestors 'none'";
  m_web.sendHeader("Content-Security-Policy", policy);
  m_web.send(status, "text/html; charset=utf-8", page);
}

void DeviceWeb::notice(int status, const char* title, const char* message, const char* back, bool ap) {
  String body = F("<section><p>");
  body += escapeHtml(message);
  body += F("</p><a href='");
  body += back;
  body += F("'>返回</a></section>");
  sendPage(title, body, ap, status);
}

bool DeviceWeb::authorize(bool write) {
  if (isApClient()) {
    notice(403, "仅限配网", "此热点只提供 Wi-Fi 配网。", "/wifi", true);
    return false;
  }
  if (!validHost(false) || (write && !sameOriginPost(false))) {
    notice(403, "请求被拒绝", "请从设备地址打开网页后再次提交。", "/login");
    return false;
  }
  if (!loginProtectionAvailable()) return false;
  if (m_loginProtection == LoginProtection::On && !findSession()) {
    redirect(String("/login?next=") + nextPage(m_web.uri()));
    return false;
  }
  if (write && m_update.busy()) {
    notice(409, "固件更新进行中", "请等待更新完成后再修改设置。", "/update");
    return false;
  }
  const String& path = m_web.uri();
  const bool tuning = path == "/tuning" || path.startsWith("/tuning/");
  const bool deviceSettings = path == "/settings" || path.startsWith("/settings/") ||
                              path == "/security" || path == "/factory";
  if (deviceSettings || tuning) {
    noCache();
    m_web.sendHeader("X-Frame-Options", "DENY");
  }
  if (deviceSettings) {
    m_web.sendHeader("Content-Security-Policy",
                     "default-src 'none'; script-src 'self'; style-src 'unsafe-inline'; "
                     "form-action 'self'; base-uri 'none'; frame-ancestors 'none'");
  }
  return true;
}

bool DeviceWeb::wifiAccess(bool write) {
  if (!isApClient()) return authorize(write);
  if (!validHost(true)) {
    if (!write) redirect(String("http://") + m_wifi.apIp() + "/wifi", 302);
    else notice(403, "请求被拒绝", "请从设备配网地址重新打开网页。", "/wifi", true);
    return false;
  }
  if (write && !sameOriginPost(true)) {
    notice(403, "请求被拒绝", "请在配网页内提交网络设置。", "/wifi", true);
    return false;
  }
  if (write && m_update.busy()) {
    notice(409, "固件更新进行中", "请等待更新完成后再修改 Wi-Fi。", "/wifi", true);
    return false;
  }
  return true;
}

void DeviceWeb::loginPage(int status, const char* message) {
  if (isApClient()) {
    redirect("/wifi");
    return;
  }
  if (!validHost(false)) {
    notice(403, "请求被拒绝", "请使用设备 IP 或设备的 .local 地址打开设置。", "/");
    return;
  }
  if (!loginProtectionAvailable()) return;
  if (m_loginProtection == LoginProtection::Off) {
    redirect(nextPage(m_web.arg("next")));
    return;
  }
  if (status == 200 && findSession()) {
    redirect(nextPage(m_web.arg("next")));
    return;
  }
  String body = F("<section><p>在 OLED「网络」菜单或串口查看六位网页验证码。</p>");
  if (message) {
    body += F("<p role='alert'>");
    body += escapeHtml(message);
    body += F("</p>");
  }
  body += F("<form method='post' action='/login'><input type='hidden' name='next' value='");
  body += nextPage(m_web.arg("next"));
  body += F("'>");
  appendCodeField(body);
  body += F("<button type='submit'>登录</button></form></section>");
  sendPage("设备管理登录", body, false, status);
}

void DeviceWeb::login() {
  if (isApClient()) {
    notice(403, "仅限配网", "此热点只提供 Wi-Fi 配网。", "/wifi", true);
    return;
  }
  if (!sameOriginPost(false)) {
    notice(403, "请求被拒绝", "请通过设备登录页提交登录码。", "/login");
    return;
  }
  if (!loginProtectionAvailable()) return;
  if (m_loginProtection == LoginProtection::Off) {
    redirect(nextPage(m_web.arg("next")));
    return;
  }
  const int status = checkLoginCode(m_web.arg("code"));
  if (status != 200) {
    loginPage(status, codeError(status));
    return;
  }
  if (Session* previous = findSession()) *previous = Session{};
  issueSessionCookie();
  redirect(nextPage(m_web.arg("next")));
}

void DeviceWeb::logout() {
  if (!authorize(false)) return;
  if (!sameOriginPost(false)) {
    notice(403, "请求被拒绝", "请在设备管理页内退出登录。", "/wifi");
    return;
  }
  if (Session* session = findSession()) *session = Session{};
  clearSessionCookie();
  redirect(m_loginProtection == LoginProtection::On ? "/login" : "/settings?security=1#web-login");
}

void DeviceWeb::securityPage() {
  if (authorize(false)) redirect("/settings?security=1#web-login");
}

void DeviceWeb::diagnosticsPage() {
  if (!authorize(false)) return;
  String details;
  if (m_diagnostics) m_diagnostics(details);
  String body = F("<section><p>下面的信息可用于排查设备、网络和播放问题。</p>"
                  "<pre class='diagnostic-text'>");
  body += details.isEmpty() ? F("暂无诊断信息。") : escapeHtml(details);
  body += F("</pre><a class='button secondary' href='/diagnostics'>刷新信息</a></section>");
  sendPage("诊断", body);
}

void DeviceWeb::appendSecurityForm(String& body, bool expanded, const char* message) const {
  const bool enabled = m_loginProtection == LoginProtection::On;
  body += F("<details class='disclosure' id='web-login' tabindex='-1'");
  if (expanded) body += F(" open");
  body += F("><summary><span>网页登录码 <small>");
  body += enabled ? F("已开启") : F("已关闭");
  body += F("</small></span>");
  LanDeckWebUi::icon(body, LanDeckWebUi::Icon::Chevron);
  body += F("</summary><div class='disclosure-body'>");
  if (message) {
    body += F("<p role='alert' class='status-error'>");
    body += escapeHtml(message);
    body += F("</p>");
  }
  body += F("<form method='post' action='/settings?security=1#web-login'>");
  if (enabled) {
    body += F("<p class='muted'>网页控制和设备设置需要登录。</p>"
              "<div class='actions'><button class='secondary' type='submit' name='enabled' value='0'>关闭登录码</button>"
              "<button class='secondary' type='submit' formaction='/logout'>退出登录</button></div>");
  } else {
    body += F("<p class='kv'>开启时，输入 OLED「网络」菜单或串口显示的六位码。</p>");
    appendCodeField(body);
    body += F("<button type='submit' name='enabled' value='1'>开启登录码</button>");
  }
  body += F("</form></div></details>");
}

int DeviceWeb::saveSecurity(const char*& message) {
  const String enabled = m_web.arg("enabled");
  if (enabled != "1" && enabled != "0") {
    message = "请选择开启或关闭网页登录码。";
    return 400;
  }
  const bool requested = enabled == "1";
  if (requested == (m_loginProtection == LoginProtection::On)) return 200;
  if (requested) {
    const int status = checkLoginCode(m_web.arg("code"));
    if (status != 200) {
      message = codeError(status);
      return status;
    }
  }
  if (!saveLoginProtection(requested)) {
    message = "设备无法保存网页登录设置，请稍后重试。";
    return 503;
  }
  invalidateSessions();
  m_loginFailures = 0;
  m_lastFailure = 0;
  if (requested) issueSessionCookie();
  else clearSessionCookie();
  return 200;
}

void DeviceWeb::wifiPage() {
  if (!wifiAccess(false)) return;
  const bool ap = isApClient();
  const bool firstPortalVisit = ap && !m_setupPortalVisited;
  if (ap) m_setupPortalVisited = true;
  if (ap && m_wifi.handingOff() && m_wifi.connected()) {
    sendPage("配网成功", wifiHandoff(), true);
    return;
  }
  String body;
  if (ap) {
    body += F("<section><ol class='steps'><li aria-current='step'><strong>让设备连接家中的 Wi-Fi</strong></li>"
              "<li>配网成功后，把手机切回同一个 Wi-Fi，再打开设备网页。</li></ol></section>");
  } else body = wifiSummary();
  const char* scanFeedback = wifiScanFeedback(m_wifi);
  body += F("<section><h2>选择 Wi-Fi 并输入密码</h2><form id='wifi-scan' method='post' action='/wifi/scan'");
  if (m_wifi.scanInProgress()) body += F(" data-pending");
  else if (firstPortalVisit && !m_wifi.connecting()) body += F(" data-auto");
  body += F("><button class='secondary' type='submit'>查找附近的 Wi-Fi</button></form>"
            "<p id='wifi-scan-status' role='status'");
  if (scanFeedback) {
    body += F(" class='status-error'>");
    body += scanFeedback;
  } else body += F(" hidden>");
  body += F("</p><form id='wifi-connect' method='post' action='/wifi/connect' autocomplete='off'>");
  body += F("<label id='wifi-network-choice'>Wi-Fi 名称<select name='found_ssid'>"
            "<option value=''>请选择 Wi-Fi</option>");
  for (size_t i = 0; i < m_wifi.scanCount(); ++i) {
    WifiMgr::ScanResult result;
    if (!m_wifi.scanResult(i, result)) continue;
    const String ssid = escapeHtml(result.ssid);
    body += F("<option value='");
    body += ssid;
    body += F("'>");
    body += ssid;
    if (!result.secure) body += F("（无需密码）");
    body += F("</option>");
  }
  body += F("<option value='' data-manual");
  if (scanFeedback && !m_wifi.scanCount()) body += F(" selected");
  body += F(">手动输入 Wi-Fi 名称</option></select></label>"
            "<label id='wifi-manual'>网络名称<input name='ssid' maxlength='32' autocomplete='off' "
            "autocapitalize='none' spellcheck='false'></label>"
            "<label>Wi-Fi 密码<input id='wifi-password' name='password' type='password' maxlength='64' "
            "autocomplete='new-password'><small class='field-note'>无需密码的网络可以留空。</small></label>"
            "<div class='actions'><button type='submit'>连接并保存</button>"
            "<button id='wifi-show-password' class='secondary' type='button' aria-controls='wifi-password' "
            "aria-pressed='false' hidden>显示密码</button></div></form>"
            "<details class='disclosure' id='wifi-qr' hidden><summary>导入 Wi-Fi 分享码");
  LanDeckWebUi::icon(body, LanDeckWebUi::Icon::Chevron);
  body += F("</summary><div class='disclosure-body'>"
            "<label>选择分享二维码图片<input id='wifi-qr-file' type='file' accept='image/*'></label>"
            "</div></details><p id='wifi-connect-status' role='status' hidden></p></section>"
            "<section id='wifi-complete' hidden><h2>配网成功</h2><ol class='steps'><li id='wifi-handoff-network'>"
            "把手机切回同一个 Wi-Fi。</li><li>在浏览器输入 <code id='wifi-handoff-address'></code>，"
            "或点下面的按钮。</li></ol><a id='wifi-continue' class='button' hidden>打开播放页</a></section>");
  if (!ap || m_wifi.profileCount()) appendWifiProfiles(body, ap);
  if (!ap && m_loginProtection == LoginProtection::On) {
    body += F("<form method='post' action='/logout' style='margin-top:1rem'>"
              "<button class='secondary'>退出登录</button></form>");
  }
  body += F("<script defer src='/assets/dialog.js'></script><script defer src='/assets/wifi-setup.js'></script>");
  const bool waiting = m_wifi.connecting() && m_web.arg("setup") == "1";
  sendPage(ap ? "Wi-Fi 配网" : "网络", body, ap, 200, waiting ? "/wifi?setup=1" : nullptr, true);
}

void DeviceWeb::appendWifiProfiles(String& body, bool ap) {
  body += F("<section id='wifi-profiles'>");
  if (ap) body += F("<details class='disclosure'><summary>管理已保存的网络</summary><div class='disclosure-body'>");
  else body += F("<h2>已保存的网络</h2>");
  body += F(
            "<style>#wifi-qr{margin-block-start:.75rem}"
            ".wifi-actions{display:grid;grid-template-columns:repeat(2,6rem);gap:.55rem}"
            ".wifi-actions button{width:100%}.wifi-action-feedback{min-block-size:1.5rem;margin:.35rem 0}</style>"
            "<div class='wifi-actions' role='group' aria-label='网络设置'>"
            "<button id='wifi-clear' class='secondary' type='button' data-open-dialog='wifi-forget-all'");
  if (!m_wifi.profileCount()) body += F(" disabled");
  body += F(">清除</button><form id='wifi-setup-toggle' method='post' action='");
  const bool canCancel = m_wifi.canCancelSetup();
  body += canCancel ? F("/wifi/cancel") : F("/wifi/setup");
  body += F("'><button type='submit'");
  if (!canCancel && (ap || m_wifi.provisioning())) body += F(" disabled");
  body += canCancel ? F(">结束配网</button></form></div>") : F(">配网</button></form></div>");
  body += F("<p class='muted small'>热点名称和密码可在设备屏幕查看。</p>"
            "<div class='wifi-action-feedback'><span id='wifi-action-status' role='status'");
  const String networkAction = m_web.arg("network");
  if (networkAction == "cleared") body += F(" class='status-ok'>已清除已保存的网络。");
  else if (networkAction == "forgotten") body += F(" class='status-ok'>已忘记此网络。");
  else body += '>';
  body += F("</span></div><p class='muted' id='wifi-profile-empty'");
  if (m_wifi.profileCount()) body += F(" hidden");
  body += F(">还没有保存网络。</p><div id='wifi-profile-list'>");
  for (size_t i = 0; i < m_wifi.profileCount(); ++i) {
    const String ssid = escapeHtml(m_wifi.profileSsid(i));
    body += F("<form method='post' action='/wifi/connect-saved' class='item'><input type='hidden' name='ssid' value='");
    body += ssid;
    body += F("'><p>");
    body += ssid;
    body += F("</p><div class='actions'><button class='secondary' type='submit'>连接</button>"
              "<button class='secondary' type='button' data-open-dialog='wifi-forget-one' data-forget-ssid='");
    body += ssid;
    body += F("'>忘记</button></div></form>");
  }
  body += F("</div>");
  LanDeckWebUi::confirmDialog(body, "wifi-forget-all", "清除已保存的网络",
                              "设备会删除所有已保存的网络。当前 Wi-Fi 连接会保留。",
                              "/wifi/forget-all", "确认清除");
  LanDeckWebUi::confirmDialog(body, "wifi-forget-one", "忘记此网络",
                              "设备会删除这条已保存的网络。若正在使用它，连接可能中断。",
                              "/wifi/forget", "确认忘记", "ssid");
  if (ap) body += F("</div></details>");
  body += F("</section>");
}

String DeviceWeb::wifiSummary() {
  String body = F("<section><h2>Wi-Fi 状态</h2><p class='status'><span id='wifi-state'");
  if (m_wifi.connecting() || (m_wifi.provisioning() && !m_wifi.connected())) {
    body += F(" class='status-pending'");
  } else if (m_wifi.connected()) {
    body += F(" class='status-ok'");
  }
  body += '>';
  body += escapeHtml(m_wifi.statusText());
  body += F("</span></p><dl class='facts'><dt>配网热点</dt><dd id='wifi-ap-name' data-name='");
  const String hotspotName = escapeHtml(m_wifi.apSsid());
  body += hotspotName;
  body += F("'>");
  body += m_wifi.provisioning() ? hotspotName : String(F("未开启"));
  body += F("</dd>");
  if (m_wifi.connected()) {
    body += F("<dt>当前 Wi-Fi 名称</dt><dd>");
    body += escapeHtml(WiFi.SSID());
    body += F("</dd><dt>设备地址</dt><dd>");
    body += escapeHtml(m_wifi.ip());
    body += F("</dd><dt>信号强度</dt><dd>");
    body += String(WiFi.RSSI());
    body += F(" dBm</dd><dt>MAC</dt><dd>");
    body += escapeHtml(WiFi.macAddress());
    body += F("</dd>");
  }
  body += F("</dl></section>");
  return body;
}

String DeviceWeb::wifiHandoff() {
  String body = F("<section><ol class='steps'><li>在手机设置里切回 <strong>");
  body += escapeHtml(WiFi.SSID());
  body += F("</strong>。</li><li>在浏览器输入 <code>");
  const String url = "http://" + escapeHtml(m_wifi.ip()) + '/';
  body += url;
  body += F("</code>，或点下面的按钮。</li></ol><a class='button' href='");
  body += url;
  body += F("'>打开播放页</a></section>");
  return body;
}

void DeviceWeb::wifiStatus() {
  if (!wifiAccess(false)) return;
  const bool ap = isApClient();
  const bool waiting = m_wifi.connecting() || m_wifi.scanInProgress();
  if (m_web.arg("inline") == "1") {
    if (m_web.arg("scan") == "1") {
      wifiScanResult();
      return;
    }
    const char* state = "offline";
    if (waiting) state = "pending";
    else if (m_wifi.canCancelSetup()) state = "hotspot";
    else if (m_wifi.provisioning()) state = "provisioning";
    else if (m_wifi.connected()) state = "online";
    wifiConnectionResult(200, state);
    return;
  }
  if (ap && m_wifi.handingOff() && m_wifi.connected()) {
    sendPage("配网成功", wifiHandoff(), true);
    return;
  }
  const bool scan = m_web.arg("scan") == "1";
  if (scan && !m_wifi.scanInProgress()) {
    redirect("/wifi");
    return;
  }
  String body = wifiSummary();
  if (waiting) body += F("<p class='muted'>正在处理，连接状态会自动刷新。</p>");
  if (!ap && m_wifi.provisioning() && !waiting) {
    body += F("<p>需要更换网络时，请连接上方热点。密码可在设备屏幕查看。</p>");
  }
  body += F("<a class='button secondary' href='/wifi'>返回网络</a>");
  sendPage(scan ? "正在扫描 Wi-Fi" : "连接状态", body, ap, 200,
           waiting ? (scan ? "/wifi/status?scan=1" : "/wifi/status") : nullptr);
}

void DeviceWeb::wifiConnectionResult(int status, const char* state, const String& ip) {
  String body = F("{\"state\":\"");
  body += state;
  body += '"';
  if (!ip.isEmpty()) {
    body += F(",\"ip\":");
    appendJsonString(body, ip);
    body += F(",\"ssid\":");
    appendJsonString(body, WiFi.SSID());
  }
  body += '}';
  noCache();
  m_web.send(status, "application/json; charset=utf-8", body);
}

void DeviceWeb::wifiScanResult() {
  if (m_wifi.scanInProgress()) {
    wifiConnectionResult(200, "pending");
    return;
  }
  const bool failed = m_wifi.scanState() == WifiMgr::ScanState::Failed;
  String body = failed ? F("{\"state\":\"scan-failed\"") : F("{\"state\":\"scanned\"");
  if (!failed) {
    body += F(",\"networks\":[");
    bool first = true;
    for (size_t i = 0; i < m_wifi.scanCount(); ++i) {
      WifiMgr::ScanResult result;
      if (!m_wifi.scanResult(i, result)) continue;
      if (!first) body += ',';
      first = false;
      body += F("{\"ssid\":");
      appendJsonString(body, result.ssid);
      body += result.secure ? F(",\"secure\":true}") : F(",\"secure\":false}");
    }
    body += ']';
  }
  if (const char* feedback = wifiScanFeedback(m_wifi)) {
    body += F(",\"message\":");
    appendJsonString(body, feedback);
  }
  body += '}';
  noCache();
  m_web.send(200, "application/json; charset=utf-8", body);
}

void DeviceWeb::wifiConnection() {
  if (!wifiAccess(false)) return;
  const String id = m_web.arg("attempt");
  if (!validWifiAttempt(id) || id != m_wifiAttempt || uptimeMs() - m_wifiAttemptAt >= WifiAttemptLifetimeMs) {
    wifiConnectionResult(404, "missing");
    return;
  }
  using Connection = WifiMgr::UserConnection;
  switch (m_wifi.userConnection()) {
    case Connection::Pending: wifiConnectionResult(200, "pending"); break;
    case Connection::Connected: wifiConnectionResult(200, "connected", m_wifi.userConnectionIp()); break;
    case Connection::Failed: wifiConnectionResult(200, "failed"); break;
    case Connection::SaveFailed: wifiConnectionResult(200, "save-failed"); break;
    case Connection::None: wifiConnectionResult(404, "missing"); break;
  }
}

void DeviceWeb::wifiAction(WifiAction action) {
  if (!wifiAccess(true)) return;
  const bool ap = isApClient();
  using Result = WifiMgr::RequestResult;
  const bool connect = action == WifiAction::Connect || action == WifiAction::Saved;
  const bool interactive = connect && m_web.hasArg("attempt");
  const String id = interactive ? m_web.arg("attempt") : String();
  const bool forget = action == WifiAction::Forget || action == WifiAction::ForgetAll;
  const bool manage = (forget || action == WifiAction::Scan || action == WifiAction::Setup || action == WifiAction::Cancel) &&
                      m_web.arg("inline") == "1";
  if (interactive && !validWifiAttempt(id)) {
    wifiConnectionResult(400, "invalid");
    return;
  }
  if (forget && m_web.arg("confirm") != "yes") {
    if (manage) wifiConnectionResult(400, "confirmation");
    else notice(400, "需要确认", "请在网络页确认后再删除已保存的网络。", "/wifi", ap);
    return;
  }
  Result result = Result::Busy;
  switch (action) {
    case WifiAction::Scan:
      result = m_wifi.requestScan() ? Result::Accepted : Result::Busy;
      if (ap && result == Result::Accepted) m_setupPortalVisited = true;
      break;
    case WifiAction::Connect: {
      String ssid = m_web.arg("ssid");
      if (ssid.isEmpty()) ssid = m_web.arg("found_ssid");
      result = m_web.hasArg("password")
                 ? m_wifi.requestConnect(ssid, m_web.arg("password")) : Result::Invalid;
      break;
    }
    case WifiAction::Saved: result = m_wifi.requestConnectSaved(m_web.arg("ssid")); break;
    case WifiAction::Forget: result = m_wifi.forgetProfile(m_web.arg("ssid")); break;
    case WifiAction::ForgetAll: result = m_wifi.forgetAll(); break;
    case WifiAction::Setup:
      if (ap) {
        notice(403, "热点已开启", "当前已通过设备热点访问配网。", "/wifi", true);
        return;
      }
      result = m_wifi.requestSetup() ? Result::Accepted : Result::Busy;
      break;
    case WifiAction::Cancel:
      result = m_wifi.cancelSetup() ? Result::Accepted : Result::Busy;
      break;
  }
  if (connect && result == Result::Accepted) {
    m_wifiAttempt = id;
    m_wifiAttemptAt = uptimeMs();
  }
  if (interactive || manage) {
    switch (result) {
      case Result::Accepted: wifiConnectionResult(forget ? 200 : 202, forget ? "removed" : "pending"); break;
      case Result::Busy: wifiConnectionResult(409, "busy"); break;
      case Result::Invalid: wifiConnectionResult(400, "invalid"); break;
      case Result::Full: wifiConnectionResult(409, "full"); break;
      case Result::NotFound: wifiConnectionResult(404, "missing"); break;
      case Result::StorageError: wifiConnectionResult(500, "save-failed"); break;
    }
    return;
  }
  switch (result) {
    case Result::Accepted:
      if (action == WifiAction::Scan) {
        redirect("/wifi/status?scan=1");
      } else if (forget) {
        redirect(action == WifiAction::Forget ? "/wifi?network=forgotten" : "/wifi?network=cleared");
      } else if (action == WifiAction::Setup || (action == WifiAction::Cancel && !ap)) {
        redirect("/wifi?setup=1");
      } else {
        const char* message = "正在验证连接。切换网络时如页面断开，可按设备屏幕上的地址重新打开。";
        if (action == WifiAction::Cancel) message = "正在结束配网，请切回设备所在的局域网。";
        String body = F("<section><p>");
        body += message;
        body += F("</p><a href='/wifi/status'>查看连接状态</a></section>");
        sendPage("Wi-Fi 网络操作", body, ap, 202, "/wifi/status");
      }
      return;
    case Result::Busy:
      notice(409, "Wi-Fi 暂时忙", "请等待当前连接或扫描完成后再试。", "/wifi/status", ap);
      return;
    case Result::Invalid:
      notice(400, "网络参数有误", "请核对 Wi-Fi 名称和密码。", "/wifi", ap);
      return;
    case Result::Full:
      notice(409, "已达保存上限", "请先忘记一条不用的网络。", "/wifi", ap);
      return;
    case Result::NotFound:
      notice(404, "未找到网络", "请刷新已保存网络列表再试。", "/wifi", ap);
      return;
    case Result::StorageError:
      notice(500, "保存失败", "设备没有成功写入 Wi-Fi 设置。", "/wifi", ap);
      return;
  }
}

void DeviceWeb::displayPage() {
  if (!authorize(false)) return;
  const DisplaySettings& value = m_settings.display();
  String body = F("<style>"
                  ".display-fields{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:0 1rem}"
                  "@media(max-width:480px){.display-fields{grid-template-columns:1fr}}"
                  ".saver-heading{display:flex;align-items:baseline;gap:.6rem}.saver-entry strong{min-width:0}"
                  ".saver-list{list-style:none;margin:0 0 1rem;padding:0}.saver-entry{display:flex;"
                  "flex-wrap:wrap;align-items:center;justify-content:space-between;gap:.35rem .75rem}"
                  ".saver-entry .actions{margin:.1rem 0}.saver-entry .actions form{margin:0}"
                  ".saver-select button{min-inline-size:5.3rem}"
                  ".saver-preview{margin:.8rem 0 0}.saver-preview canvas{display:block;"
                  "width:min(100%,384px);height:auto;aspect-ratio:2/1;background:#0a0a0a;"
                  "border:1px solid var(--border);border-radius:.45rem;image-rendering:pixelated}"
                  ".saver-preview figcaption{margin-top:.35rem}"
                  "</style><section><h2>空闲与熄屏</h2>"
                  "<form method='post' action='/display' id='display-settings'><div class='display-fields'>"
                  "<label>OLED 界面语言<select name='language'><option value='en'");
  if (value.language == DisplayLanguage::English) body += F(" selected");
  body += F(">English</option><option value='zh'");
  if (value.language == DisplayLanguage::Chinese) body += F(" selected");
  body += F(">简体中文</option></select></label>"
            "<label>空闲屏保<select name='enabled'><option value='1'");
  if (value.enabled) body += F(" selected");
  body += F(">开启</option><option value='0'");
  if (!value.enabled) body += F(" selected");
  body += F(">关闭</option></select></label>"
            "<label>空闲动画等待时间（秒）<input name='animation' type='number' min='0' max='3599' "
            "required value='");
  body += String(value.animationSeconds);
  body += F("'></label><label>空闲熄屏时间（秒）"
            "<input name='blank' type='number' min='15' max='3600' required value='");
  body += String(value.blankSeconds);
  body += F("'></label></div><p class='muted'>关闭屏保后，空闲时继续显示。动画设为 0 时跳过动画，"
            "直接等到熄屏。动画开启时至少等待 5 秒，且要早于熄屏。按键可唤醒屏幕。</p>"
            "<div class='actions'><button>保存屏幕设置</button>"
            "<span id='display-settings-status' role='status'></span></div></form></section>"
            "<section id='saver-catalog'><div class='saver-heading'><h2>屏保</h2>"
            "<span id='saver-status' role='status'");
  const String status = m_web.arg("saver");
  if (status == "selected") body += F(" class='status-ok'>已切换屏保");
  else if (status == "deleted") body += F(" class='status-ok'>已删除屏保");
  else body += '>';
  body += F("</span></div><ul class='saver-list'>");
  appendSaver(body, "fish", "像素鱼", true);
  appendSaver(body, "life", "康威雪花", true);
  std::unique_ptr<OledSaverInfo[]> catalog(new (std::nothrow) OledSaverInfo[OledSaverLibrary::kMaxPackages]);
  if (catalog) {
    const size_t count = oledSavers.list(catalog.get(), OledSaverLibrary::kMaxPackages);
    for (size_t i = 0; i < count; ++i) appendSaver(body, catalog[i].id, catalog[i].name, false);
  }
  body += F("</ul><form id='saver-import' action='/display/saver-import/row' method='post'>"
            "<label>导入屏保文件<input type='file' name='package' accept='.oled' required>"
            "<small class='field-note'>最多保留 32 个 .oled 文件，动画文件最多 96 KiB，规则文件最多 8 KiB。</small></label>"
            "<div class='actions'><button type='submit' disabled>导入</button>"
            "<button type='button' class='secondary' id='saver-import-preview' disabled>预览文件</button>"
            "<a class='button secondary' href='/display/saver-sample'>规则示例</a></div>"
            "<p class='muted' id='saver-import-status' role='status'></p></form>"
            "<figure class='saver-preview' id='saver-preview' hidden>"
            "<canvas width='128' height='64' role='img' aria-label='OLED 黑白屏保预览' data-life-seeds='");
  for (const char* seed : OledLife::kSeeds) {
    body += seed;
    body += ' ';
  }
  body += F("' data-life-ages='");
  for (int age : OledLife::kInitialAges) {
    body += String(age);
    body += ' ';
  }
  body += F("' data-life-fade='");
  for (int radius : OledLife::kFadeRadii) {
    body += String(radius);
    body += ' ';
  }
  body += F("' data-life-config='");
  body += String(OledLife::kFrameMs);
  body += ' ';
  body += String(OledLife::kRadius);
  body += ' ';
  body += String(OledLife::kFirstLifetime);
  body += ' ';
  body += String(OledLife::kLastLifetime);
  body += F("'></canvas><figcaption class='row'><span class='muted' id='saver-preview-caption' aria-live='polite'></span>"
            "<button type='button' class='secondary' id='saver-preview-close'>关闭预览</button></figcaption></figure>");
  LanDeckWebUi::confirmDialog(body, "saver-delete-dialog", "删除屏保", "将删除这个导入的屏保文件。",
                            "/display/saver-delete", "删除", "id");
  body += F("<noscript><p>导入、预览和删除需要启用 JavaScript。</p></noscript></section>"
            "<script src='/assets/dialog.js' defer></script><script src='/assets/saver.js' defer></script>");
  sendPage("屏幕", body);
}

void DeviceWeb::appendSaver(String& body, const char* id, const char* name, bool builtin) {
  const String escapedId = escapeHtml(id);
  const String escapedName = escapeHtml(name);
  const bool active = strcmp(oledSavers.selectedId(), id) == 0;
  body += F("<li class='item saver-entry' data-saver-id='");
  body += escapedId;
  body += F("'><strong>");
  body += escapedName;
  body += F("</strong><div class='actions'><button type='button' class='secondary' data-preview='");
  body += escapedId;
  body += F("' data-name='");
  body += escapedName;
  body += F("' aria-controls='saver-preview'>预览</button>");
  body += F("<form class='saver-select' method='post' action='/display/saver-select'>"
            "<input type='hidden' name='id' value='");
  body += escapedId;
  body += active ? F("'><button class='secondary' disabled>使用中</button></form>")
                 : F("'><button>使用</button></form>");
  if (!builtin) {
    body += F("<button type='button' class='secondary' data-open-dialog='saver-delete-dialog' data-saver-delete='");
    body += escapedId;
    body += F("'>删除</button>");
  }
  body += F("</div></li>");
}

void DeviceWeb::changeSaver(bool remove) {
  if (!authorize(true)) return;
  if (remove && m_web.arg("confirm") != "yes") {
    displayActionResult(400, "请先确认删除屏保。", "/display#saver-catalog", "删除失败");
    return;
  }
  const String id = m_web.arg("id");
  String error;
  const bool ok = remove ? oledSavers.remove(id.c_str(), error) : oledSavers.select(id.c_str(), error);
  if (!ok) {
    displayActionResult(400, error.c_str(), "/display#saver-catalog", remove ? "删除失败" : "切换失败");
    return;
  }
  displayActionResult(200, oledSavers.selectedId(),
                      remove ? "/display?saver=deleted#saver-catalog" : "/display?saver=selected#saver-catalog");
}

void DeviceWeb::sendSaverFile(bool preview) {
  if (!authorize(false)) return;
  const String id = m_web.arg("id");
  noCache();
  if (preview) {
    uint8_t frame[OledSaverLibrary::kFrameBytes];
    String error;
    if (!oledSavers.preview(id.c_str(), frame, error)) {
      m_web.send(404, "text/plain; charset=utf-8", error);
      return;
    }
    m_web.send_P(200, PSTR("application/octet-stream"), reinterpret_cast<const char*>(frame), sizeof(frame));
    return;
  }
  File file = oledSavers.openPackage(id.c_str());
  if (!file) {
    m_web.send(404, "text/plain; charset=utf-8", "找不到这个屏保文件。");
    return;
  }
  m_web.sendHeader("Content-Disposition", "attachment; filename=\"screensaver.oled\"");
  m_web.setContentLength(file.size());
  m_web.send(200, "text/plain; charset=utf-8", "");
  char chunk[1024];
  while (file.available()) {
    const size_t size = file.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (!size) break;
    m_web.sendContent(chunk, size);
  }
}

bool DeviceWeb::canAcceptSaverUpload() {
  return !isApClient() && sameOriginPost(false) && m_loginProtection != LoginProtection::Unavailable &&
         (m_loginProtection != LoginProtection::On || findSession()) && !m_update.busy();
}

void DeviceWeb::importSaver(const uint8_t* payload, size_t size, int failure, bool returnRow) {
  if (!authorize(true)) return;
  noCache();
  if (!payload) {
    const char* error = "没有收到完整的屏保文件。";
    if (failure == 413) error = "屏保文件不能超过 96 KiB。";
    else if (failure == 415) error = "请从 OLED 屏幕设置页面导入 .oled 文件。";
    else if (failure == 503) error = "设备暂时没有足够的空间接收文件。";
    m_web.send(failure, "text/plain; charset=utf-8", error);
    return;
  }
  OledSaverInfo entry;
  String error;
  if (!oledSavers.import(payload, size, entry, error)) {
    m_web.send(422, "text/plain; charset=utf-8", error);
    return;
  }
  if (returnRow) {
    String row;
    appendSaver(row, entry.id, entry.name, false);
    m_web.send(201, "text/html; charset=utf-8", row);
  } else {
    m_web.send(201, "text/plain; charset=utf-8", "已导入屏保。");
  }
}

void DeviceWeb::saveDisplay() {
  if (!authorize(true)) return;
  const String enabled = m_web.arg("enabled");
  DisplaySettings value = m_settings.display();
  if (m_web.hasArg("language")) {
    const String language = m_web.arg("language");
    if (language == "en") value.language = DisplayLanguage::English;
    else if (language == "zh") value.language = DisplayLanguage::Chinese;
    else {
      displayActionResult(400, "请选择简体中文或 English。", "/display", "语言设置有误");
      return;
    }
  }
  value.enabled = enabled == "1";
  if ((enabled != "1" && enabled != "0") || !readNumber(m_web.arg("animation"), value.animationSeconds) ||
      !readNumber(m_web.arg("blank"), value.blankSeconds) || !Settings::validDisplay(value)) {
    displayActionResult(400, "请核对动画时间与熄屏时间的范围和先后顺序。", "/display", "屏幕参数有误");
    return;
  }
  if (!m_settings.saveDisplay(value)) {
    displayActionResult(500, "设备没有成功写入屏幕设置。", "/display", "保存失败");
    return;
  }
  displayActionResult(200, "已保存屏幕设置", "/display");
}

void DeviceWeb::displayActionResult(int status, const char* message, const char* location, const char* errorTitle) {
  if (m_web.arg("async") == "1") {
    noCache();
    m_web.send(status, "text/plain; charset=utf-8", message);
  } else if (status == 200) {
    redirect(location);
  } else {
    notice(status, errorTitle, message, location);
  }
}

namespace {
void appendUpdateStatus(String& body, const FirmwareUpdate::Status& status, bool canInstallNow) {
  using Channel = FirmwareUpdate::Channel;
  using State = FirmwareUpdate::State;
  body += F("<div id='firmware-update-state'><p><strong>");
  body += status.channel == Channel::Development && status.state == State::Disabled
            ? "联网更新已禁用" : updateText(status.state);
  body += F("</strong></p><dl class='facts'><dt>当前版本</dt><dd>");
  body += escapeHtml(status.currentVersion);
  if (status.channel == Channel::Development) body += F("（开发构建）");
  else if (status.localBuild) body += F("（本地构建）");
  body += F("</dd><dt>更新渠道</dt><dd>");
  switch (status.channel) {
    case Channel::Official: body += F("官方稳定版"); break;
    case Channel::Custom: body += F("签名发布渠道"); break;
    case Channel::Development: body += F("开发构建"); break;
    case Channel::Unconfigured: body += F("未配置"); break;
  }
  body += F("</dd>");
  if (status.availableVersion[0]) {
    body += F("<dt>检测到的版本</dt><dd>");
    body += escapeHtml(status.availableVersion);
    body += F("</dd>");
  }
  body += F("</dl>");
  if (status.state == State::Downloading || status.state == State::Rebooting) {
    body += F("<progress aria-label='更新进度' max='100' value='");
    body += String(status.progress);
    body += F("'></progress><p>");
    body += String(status.progress);
    body += F("%</p>");
  }
  if ((status.state == State::Error || status.state == State::Blocked) && status.detail[0]) {
    body += F("<p class='muted small'>");
    body += escapeHtml(status.detail);
    body += F("</p>");
  }
  if (canInstallNow) {
    body += F("<form id='firmware-install-now' method='post' action='/update/install' "
              "aria-describedby='firmware-install-impact'><input type='hidden' name='version' value='");
    body += escapeHtml(status.availableVersion);
    body += F("'><p id='firmware-install-impact'>点击后会停止当前播放，安装完成后设备将自动重启。"
              "请保持供电。</p><button type='submit'>立即更新</button></form>");
  }
  body += F("</div>");
}
}

void DeviceWeb::updateStatus() {
  if (!authorize(false)) return;
  const auto status = m_update.status();
  String body;
  appendUpdateStatus(body, status, status.canInstallNow && m_wifi.stationReady() && !m_update.localUploadBusy());
  noCache();
  m_web.send(200, "text/html; charset=utf-8", body);
}

void DeviceWeb::updatePage() {
  if (!authorize(false)) return;
  using State = FirmwareUpdate::State;
  const auto status = m_update.status();
  const bool localUploadAvailable = m_update.localUploadAvailable();
  const bool localUploadBusy = m_update.localUploadBusy();
  const bool wait = status.state == State::Checking || status.state == State::WaitingForIdle ||
                    status.state == State::Downloading || status.state == State::Rebooting ||
                    status.state == State::VerifyingBoot;
  // Preserve chosen files while the page refreshes the update status.
  const bool refresh = wait && (!localUploadAvailable || localUploadBusy);
  String body = F("<section id='firmware-update-panel'><h2 tabindex='-1'>更新状态</h2>");
  appendUpdateStatus(body, status, status.canInstallNow && m_wifi.stationReady() && !localUploadBusy);
  body += F("<p id='firmware-install-feedback' role='status' hidden></p>"
            "<p id='firmware-update-connection' class='status-pending' role='status' hidden>"
            "暂时连不上设备，正在重试。</p>");
  if (wait && !refresh) body += F("<a href='/update'>重新查看状态</a>");
  body += F("</section><script defer src='/assets/firmware-update.js'></script>");
  if (status.available) {
    body += F("<section><h2>更新设置</h2><p class='muted'>"
            "设备通过网络检查签名版本，并在停止播放时安装。更新过程中请保持供电。</p>"
            "<form method='post' action='/update'><label>自动更新<select name='enabled'>"
            "<option value='1'");
    if (status.enabled) body += F(" selected");
    body += F(">开启</option><option value='0'");
    if (!status.enabled) body += F(" selected");
    body += F(">关闭</option></select></label><button");
    if (m_update.busy()) body += F(" disabled");
    body += F(">保存更新偏好</button></form><form method='post' action='/update/check' style='margin-top:1rem'>"
              "<button class='secondary'");
    if (m_update.busy() || status.state == State::VerifyingBoot || !m_wifi.connected()) body += F(" disabled");
    body += F(">立即检查</button></form></section>");
  }
  body += F("<section><h2>上传签名固件</h2>");
  if (!localUploadAvailable) {
    body += F("<p class='muted'>本机暂时无法接收签名固件。</p>");
  } else if (localUploadBusy) {
    body += F("<p class='muted'>请等待当前更新操作完成后再上传。</p>");
  } else {
    body += F("<p class='muted'>选择同一发布版本的三个文件。设备会在停止播放后安装，更新期间请保持供电。</p>"
              "<form id='firmware-upload' method='post' action='/update/upload'>"
              "<label>发布清单（manifest.txt）<input type='file' name='manifest' accept='.txt' "
              "data-max-bytes='511' data-file-name='manifest.txt' data-limit='511 字节' required></label>"
              "<label>清单签名（manifest.sig）<input type='file' name='signature' accept='.sig' "
              "data-max-bytes='81' data-file-name='manifest.sig' data-limit='81 字节' required></label>"
              "<label>固件应用（firmware.bin）<input type='file' name='firmware' accept='.bin' "
              "data-max-bytes='3145728' data-file-name='firmware.bin' data-limit='3 MiB' required></label>"
              "<button type='submit' disabled>上传固件</button>"
              "<p><progress id='firmware-upload-progress' aria-label='固件文件上传进度' max='100' hidden></progress></p>"
              "<p><span id='firmware-upload-status' role='status'></span></p>"
              "<a href='/update' id='firmware-upload-result' hidden>查看更新状态</a></form>"
              "<noscript><p>请启用 JavaScript 后再上传。</p></noscript>"
              "<script defer src='/assets/firmware-upload.js'></script>");
  }
  body += F("</section>");
  sendPage("固件更新", body, false, 200, refresh ? "/update" : nullptr);
}

int DeviceWeb::firmwareUploadAccess(const char*& message) {
  if (isApClient()) {
    message = "配网热点只提供 Wi-Fi 配网，请通过局域网打开固件更新页面。";
    return 403;
  }
  if (!sameOriginPost(false)) {
    message = "请从设备地址打开固件更新网页后再提交。";
    return 403;
  }
  if (m_loginProtection == LoginProtection::Unavailable) {
    message = "设备暂时无法读取登录保护设置。";
    return 503;
  }
  if (m_loginProtection == LoginProtection::On && !findSession()) {
    message = "请重新打开固件更新页面，登录设备后再上传。";
    return 403;
  }
  if (m_update.localUploadBusy()) {
    message = "设备正在处理固件更新，请稍后查看更新状态。";
    return 409;
  }
  if (!m_update.localUploadAvailable()) {
    message = "本机暂时无法接收签名固件。";
    return 503;
  }
  return 0;
}

void DeviceWeb::updateInstallNow() {
  if (!authorize(true)) return;
  const bool inlineReply = m_web.arg("inline") == "1";
  const String version = m_web.arg("version");
  const bool accepted = m_wifi.stationReady() && m_update.requestInstallNow(version.c_str());
  constexpr char Pending[] = "已安排更新。设备会停止播放，并在安装完成后自动重启。";
  constexpr char Unavailable[] = "当前版本已变更，或设备正在处理其他操作。请查看更新状态后重试。";
  if (inlineReply) {
    noCache();
    m_web.send(accepted ? 202 : 409, "text/plain; charset=utf-8", accepted ? Pending : Unavailable);
  } else if (accepted) {
    String body = F("<section><p>");
    body += Pending;
    body += F("</p><a href='/update'>查看状态</a></section>");
    sendPage("已安排固件更新", body, false, 202, "/update");
  } else {
    notice(409, "暂无法立即更新", Unavailable, "/update");
  }
}

void DeviceWeb::updateAction(bool manual) {
  if (!authorize(true)) return;
  const auto status = m_update.status();
  if (!status.available) {
    const char* detail = "当前固件没有配置发布地址和签名公钥。";
    if (status.channel == FirmwareUpdate::Channel::Development) {
      detail = "开发构建已禁用联网更新。";
    } else if (status.configured) {
      detail = "更新服务无法启动，请查看更新状态。";
    }
    notice(503, "更新不可用", detail, "/update");
    return;
  }
  if (manual) {
    if (!m_wifi.connected()) {
      notice(409, "尚未联网", "请连接 Wi-Fi 后再检查更新。", "/wifi");
      return;
    }
    if (!m_update.request()) {
      notice(409, "更新请求未接收", "请等待当前操作完成后再次检查。", "/update");
      return;
    }
    sendPage("已请求检查更新", F("<section><p>设备正在安排检查。</p>"
             "<a href='/update'>查看状态</a></section>"), false, 202, "/update");
    return;
  }
  const String enabled = m_web.arg("enabled");
  if (enabled != "1" && enabled != "0") {
    notice(400, "更新参数有误", "请选择开启或关闭自动更新。", "/update");
    return;
  }
  if (!m_update.setEnabled(enabled == "1")) {
    notice(500, "保存失败", "更新偏好没有保存，请稍后重试。", "/update");
    return;
  }
  redirect("/update");
}
