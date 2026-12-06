// ============================================================
// control.cpp — 控制面实现（Web + UPnP/DLNA + 自动播放）
// ============================================================
#include "control.h"
#include "logx.h"             // 串口日志分级（LOGE/LOGW/LOGI/LOGD/LOGV）
#include "settings.h"         // 设备参数（NVS）
#include "player.h"           // 播放引擎（调音 / 统计）
#include "wifi_mgr.h"         // 配网（显示/清除凭据）
#include "radio.h"
#include "soap_request.h"
#include "lan_deck_web_ui.h"
#include <esp_ota_ops.h>      // 当前运行分区（参数页显示 OTA 槽位）
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include "distribute_udp.h"   // 需要 SlaveState 做状态显示（downcast 使用）
#include <WiFi.h>             // WiFiClient（GENA LastChange notify 用）
#include <ESPmDNS.h>
#include <esp_log.h>
#include <new>
#include <utility>
#include <sys/socket.h>
#include <errno.h>
#include <strings.h>

static uint32_t s_ssdpResp = 0;   // SSDP 响应计数（只按 x20 打印，避免刷屏阻塞解码）
static constexpr char SinkProtocols[] =
  "http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*,http-get:*:audio/aac:*,"
  "http-get:*:audio/x-aac:*,http-get:*:audio/mp4:*,http-get:*:audio/m4a:*,http-get:*:audio/x-m4a:*,"
  "http-get:*:audio/flac:*,http-get:*:audio/x-flac:*,"
  "http-get:*:audio/wav:*,http-get:*:audio/x-wav:*,http-get:*:audio/L16:*";
static String xmlEscape(const String& s);

static String deviceUdn() {
  uint8_t mac[6]{};
  if (esp_efuse_mac_get_default(mac) != ESP_OK) {
    const uint64_t fallback = ESP.getEfuseMac();
    for (size_t i = 0; i < sizeof(mac); ++i) mac[i] = fallback >> (8 * i);
  }
  char id[42];
  snprintf(id, sizeof(id), "uuid:9d1a0365-738e-47ff-a418-%02x%02x%02x%02x%02x%02x",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(id);
}

static bool validDeviceName(const String& name) {
  if (name.isEmpty() || name.length() > 39) return false;
  for (size_t i = 0; i < name.length();) {
    const uint8_t first = name[i++];
    if (first < 0x20 || first == 0x7f) return false;
    if (first < 0x80) continue;
    if (first < 0xc2 || first > 0xf4) return false;
    const uint8_t extra = first < 0xe0 ? 1 : (first < 0xf0 ? 2 : 3);
    if (i + extra > name.length()) return false;
    uint32_t codepoint = first & (0x7fU >> (extra + 1));
    for (uint8_t j = 0; j < extra; ++j) {
      const uint8_t next = name[i++];
      if ((next & 0xc0) != 0x80) return false;
      codepoint = (codepoint << 6) | (next & 0x3f);
    }
    if ((extra == 2 && codepoint < 0x800) || (extra == 3 && codepoint < 0x10000) ||
        (codepoint >= 0x80 && codepoint <= 0x9f) || (codepoint >= 0xd800 && codepoint <= 0xdfff) ||
        codepoint == 0xfffe || codepoint == 0xffff || codepoint > 0x10ffff) return false;
  }
  return true;
}

String ControlPanel::jsonEscape(const String& value) {
  String escaped;
  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t ch = value[i];
    if (ch == '"' || ch == '\\') {
      escaped += '\\';
      escaped += static_cast<char>(ch);
    } else if (ch < 0x20) {
      char entity[7];
      snprintf(entity, sizeof(entity), "\\u%04x", ch);
      escaped += entity;
    } else {
      escaped += static_cast<char>(ch);
    }
  }
  return escaped;
}

// 关掉 WebServer 的 "request handler not found" 刷屏（log_e 无法被 onNotFound 拦截，
// 局域网扫描器扫 80 端口时会每秒打几十条 → 阻塞串口 → 解码一卡一卡）
static struct SuppressWsLog {
  SuppressWsLog() { esp_log_level_set("WEBSERVER", ESP_LOG_NONE); }
} s_suppressWsLog;

// 注意: 不能用 PROGMEM! snprintf 无法直接读 flash, 会返回乱码
const char g_descTmpl[] = R"XML(
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <device>
    <deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>
    <friendlyName>%s</friendlyName>
    <manufacturer>DIY</manufacturer>
    <modelName>LanDeck</modelName>
    <UDN>%s</UDN>
    <serviceList>
      <service>
        <serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>
        <serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>
        <SCPDURL>/AVTransport/scpd.xml</SCPDURL>
        <controlURL>/AVTransport/Control</controlURL>
        <eventSubURL>/AVTransport/Event</eventSubURL>
      </service>
      <service>
        <serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>
        <serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>
        <SCPDURL>/ConnectionManager/scpd.xml</SCPDURL>
        <controlURL>/ConnectionManager/Control</controlURL>
        <eventSubURL>/ConnectionManager/Event</eventSubURL>
      </service>
      <service>
        <serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>
        <serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>
        <SCPDURL>/RenderingControl/scpd.xml</SCPDURL>
        <controlURL>/RenderingControl/Control</controlURL>
        <eventSubURL>/RenderingControl/Event</eventSubURL>
      </service>
    </serviceList>
  </device>
</root>
)XML";

void ControlPanel::attachDeviceRole(DeviceRole role, bool (*switchRole)(DeviceRole)) {
  attachDeviceRole(role, switchRole, ReceiverControls{});
}

void ControlPanel::attachDeviceRole(DeviceRole role, bool (*switchRole)(DeviceRole), ReceiverControls receiver) {
  m_role = role;
  m_switchRole = switchRole;
  m_receiver = receiver;
}

void ControlPanel::updateDeviceName(const char* name) {
  const String candidate(name);
  if (!validDeviceName(candidate) || candidate == m_name) return;
  m_name = candidate;
  uint32_t hash = 2166136261U;
  for (size_t i = 0; i < m_name.length(); ++i) hash = (hash ^ static_cast<uint8_t>(m_name[i])) * 16777619U;
  m_configId = hash & 0xffffffU;
  queueSsdpBurst();
}

bool ControlPanel::isSetupClient() {
  return m_wifi && m_wifi->provisioning() &&
         m_server.client().localIP().toString() == m_wifi->apIp();
}

void ControlPanel::begin(const char* friendlyName) {
  m_udn = deviceUdn();
  updateDeviceName(validDeviceName(String(friendlyName)) ? friendlyName : "LanDeck");

  m_server.on("/", [this]() { handleRoot(); });
  registerPlaybackRoutes();
  if (m_role != DeviceRole::Slave) {
    if (panelRadioAvailable()) registerRadioRoutes();
    m_server.on("/play", HTTP_POST, [this]() {
      if (!m_authorizeAdmin || m_authorizeAdmin(true)) handlePlay();
    });
    m_server.on("/stop", HTTP_POST, [this]() {
      if (!m_authorizeAdmin || m_authorizeAdmin(true)) handleStop();
    });
    m_server.on("/slaves", HTTP_GET, [this]() {
      if (!m_authorizeAdmin || m_authorizeAdmin(false)) handleSlaves();
    });
    m_server.on("/slave/ctl", HTTP_POST, [this]() {
      if (!m_authorizeAdmin || m_authorizeAdmin(true)) handleSlaveCtl();
    });
    m_server.on("/desc.xml", [this]() { handleDesc(); });
    // UPnP 服务说明、SOAP 控制和 GENA 事件订阅。
    m_server.on("/AVTransport/scpd.xml", [this]() { handleSCPD(); });
    m_server.on("/ConnectionManager/scpd.xml", [this]() { handleSCPD(); });
    m_server.on("/RenderingControl/scpd.xml", [this]() { handleSCPD(); });
    m_server.on("/AVTransport/Control", HTTP_POST, [this]() { handleAVTransport(); });
    m_server.on("/ConnectionManager/Control", HTTP_POST, [this]() { handleCM(); });
    m_server.on("/RenderingControl/Control", HTTP_POST, [this]() { handleRC(); });
    m_server.on("/AVTransport/Event", HTTP_SUBSCRIBE, [this]() { handleEvent(); });
    m_server.on("/AVTransport/Event", HTTP_UNSUBSCRIBE, [this]() { handleEvent(); });
    m_server.on("/ConnectionManager/Event", HTTP_SUBSCRIBE, [this]() { handleEvent(); });
    m_server.on("/ConnectionManager/Event", HTTP_UNSUBSCRIBE, [this]() { handleEvent(); });
    m_server.on("/RenderingControl/Event", HTTP_SUBSCRIBE, [this]() { handleEvent(); });
    m_server.on("/RenderingControl/Event", HTTP_UNSUBSCRIBE, [this]() { handleEvent(); });
  }
  // ---- 参数页与局域网 API ----
  if (m_set) {
    registerTuningRoutes();
    m_server.on("/settings", HTTP_GET,  [this]() { handleSettingsPage(); });
    m_server.on("/settings", HTTP_POST, [this]() { handleSettingsSave(); });
    if (m_webLogin.save) m_server.on("/security", HTTP_POST, [this]() { handleWebLoginSave(); });
    m_server.on("/settings/name", HTTP_POST, [this]() { handleDeviceNameSave(); });
    if (m_role != DeviceRole::Slave) {
      m_server.on("/settings/cast", HTTP_POST, [this]() { handleCastSettingsSave(); });
    }
    if (m_switchRole) m_server.on("/settings/role", HTTP_POST, [this]() { handleRoleChange(); });
    m_server.on("/factory",  HTTP_POST, [this]() { handleFactory(); });
    m_server.on("/api/status",  [this]() { handleApiStatus(); });
    m_server.on("/api/control", [this]() { handleApiControl(); });
    m_server.on("/api/volume",  [this]() { handleApiVolume(); });
    m_server.on("/api/play",    [this]() { handleApiPlay(); });
  }
  // 兜底：未注册路径静默 404（不打印——刷屏会阻塞串口拖慢解码）
  m_server.onNotFound([this]() {
    if (isSetupClient()) {
      m_server.sendHeader("Location", "/wifi", true);
      m_server.send(302);
      return;
    }
    m_server.send(404, "text/plain", "Not Found");
  });
  // ⚠️ ESP32 WebServer 只收集 collectHeaders 声明的自定义 header！
  // 不声明则 header("CALLBACK"/"SID") 永远返回空 → GENA 订阅的 callback URL 记录
  // 不上 → STOPPED 事件发不出 → 播完不切歌（"有时跳有时不跳"的根因）
  // SOAPACTION（P5）：SOAP 动作名要靠它精确识别，否则只能从 body 猜子串
  const char* hkeys[] = {"SID", "CALLBACK", "TIMEOUT", "X-Token", "SOAPACTION",
                         "Cookie", "Origin", "Host", "Referer", "Sec-Fetch-Site",
                         "Content-Type", "Content-Length"};
  m_server.collectHeaders(hkeys, sizeof(hkeys) / sizeof(hkeys[0]));
  // 网络等待交给低优先级任务，Web/SOAP 主循环不再等待 GENA 的 TCP 回复。
  if (m_role != DeviceRole::Slave) {
    constexpr size_t NotifyQueueDepth = GenaSlotCount * GenaPendingPerSlot;
    m_notifyQueue = xQueueCreate(NotifyQueueDepth, sizeof(NotifyJob*));
    m_notifyResults = xQueueCreate(NotifyQueueDepth, sizeof(NotifyResult));
    if (!m_notifyQueue || !m_notifyResults ||
        xTaskCreatePinnedToCore(notifyTask, "gena", 4096, this, 1, NULL, 0) != pdPASS) {
      if (m_notifyQueue) vQueueDelete(m_notifyQueue);
      if (m_notifyResults) vQueueDelete(m_notifyResults);
      m_notifyQueue = m_notifyResults = NULL;
      LOGE("[GENA] 后台任务创建失败，事件服务不可用\n");
    }
  }
  m_server.begin();
  LOGD("[WEB] Routes ready\n");
  if (m_role != DeviceRole::Slave) LOGD("[DLNA] Renderer ready\n");

  // ⚠️ 必须 beginMulticast 加入 SSDP 组播组(239.255.255.250)，
  // 否则控制点(网易云/BubbleUPnP)发的 M-SEARCH 组播包根本到不了这里，
  // 设备永远搜不到。begin(1900) 只监听单播 = 收不到任何搜索。
  refreshDiscovery();
}

void ControlPanel::queueSsdpBurst() {
  if (m_ssdpAddress == IPAddress() || m_ssdpBurstLeft) return;
  // Spread the first announcement when several renderers join together.
  m_ssdpBurstAt = millis() + esp_random() % 100;
  m_ssdpBurstLeft = 3;
}

void ControlPanel::tickSsdpAnnouncements() {
  if (m_ssdpAddress == IPAddress()) return;
  if (m_ssdpRadioMode && !m_radioSelected) queueSsdpBurst();
  m_ssdpRadioMode = m_radioSelected;
  const uint32_t now = millis();
  if (m_ssdpBurstLeft) {
    if (static_cast<int32_t>(now - m_ssdpBurstAt) < 0) return;
    --m_ssdpBurstLeft;
    m_ssdpBurstAt = now + 500;
  } else {
    const uint32_t interval = m_radioSelected ? 5000 : 2500;
    if (now - m_lastSsdpNotify < interval) return;
  }
  m_lastSsdpNotify = now;
  if (sendNotify()) {
    m_ssdpFailedRounds = 0;
  } else if (++m_ssdpFailedRounds == 3) {
    // Reopen only SSDP. The station address and HTTP subscriptions may still be valid.
    LOGW("[SSDP] Announcement sends failed, retrying multicast bind\n");
    m_udpUpnp.stop();
    m_ssdpAddress = IPAddress();
    m_ssdpBurstLeft = 0;
    m_lastSsdpBindAttempt = now;
  }
}

void ControlPanel::refreshDiscovery() {
  if (m_role == DeviceRole::Slave) return;
  const IPAddress available = (!playbackBlocked() && WiFi.status() == WL_CONNECTED)
                            ? WiFi.localIP() : IPAddress();
  const bool networkChanged = available != m_genaAddress;
  // GENA uses unicast HTTP on the station network, regardless of multicast binding.
  if (networkChanged) {
    m_genaAddress = available;
    for (int i = 0; i < GenaSlotCount; ++i) clearGenaSlot(i);
  }
  if (available == m_ssdpAddress) return;
  constexpr uint32_t SsdpBindRetryMs = 1000;
  const uint32_t now = millis();
  if (!networkChanged && now - m_lastSsdpBindAttempt < SsdpBindRetryMs) return;
  m_udpUpnp.stop();
  m_ssdpAddress = IPAddress();
  m_ssdpBurstLeft = 0;
  if (available == IPAddress()) return;

  m_lastSsdpBindAttempt = now;
  if (!m_udpUpnp.beginMulticast(IPAddress(239, 255, 255, 250), 1900)) {
    m_udpUpnp.stop();
    return;
  }
  m_ssdpAddress = available;
  m_ssdpFailedRounds = 0;
  m_ssdpRadioMode = m_radioSelected;
  queueSsdpBurst();
}

void ControlPanel::loop() {
  collectNotifyResults();
  refreshDiscovery();
  // Seek CLR 短窗重发（UDP 丢包兜底）：成功后 ~500ms 内每 120ms 重发一次
  if (m_clrRetries > 0 && m_dist && (millis() - m_clrLastMs) >= 120) {
    m_clrRetries--;
    m_clrLastMs = millis();
    char msg[20];
    snprintf(msg, sizeof(msg), "CLR %u", (unsigned)m_clrSeq);
    int n = m_dist->slaveCount();
    for (int i = 0; i < n; i++)
      m_dist->sendCtrl(m_dist->slaveIP(i), msg);
  }
  expireTuningPreview();
  m_server.handleClient();
  pollPlaylistFetch();
  if (!playbackBlocked() && m_role != DeviceRole::Slave) {
    handleSearch();
    sendPendingInitialEvents();  // SUBSCRIBE 后补发 SEQ 0 的初始状态
    pollPlaybackRecovery();
    if (!panelPlaybackRecovering()) {
      if (m_trackEndedOffline && !playlistFetchPending()) {
        m_trackEndedOffline = false;
        onTrackEnded();
      }
      if ((!m_radioSelected && m_origin != PlaybackOrigin::Radio) || hasRadioCast())
        pollTransportState();
      tickDirectStation();
      if (!playlistFetchPending()) tickRadio();
    }
  }
  // 音量/静音变了 → RenderingControl LastChange（P3）。≥200ms 节流：拖滑块时只发最新值，
  // 手机滑块能跟随网页/API，又不会一个拖动发几十包把 Web 服务挤住。
  if (m_rcDirty && (millis() - m_rcLastMs) >= 200) {
    m_rcDirty = false;
    m_rcLastMs = millis();
    sendRcLastChange();
  }
  // 音量延迟落盘（P3）：拖动结束后 2s 才写一次 NVS，避免每格都擦写 Flash
  if (m_volSavePending && static_cast<int32_t>(millis() - m_volSaveAt) >= 0) {
    flushVolumeSave();
  }
  tickSsdpAnnouncements();
}

// ============ 统一"开始播一首"入口（P1）============
// 切歌(SetAVTransportURI)、从 CurrentURI 重播、预载下一首推进、网页/API/电台全都走
// 这里。原来每个分支各写一遍状态复位，漏一处就出现"该报 PLAYING 没报 / 不该报 STOPPED
// 却报了"。再叠加一个 8s 过渡窗：play() 到真正起播要 0.5–2s，这期间 isRunning()==false
// 是预期（不是播完），窗口内一律不报 STOPPED，否则控制点连跳/跳错歌。
bool ControlPanel::startTrack(const String& url, PlaybackOrigin origin, bool rememberPrevious,
                              size_t playlistIndex) {
  if (!m_src) return false;
  RadioCatalog::Station interruptedStation;
  bool interruptedRadio = false;
  if (origin == PlaybackOrigin::Phone && m_radio && m_radioSelected && m_origin == PlaybackOrigin::Radio &&
      !m_paused && !m_userStopped && sourceOutputActive()) {
    const int index = m_radio->indexOf(m_radio->selectedId());
    interruptedRadio = index >= 0 && m_radio->station(index, interruptedStation) &&
                       interruptedStation.url == m_lastURI;
  }
  m_src->setLiveRecoveryManaged(origin == PlaybackOrigin::Radio);
  if (!m_src->play(url.c_str())) return false;
  if (origin != PlaybackOrigin::Phone || m_origin != PlaybackOrigin::Phone) {
    clearRadioReturn();
    if (interruptedRadio) {
      m_returnRadioId = std::move(interruptedStation.id);
      m_returnRadioUrl = std::move(interruptedStation.url);
    }
  }
  cancelPlaylistFetch();
  m_playlistAdvancePending = false;
  if (playlistIndex == NoPlaylistTrack) clearPlaylist();
  else m_playlistIndex = playlistIndex;
  if (origin != PlaybackOrigin::Phone || m_origin != PlaybackOrigin::Phone || m_radioSelected)
    clearCastHandover();
  m_src->clearNetworkSuspension();
  m_playbackRecovery = PlaybackRecovery::None;
  m_trackEndedOffline = false;

  if (origin == PlaybackOrigin::Direct) {
    if (!m_directSession) m_directSession = esp_random();
    if (++m_directSession == 0) ++m_directSession;
    m_directSave = DirectStationSave::Pending;
  }
  m_radioStartPending = false;
  m_castRadioPending = false;
  if (origin != PlaybackOrigin::Radio) resetRadioRecovery();
  m_pendingNext = "";       // 显式开始的曲目优先于尚未消费的待播请求。
  const bool newPhoneSession = origin == PlaybackOrigin::Phone &&
                               (m_origin != PlaybackOrigin::Phone || m_userStopped);
  if (url != m_lastURI || origin != m_origin) {
    if (rememberPrevious && !newPhoneSession && m_currentWasPlayed &&
        origin != PlaybackOrigin::Radio && m_origin != PlaybackOrigin::Radio) {
      m_previousURI = m_lastURI;
      m_previousOrigin = m_origin;
      m_previousCastOwner = m_origin == PlaybackOrigin::Phone ? m_castOwner : IPAddress();
    }
    m_currentWasPlayed = false;
  }
  m_origin = origin;
  if (origin != PlaybackOrigin::Radio) m_radioCastOwner = IPAddress();
  m_radioSelected = origin == PlaybackOrigin::Radio;
  if (origin == PlaybackOrigin::Phone) m_phoneURI = url;
  m_lastURI = url;
  if (newPhoneSession) m_previousURI = "";
  bool wasPaused = m_paused;
  m_paused = false; m_pauseNotified = false;
  m_stopSent = false;
  m_userStopped = false;        // 新曲开始：解除"用户已停止"，播完才允许自动推进下一首
  m_seekSuppressUntil = 0;
  m_durationPending = false;    // 时长补发标记按曲目重置（起播边沿再决定是否要补）
  m_transitionUntil = millis() + 8000;
  // ⚠️ falseSince 记"现在"而不是 0：地址失效时 run 永远不会变 true，就没有"停播边沿"，
  // 只能靠这个起点让过渡窗到期(8s)后的 STOPPED 兜底能发出去，控制点才会切走。
  m_falseSince = millis();
  m_lastRunning = false;        // 让起播边沿能再次触发 PLAYING
  // Keep the regular state polling cadence. A new single-device phone track
  // can report its first write early because SourceURL counts output by generation.
  m_runningChkMs = millis();
  if (origin != PlaybackOrigin::Radio && m_radio &&
      !m_radio->setSelection(false, "")) {
    LOGW("[RADIO] Could not remember phone mode\n");
  }
  sendClrAll();
  if (origin != PlaybackOrigin::Radio) sendEventLastChange("TRANSITIONING");
  if (wasPaused) sendAllSlaves("PLY");  // 先清掉上一首，再解除从机冻结。
  return true;
}

void ControlPanel::clearRadioReturn() {
  m_returnRadioId = "";
  m_returnRadioUrl = "";
  m_castRadioPending = false;
}

void ControlPanel::clearPlaylist() {
  MusicPlaylist::Tracks().swap(m_playlist);
  m_playlistUri = "";
  m_playlistIndex = 0;
  m_playlistAdvancePending = false;
}

bool ControlPanel::playPlaylist(MusicPlaylist::Tracks tracks, PlaybackOrigin origin, String playlistUri) {
  if (playbackBlocked() || tracks.empty()) return false;
  String previousNext = std::move(m_nextURI);
  m_nextURI = "";
  m_playlist.swap(tracks);
  std::swap(m_playlistUri, playlistUri);
  if (!startTrack(m_playlist.front().uri, origin, false, 0)) {
    m_nextURI = std::move(previousNext);
    m_playlist.swap(tracks);
    std::swap(m_playlistUri, playlistUri);
    return false;
  }
  m_previousURI = "";
  return true;
}

bool ControlPanel::canStepPlaylist(int direction) const {
  if (m_playlist.empty() || playlistFetchPending()) return false;
  return direction < 0 ? m_playlistIndex > 0 : m_playlistIndex + 1 < m_playlist.size();
}

bool ControlPanel::stepPlaylist(int direction) {
  if (!canStepPlaylist(direction)) return false;
  size_t next = m_playlistIndex;
  do {
    next = direction < 0 ? next - 1 : next + 1;
    if (startTrack(m_playlist[next].uri, m_origin, false, next)) return true;
  } while (direction < 0 ? next > 0 : next + 1 < m_playlist.size());
  return false;
}

bool ControlPanel::replayCurrentTrack() {
  if (playlistFetchPending()) return true;
  if (!m_playlist.empty() && m_origin != PlaybackOrigin::Radio)
    return startTrack(m_playlist[m_playlistIndex].uri, m_origin, false, m_playlistIndex);
  String uri = m_origin == PlaybackOrigin::Radio ? m_phoneURI : m_lastURI;
  return !uri.isEmpty() && startTrack(uri, m_origin == PlaybackOrigin::Radio ? PlaybackOrigin::Phone : m_origin);
}

bool ControlPanel::beginPlaylistFetch(const String& uri, const IPAddress& controller) {
  if (m_playlistFetchUri == uri && m_playlistFetchController == controller) return true;
  String request(uri);
  if (request.length() != uri.length()) return false;
  cancelPlaylistFetch();
  m_playlistFetchUri = std::move(request);
  m_playlistFetchNextUri = "";
  m_playlistFetchController = controller;
  m_playlistFetchPaused = false;
  ++m_playlistFetchGeneration;
  if (!schedulePlaylistFetch()) {
    cancelPlaylistFetch();
    return false;
  }
  sendEventLastChange("TRANSITIONING");
  return true;
}

bool ControlPanel::schedulePlaylistFetch() {
  for (auto*& slot : m_playlistFetchJobs) {
    if (slot) continue;
    auto* job = new (std::nothrow) PlaylistFetch;
    if (!job) return false;
    job->uri = m_playlistFetchUri;
    job->generation = m_playlistFetchGeneration;
    if (job->uri.length() != m_playlistFetchUri.length() ||
        xTaskCreate(playlistFetchTask, "music_list", 6144, job, 1, nullptr) != pdPASS) {
      delete job;
      return false;
    }
    slot = job;
    return true;
  }
  // Two workers cap socket and stack use. If both are retiring, retain only the newest URI.
  return true;
}

void ControlPanel::playlistFetchTask(void* arg) {
  auto* job = static_cast<PlaylistFetch*>(arg);
  LOGD("[TL] us=%u list=%u stage=playlist_worker_start\n", (unsigned)micros(), (unsigned)job->generation);
  job->result = MusicPlaylist::fetch(job->uri, job->tracks, job->generation, job->cancelled);
  LOGD("[TL] us=%u list=%u stage=playlist_worker_done result=%u obsolete=%u\n", (unsigned)micros(),
       (unsigned)job->generation, (unsigned)job->result, (unsigned)job->cancelled.load());
  job->done.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}

void ControlPanel::cancelPlaylistFetch() {
  if (!playlistFetchPending()) return;
  for (auto* job : m_playlistFetchJobs) {
    if (job && job->generation == m_playlistFetchGeneration) job->cancelled.store(true, std::memory_order_relaxed);
  }
  ++m_playlistFetchGeneration;
  m_playlistFetchUri = "";
  m_playlistFetchNextUri = "";
  m_playlistFetchPaused = false;
}

void ControlPanel::pollPlaylistFetch() {
  PlaylistFetch** current = nullptr;
  for (auto*& job : m_playlistFetchJobs) {
    if (!job) continue;
    if (job->generation == m_playlistFetchGeneration) {
      current = &job;
    } else if (job->done.load(std::memory_order_acquire)) {
      delete job;
      job = nullptr;
    }
  }
  if (!playlistFetchPending() || playbackBlocked()) return;
  if (current && !(*current)->done.load(std::memory_order_acquire)) return;
  if (!current && schedulePlaylistFetch()) return;

  PlaylistFetch* job = current ? *current : nullptr;
  if (current) *current = nullptr;
  const String uri = std::move(m_playlistFetchUri);
  String nextUri = std::move(m_playlistFetchNextUri);
  m_playlistFetchUri = "";
  m_playlistFetchNextUri = "";
  const IPAddress controller = m_playlistFetchController;
  const bool paused = m_playlistFetchPaused;
  m_playlistFetchPaused = false;
  if (job && job->result == MusicPlaylist::Result::TooLarge) {
    delete job;
    LOGW("[AVT] Music playlist exceeds the size or track limit\n");
    sendEventLastChange(avtState());
    return;
  }
  String previousNext = std::move(m_nextURI);
  m_nextURI = std::move(nextUri);
  // Single-entry redirect playlists and other decoder-supported formats keep their existing path.
  const bool accepted = job && job->result == MusicPlaylist::Result::Ok && job->tracks.size() > 1
      ? playPlaylist(std::move(job->tracks), PlaybackOrigin::Phone, uri)
      : startTrack(uri, PlaybackOrigin::Phone);
  delete job;
  if (!accepted) {
    m_nextURI = std::move(previousNext);
    sendEventLastChange(avtState());
    return;
  }
  LOGD("[TL] us=%u gen=%u list=%u stage=playlist_committed tracks=%u\n", (unsigned)micros(),
       (unsigned)(m_src ? m_src->generation() : 0), (unsigned)m_playlistFetchGeneration,
       (unsigned)m_playlist.size());
  recordCastController(controller);
  if (paused) pausePlayback();
}

bool ControlPanel::canQueueNextTrack() const {
  return m_playlist.empty() && !playlistFetchPending() && !m_radioSelected && m_pendingNext.isEmpty() &&
         (m_nextURI.startsWith("http://") || m_nextURI.startsWith("https://"));
}

void ControlPanel::setNextTrackUri(const String& url) {
  if (playlistFetchPending()) {
    m_playlistFetchNextUri = url;
    return;
  }
  if (m_radioSelected || !m_playlist.empty()) return;
  m_nextURI = url;
  // Some control points supply NextURI after receiving the end-of-track event.
  if (m_origin == PlaybackOrigin::Phone && canQueueNextTrack() && m_src && !m_src->isRunning()) {
    onTrackEnded();
  }
}

bool ControlPanel::queueNextTrack(bool manual) {
  if (playlistFetchPending()) return false;
  if (!m_playlist.empty()) {
    if (manual) return stepPlaylist(1);
    if (!canStepPlaylist(1)) return false;
    m_playlistAdvancePending = true;
    return true;
  }
  if (canQueueNextTrack()) {
    m_castRadioPending = false;
    m_pendingNext = std::move(m_nextURI);
    m_nextURI = "";
    LOGD("[TL] us=%u gen=%u stage=next_queued manual=%u\n", (unsigned)micros(),
         (unsigned)(m_src ? m_src->generation() : 0), (unsigned)manual);
  } else if (!manual || !m_paused || m_radioSelected || m_pendingNext.isEmpty()) {
    return false;
  }
  if (manual && m_paused) return startQueuedNextTrack();
  return true;
}

bool ControlPanel::startQueuedNextTrack() {
#if LOG_LEVEL >= 2
  const auto previousGeneration = m_src ? m_src->generation() : 0;
#endif
  String next = std::move(m_pendingNext);
  m_pendingNext = "";
  if (!startTrack(next, PlaybackOrigin::Phone)) {
    LOGW("[AVT] 预载的下一首无法开始播放\n");
    return false;
  }
#if LOG_LEVEL >= 2
  LOGD("[TL] us=%u gen=%u stage=next_committed prev_gen=%u\n", (unsigned)micros(),
       (unsigned)(m_src ? m_src->generation() : 0), (unsigned)previousGeneration);
#endif
  return true;
}

bool ControlPanel::canPlayPreviousTrack() const {
  if (playlistFetchPending()) return false;
  if (!m_playlist.empty()) return canStepPlaylist(-1);
  return !m_previousURI.isEmpty() &&
         (m_origin != PlaybackOrigin::Phone ||
          (!m_userStopped && m_castOwner != IPAddress() && m_previousOrigin == PlaybackOrigin::Phone &&
           m_previousCastOwner == m_castOwner));
}

bool ControlPanel::playPreviousTrack() {
  if (!canPlayPreviousTrack()) return false;
  if (!m_playlist.empty()) return stepPlaylist(-1);
  String next = std::move(m_nextURI);
  m_nextURI = "";
  if (!startTrack(m_previousURI, m_previousOrigin, false)) {
    m_nextURI = std::move(next);
    return false;
  }
  m_previousURI = "";
  return true;
}

bool ControlPanel::panelToggle() {
  if (!m_src || (!m_paused && (m_pendingNext.length() || m_playlistAdvancePending))) return false;
  if (playbackBlocked()) {
    if (!canPauseWhileOffline() || m_paused) return false;
    pausePlayback();
    return true;
  }
  if (playlistFetchPending()) {
    if (m_playlistFetchPaused) resumePlayback();
    else pausePlayback();
    return true;
  }
  if (panelRadioMode()) {
    if (!panelRadioHasStations()) return false;
    if (m_radioStartPending || panelRadioReconnecting() ||
        (m_origin == PlaybackOrigin::Radio && !m_userStopped)) stopPlayback();
    else requestRadioPlayback();
    return true;
  }
  if (m_origin == PlaybackOrigin::Radio) {
    if (m_phoneURI.isEmpty()) return false;
    replayCurrentTrack();
    return true;
  }
  if (m_lastURI.isEmpty()) return false;

  uint32_t now = millis();
  bool starting = m_transitionUntil && (int32_t)(m_transitionUntil - now) > 0;
  bool seeking = m_seekSuppressUntil && (int32_t)(m_seekSuppressUntil - now) > 0;
  if (m_paused) {
    resumePlayback();
  } else if (!m_userStopped && (m_src->isRunning() || starting || seeking || panelPlaybackRecovering())) {
    pausePlayback();
  } else {
    replayCurrentTrack();
  }
  return true;
}

bool ControlPanel::panelStop() {
  if (!m_src || (playbackBlocked() && !canPauseWhileOffline())) return false;
  stopPlayback();
  return true;
}

bool ControlPanel::panelVolume(int delta) {
  if (!m_player && !m_src && !m_receiver.setVolumePct) return false;
  const int previous = panelVolumePct();
  const int volume = constrain(previous + constrain(delta, -100, 100), 0, 100);
  if (volume != previous) setVolumePct(volume);
  return true;
}

int ControlPanel::panelVolumePct() const {
  return (m_receiver.volumePct && !m_muted) ? m_receiver.volumePct() : m_volPct;
}

bool ControlPanel::panelNext() {
  if (playbackBlocked() || !m_src || m_pendingNext.length() || m_playlistAdvancePending || playlistFetchPending()) return false;
  if (panelRadioMode() && panelRadioAvailable()) return stepRadioStation(1);
  return queueNextTrack(true);
}

bool ControlPanel::panelPrevious() {
  if (playbackBlocked() || !m_src || playlistFetchPending()) return false;
  if (panelRadioMode() && panelRadioAvailable()) return stepRadioStation(-1);
  return playPreviousTrack();
}

const char* ControlPanel::panelStateLabel() const {
  if (m_role == DeviceRole::Slave) {
    return m_receiver.isPlaying && m_receiver.isPlaying() ? "PLAYING" : "READY";
  }
  if (playlistFetchPending()) return m_playlistFetchPaused ? "PAUSED" : "BUFFERING";
  if (m_paused) return "PAUSED";
  if (!m_userStopped && sourceOutputActive()) return "PLAYING";
  if (panelPlaybackRecovering()) return "BUFFERING";
  if (m_radioStartPending || m_radioOpening || m_radioRetryPending) return "BUFFERING";
  if (m_userStopped || !m_src || !m_lastURI.length()) return "READY";
  if (m_src->isRunning()) return "BUFFERING";
  if (m_src->connectionFailed()) return "READY";
  const uint32_t now = millis();
  if ((m_seekSuppressUntil && (int32_t)(m_seekSuppressUntil - now) > 0) ||
      (m_transitionUntil && (int32_t)(m_transitionUntil - now) > 0)) return "BUFFERING";
  return "READY";
}

bool ControlPanel::idleForUpdate() const {
  if (m_receiver.isPlaying) return !m_receiver.isPlaying();
  if (panelPlaybackRecovering() || playlistFetchPending() || m_playlistAdvancePending ||
      m_paused || m_pendingNext.length() || m_radioStartPending || m_radioOpening ||
      m_radioRetryPending || m_castRadioPending)
    return false;
  const uint32_t now = millis();
  if ((m_seekSuppressUntil && (int32_t)(m_seekSuppressUntil - now) > 0) ||
      (m_transitionUntil && (int32_t)(m_transitionUntil - now) > 0)) return false;
  return (!m_src || !m_src->isRunning()) && (!m_player || !m_player->stats().playing);
}

bool ControlPanel::panelPlaybackRecovering() const {
  return m_playbackRecovery == PlaybackRecovery::Waiting || m_playbackRecovery == PlaybackRecovery::Reopening;
}

bool ControlPanel::panelPlaybackRecoveryFailed() const {
  return m_playbackRecovery == PlaybackRecovery::Failed;
}

void ControlPanel::setPlaybackAccess(PlaybackAccess access) {
  if (m_playbackAccess == access) return;
  const bool wasAvailable = !playbackBlocked();
  m_playbackAccess = access;
  if (access == PlaybackAccess::Available) return;

  if (access == PlaybackAccess::Offline) {
    refreshDiscovery();  // Invalidate multicast and subscriptions even on a same-IP reconnect.
    if (!m_src) return;
    const bool active = panelPlaybackRecovering() || m_src->connectionPending() || m_src->isRunning();
    // The decoder can report the socket failure before the Wi-Fi event reaches this loop.
    constexpr uint32_t RecentPcmMs = 1500;
    const uint32_t lastPcm = m_src->lastDecodedPcmMs();
    const bool interrupted = m_src->connectionFailed() && lastPcm && millis() - lastPcm <= RecentPcmMs;
    if (wasAvailable && !m_userStopped && !m_lastURI.isEmpty() && !m_src->completed() &&
        (m_paused || active || interrupted)) {
      m_src->suspendNetwork();
      m_radioDrainSince = 0;
      m_playbackRecovery = PlaybackRecovery::Waiting;
    }
    return;
  }

  if (m_src && (playlistFetchPending() || m_paused || m_lastURI.length() || m_pendingNext.length() ||
      m_radioStartPending || m_radioRetryPending)) {
    const bool restartRadio = m_radioStartPending || m_radioRetryPending ||
        (m_origin == PlaybackOrigin::Radio && !m_userStopped && !m_paused);
    stopPlayback();
    m_nextURI = "";
    if (!m_radioSelected && m_origin != PlaybackOrigin::Radio) sendEventLastChange("STOPPED");
    if (restartRadio) requestRadioPlayback();
  }
  refreshDiscovery();
}

void ControlPanel::failPlaybackRecovery() {
  stopPlayback();
  m_nextURI = "";
  m_playbackRecovery = PlaybackRecovery::Failed;
  m_falseSince = millis();
  m_stopSent = false;
  LOGW("[PLAY] Playback could not resume after Wi-Fi recovery\n");
}

void ControlPanel::pollPlaybackRecovery() {
  if (!panelPlaybackRecovering()) return;
  const bool radio = m_origin == PlaybackOrigin::Radio;
  if (m_playbackRecovery == PlaybackRecovery::Waiting) {
    if (m_paused) return;
    if (radio) {
      if (radioOutputDraining(millis(), true)) return;
    } else {
      if (m_src->outputBacklogBytes()) return;
      if (m_player) {
        const auto stats = m_player->stats();
        if (stats.ringBytes || stats.pendingBytes) return;
      }
    }
    if (m_src->completed()) {
      m_src->clearNetworkSuspension();
      m_playbackRecovery = PlaybackRecovery::None;
      return;
    }
    const bool live = radio || m_src->streamKind() == Source::StreamKind::Live;
    if (!m_src->resumeNetwork(m_lastURI.c_str(), live)) {
      if (radio) {
        m_playbackRecovery = PlaybackRecovery::None;
        retryRadio(millis(), "Wi-Fi recovery could not reopen station");
      } else {
        failPlaybackRecovery();
      }
      return;
    }
    m_playbackRecovery = PlaybackRecovery::Reopening;
    m_lastRunning = false;
    m_falseSince = 0;
    m_stopSent = false;
    m_seekSuppressUntil = 0;
    if (radio) {
      m_radioOpening = true;
      m_radioPcmDeadline = 0;
    } else {
      sendEventLastChange("TRANSITIONING");
    }
    sendClrAll();
  } else if (m_src->connectionFailed() || m_src->lastDecodedPcmMs()) {
    m_playbackRecovery = PlaybackRecovery::None;
    if (m_src->connectionFailed() && !radio) failPlaybackRecovery();
  }
}

// ============ 媒体控制共用入口（P6：DLNA 与 API 走同一套，状态不分叉）============
void ControlPanel::resumePlayback() {
  if (!m_src) return;
  if (playlistFetchPending()) m_playlistFetchPaused = false;
  m_src->resume();              // 主机解码解冻（保留位置）
  m_paused = false;
  m_pauseNotified = false;
  sendAllSlaves("PLY");         // 从机解除冻结，从暂停点无缝续播
}

void ControlPanel::pausePlayback() {
  if (!m_src) return;
  if (playlistFetchPending()) {
    m_playlistFetchPaused = true;
    if (m_radioSelected || m_userStopped || m_lastURI.isEmpty()) return;
  }
  if (m_radioSelected) {
    stopPlayback();
    return;
  }
  m_castRadioPending = false;
  m_radioStartPending = false;
  m_src->pause();               // 主机解码冻结(保留位置)
  m_paused = true;
  m_pauseNotified = false;
  sendAllSlaves("PSE");         // 从机冻结 ring(暂停点数据保留 → 恢复无缝)
}

void ControlPanel::stopPlayback() {
  cancelPlaylistFetch();
  m_playlistAdvancePending = false;
  m_playbackRecovery = PlaybackRecovery::None;
  m_trackEndedOffline = false;
  clearRadioReturn();
  m_radioStartPending = false;
  resetRadioRecovery();
  m_userStopped = true;         // 用户主动停止：兜底分支不得自动推进预载的下一首
  m_transitionUntil = 0;        // 停止不该还显示"切歌过渡中"（GetTransportInfo 立刻回报 STOPPED）
  m_seekSuppressUntil = 0;
  if (!m_stopSent && !avtCurrentUri().isEmpty()) m_falseSince = millis();
  m_pendingNext = "";           // 已排队待播的下一首也取消，避免"Stop 后又自己响"
  if (m_paused) {               // 从暂停态直接停止：解除从机冻结再 stop
    m_paused = false;
    m_pauseNotified = false;
    sendAllSlaves("PLY");
  }
  if (m_src) {
    m_src->stop();
    m_src->clearNetworkSuspension();
  }
  sendClrAll(); // 多机 Stop 同样清理从机积压，不能继续播旧缓冲。
}

// ============ 音量 / 静音（P3：唯一入口）============
bool ControlPanel::flushVolumeSave() {
  if (!m_volSavePending) return true;
  if (!m_set || !m_set->save()) {
    m_volSaveAt = millis() + 5000;
    LOGW("[RC] Could not save volume, will retry\n");
    return false;
  }
  m_volSavePending = false;
  LOGD("[RC] 音量已保存（volume saved）: %d%%\n", m_volPct);
  return true;
}

// 原来 DLNA、API、设置页三个入口各写各的（DLNA 不写 NVS、各自换算档位），结果
// /api/status、LCD、GetVolume 三处数值对不上，重启还回旧值。统一到这里。
void ControlPanel::setVolumePct(int v, bool persist) {
  m_volPct = constrain(v, 0, 100);
  applyVolumeToOutput();
  if (persist && m_set) {
    m_set->mutableGet().volumePct = m_volPct;   // 内存立即生效（/api/status 读这里）
    m_volSavePending = true;
    m_volSaveAt = millis() + 2000;              // Flash 延迟写（拖滑块时别狂写 NVS）
  }
  m_rcDirty = true;                             // loop 里节流发 RC LastChange
}

void ControlPanel::setMuteState(bool m) {
  m_muted = m;
  applyVolumeToOutput();
  m_rcDirty = true;
}

void ControlPanel::applyVolumeToOutput() {
  const int audiblePct = m_muted ? 0 : m_volPct;
  if (m_receiver.setVolumePct) m_receiver.setVolumePct(audiblePct);
  else if (m_player) {
    m_player->setVolumePct(m_volPct);
    m_player->setMute(m_muted);
  } else if (m_hostVolumePct) m_hostVolumePct(audiblePct);
  else if (m_src) m_src->setVolume(audiblePct * 21 / 100);
}

bool ControlPanel::muted() const {
  return m_player ? m_player->mute() : m_muted;   // 单机版读 Player 的真实值
}

static String genaLastChangeBody(String lc) {
  lc.replace("&", "&amp;"); lc.replace("<", "&lt;");
  lc.replace(">", "&gt;");  lc.replace("\"", "&quot;");
  return "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
         "<e:property><LastChange>" + lc + "</LastChange></e:property></e:propertyset>";
}

String ControlPanel::rcLastChangeBody() {
  return genaLastChangeBody("<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\">"
                            "<InstanceID val=\"0\"><Volume channel=\"Master\" val=\"" +
                            String(panelVolumePct()) + "\"/><Mute channel=\"Master\" val=\"" +
                            String(muted() ? 1 : 0) + "\"/></InstanceID></Event>");
}

void ControlPanel::sendRcLastChange() {
  if (hasGenaSubscriber(1) && sendEventService(1, rcLastChangeBody())) {
    LOGD("[GENA] LastChange(RC): vol=%d mute=%d\n", panelVolumePct(), (int)muted());
  }
}

// ============ 播放状态边沿检测 → GENA LastChange ============
// 目的：网易云等控制点靠 LastChange 事件(TransportState=STOPPED)得知当前曲目
// 播完，才会自动 SetAVTransportURI 播下一首。只回 GetTransportInfo 不够——
// 多数控制点不轮询它。
// 去抖：Seek(Range 续传) 与切歌时 audioI2S 内部会短暂 stop 再重启，isRunning
// 会闪一下 false；用 ≥250ms 持续 false 才报 STOPPED，并叠加 seek 抑制窗。
void ControlPanel::pollTransportState() {
  if (!m_src || playlistFetchPending()) return;
  if (hasRadioCast() && (m_radioStartPending || m_radioOpening || m_radioRetryPending)) return;
  if (!m_paused && m_playlistAdvancePending) {
    m_playlistAdvancePending = false;
    if (stepPlaylist(1)) return;
  }
  // ---- 待推进下一首 ----
  // 自动推进等待恢复。暂停中明确按下 Next 则直接切曲。
  if (!m_paused && m_pendingNext.length()) startQueuedNextTrack();
  const uint32_t now = millis();
  if (now - m_runningChkMs < 100) {
    if (m_origin != PlaybackOrigin::Phone) return;
    const bool pauseEdge = m_paused && !m_pauseNotified;
    const bool firstLocalWrite = m_player && !m_lastRunning && !m_currentWasPlayed &&
                                 !m_paused && !m_userStopped && m_src->lastOutputPcmMs() &&
                                 sourceOutputActive();
    if (!pauseEdge && !firstLocalWrite) return;
  }
  m_runningChkMs = now;
  if (m_paused) {
    // 暂停：audioI2S isRunning=false 属预期，不做停止检测；发一次 PAUSED_PLAYBACK
    if (!m_pauseNotified) {
      m_pauseNotified = true;
      sendEventLastChange("PAUSED_PLAYBACK");
    }
    m_lastRunning = false;
    m_falseSince = 0;
    return;
  }
  if (!m_userStopped && m_src->connectionPending()) {
    if (m_lastRunning) sendEventLastChange("TRANSITIONING");
    m_transitionUntil = now + 8000;
    m_falseSince = now;
    m_lastRunning = false;
    return;
  }
  const bool run = !m_userStopped && sourceOutputActive();
  const bool failed = !m_userStopped && m_src->connectionFailed();
  if (run && !m_lastRunning) {           // 起播边沿 → PLAYING
    m_currentWasPlayed = true;
    m_falseSince = 0;
    m_stopSent = false;
    m_seekSuppressUntil = 0;             // 续传已成功起播 → Seek 抑制使命完成；
                                         // 此后 EOF 是真播完，必须能报 STOPPED（否则拖到
                                         // 末尾 seek 后紧跟的 EOF 会被抑制窗吞掉 → 不跳下一首）
    m_transitionUntil = 0;               // 真的起播了 → 切歌过渡窗使命完成
    // P6：刚起播时解码器往往还没解析出文件头时长，这一包 PLAYING 里的
    // CurrentTrackDuration 会是 0:00:00（控制点据此把进度条/时长钉死）。先记标记，
    // 拿到时长后的第一次轮询补发一次 PLAYING。
    m_durationPending = (m_src->durationSec() == 0);
    sendEventLastChange("PLAYING");
  } else if (!run && m_lastRunning) {    // 出声暂停：等待重新缓冲或确认曲终
    m_falseSince = millis();
    if (m_src->isRunning()) sendEventLastChange("TRANSITIONING");
  }
  // 时长就绪 → 补发一次 PLAYING（只发一次；直播流永远拿不到时长就一直留着标记，
  // 下次 startTrack 会重置，不会反复发）
  if (m_durationPending && run && !m_paused && m_src->durationSec() > 0) {
    m_durationPending = false;
    LOGD("[AVT] 时长就绪 → 补发 PLAYING（dur=%us）\n", (unsigned)m_src->durationSec());
    sendEventLastChange("PLAYING");
  }
  // Refilling the PCM ring is part of the current track. A STOPPED event would
  // tell controllers to advance before the track has drained.
  if (!run && !m_src->isRunning() && !m_stopSent && m_falseSince != 0
      && (failed || (now - m_falseSince >= 250 &&
                     (!m_seekSuppressUntil || int32_t(now - m_seekSuppressUntil) >= 0) &&
                     (!m_transitionUntil || int32_t(now - m_transitionUntil) >= 0)))
      && (!m_stopRetryUntil || int32_t(now - m_stopRetryUntil) >= 0)) {
    // 若自然播完事件没有被消费，仍能在输出耗尽后推进已预载的下一首。
    if (!m_userStopped && !m_playlist.empty() && (failed || m_src->completed()) && stepPlaylist(1)) return;
    if (!m_userStopped && m_playlist.empty() && m_src->completed() && queueNextTrack()) {
      m_lastRunning = run;               // 下面 return，保持边沿状态自洽
      LOGD("[AVT] 停止边沿 → 有预载下一首，改为推进（不报 STOPPED）\n");
      return;
    }
    if (failed) clearRadioReturn();
    // 播完/停止 → STOPPED。发送失败(网络瞬时抖动)不清订阅、不置 stopSent，
    // 1s 后重试——错过 STOPPED 网易云就不会切下一首。
    if (sendEventLastChange("STOPPED")) {
      m_stopSent = true;
    } else {
      m_stopRetryUntil = millis() + 1000;
    }
  }
  m_lastRunning = run;
}

// ============ 曲目播完（由应用主循环转发 EOF）============
// 无下一首可推进时立即发 STOPPED，控制点可据此推歌。发送失败留给 poll 重试。
void ControlPanel::onTrackEnded() {
  if (!m_src || m_paused || m_userStopped || m_radioSelected || m_pendingNext.length() || m_playlistAdvancePending ||
      m_radioStartPending || m_origin == PlaybackOrigin::Radio ||
      !m_src->completed() || !m_src->hasDecodedAudio()) return;
  if (m_playbackAccess == PlaybackAccess::Offline || panelPlaybackRecovering() || playlistFetchPending()) {
    m_trackEndedOffline = true;
    return;
  }
  if (playbackBlocked()) return;
  if (queueNextTrack()) {
    // Advance to the URI already supplied by the control point or playlist.
    LOGD("[AVT] 播完 → 有预载下一首，交 poll 推进\n");
    return;
  }
  m_transitionUntil = 0;
  // 无预载：正常播完告知（成功才置 m_stopSent；失败不置 → poll 250ms 边沿兜底重试）
  if (!m_stopSent && sendEventLastChange("STOPPED")) {
    m_stopSent = true;
    LOGD("[AVT] 曲目播完 → STOPPED 已通知\n");
  } else if (!m_stopSent) {
    LOGD("[AVT] 曲目播完 → STOPPED 发送失败，等待 poll 兜底重试\n");
  }
  if (m_origin == PlaybackOrigin::Phone && m_src->streamKind() != Source::StreamKind::Live &&
      !m_castRadioPending && !m_returnRadioId.isEmpty() &&
      m_set && m_set->castRadioDelaySeconds()) {
    m_phoneEndedAt = millis();
    m_castRadioPending = true;
  }
}

// ============ 向所有从机单发一条控制消息（PSE/PLY 等） ============
void ControlPanel::sendAllSlaves(const char* msg) {
  if (!m_dist) return;
  int n = m_dist->slaveCount();
  for (int i = 0; i < n; i++)
    m_dist->sendCtrl(m_dist->slaveIP(i), msg);
}

// ============ GENA 事件通知 ============
// 前置声明：这两个工具函数定义在文件后半段，事件通知要用
static String upnpTime(uint32_t sec);

// 服务下标：0=AVTransport 1=RenderingControl 2=ConnectionManager（各订阅独立）
static int subIdxFromUri(const String& uri) {
  if (uri.indexOf("RenderingControl") != -1) return 1;
  if (uri.indexOf("ConnectionManager") != -1) return 2;
  return 0;
}

static constexpr uint32_t GenaLeaseMs = 1800 * 1000;

void ControlPanel::clearGenaSlot(int idx) {
  ++m_subGeneration[idx];
  m_sub[idx] = SubState{};
}

void ControlPanel::expireGenaSubscriptions(uint32_t now) {
  for (int idx = 0; idx < GenaSlotCount; ++idx) {
    if (m_sub[idx].ok() && !m_sub[idx].active(now)) clearGenaSlot(idx);
  }
}

bool ControlPanel::hasGenaSubscriber(int service) const {
  const uint32_t now = millis();
  for (int idx = service; idx < GenaSlotCount; idx += GenaServiceCount) {
    if (m_sub[idx].active(now)) return true;
  }
  return false;
}

bool ControlPanel::sendEventService(int service, const String& body) {
  const uint32_t now = millis();
  bool hasSubscriber = false;
  for (int idx = service; idx < GenaSlotCount; idx += GenaServiceCount) {
    SubState& s = m_sub[idx];
    if (!s.active(now)) continue;
    hasSubscriber = true;
    // A backlogged subscriber gets the current snapshot without replaying stale edges.
    if (!s.needInitial && !sendEventSub(idx, body)) s.needInitial = true;
  }
  return hasSubscriber;
}

// Queue a serial event for one subscriber. The main loop owns SID and SEQ.
bool ControlPanel::sendEventSub(int idx, const String& body) {
  SubState& s = m_sub[idx];
  if (!m_notifyQueue || !s.active(millis()) || s.queued >= GenaPendingPerSlot || WiFi.status() != WL_CONNECTED) {
    return false;
  }
  // 解析 callback URL: http://host[:port]/path
  String cb = s.callback;
  int p1 = cb.indexOf("://");
  int p2 = (p1 >= 0) ? cb.indexOf('/', p1 + 3) : -1;
  String hostPort = (p2 >= 0) ? cb.substring(p1 + 3, p2) : cb.substring(p1 + 3);
  String path = (p2 >= 0) ? cb.substring(p2) : "/";
  String host = hostPort;
  uint16_t port = 80;
  int colon = hostPort.indexOf(':');
  if (colon >= 0) { host = hostPort.substring(0, colon); port = (uint16_t)hostPort.substring(colon + 1).toInt(); }

  // 主循环在入队成功后预留 SEQ；后台重试同一快照，不与订阅状态并发写。
  String req = "NOTIFY " + path + " HTTP/1.1\r\nHOST: " + hostPort + "\r\n"
               "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
               "NT: upnp:event\r\nNTS: upnp:propchange\r\n"
               "SID: " + s.sid + "\r\nSEQ: " + String(s.seq) + "\r\n"
               "Content-Length: " + String(body.length()) + "\r\n"
               "CONNECTION: close\r\n\r\n" + body;
  NotifyJob* job = new (std::nothrow) NotifyJob{host, req, port, idx, m_subGeneration[idx], s.seq == 0};
  if (!job) return false;
#if LOG_LEVEL >= 2
  const auto playbackGeneration = m_src ? m_src->generation() : 0;
  const auto playlistId = playlistFetchPending() ? m_playlistFetchGeneration : 0;
  const auto sequence = s.seq;
  job->playbackGeneration = playbackGeneration;
  job->playlistId = playlistId;
  job->sequence = sequence;
  const uint32_t queuedUs = micros();
#endif
  if (xQueueSend(m_notifyQueue, &job, 0) != pdTRUE) {
    delete job;
    return false;  // 队列满不阻塞；保留调用方重试语义。
  }
#if LOG_LEVEL >= 2
  if (idx % GenaServiceCount == 0) {
    LOGD("[TL] us=%u gen=%u list=%u stage=gena_queued slot=%d seq=%u\n", (unsigned)queuedUs,
         (unsigned)playbackGeneration, (unsigned)playlistId, idx, (unsigned)sequence);
  }
#endif
  ++s.queued;
  s.seq = (s.seq == UINT32_MAX) ? 1 : s.seq + 1; // SEQ=0 只用于订阅初始包。
  return true;   // 表示已排队；真正失败由结果队列回到主循环处理。
}

void ControlPanel::notifyTask(void* arg) {
  ControlPanel* self = static_cast<ControlPanel*>(arg);
  uint32_t failedGeneration[GenaSlotCount]{};
  bool generationFailed[GenaSlotCount]{};
  NotifyJob* job = NULL;
  for (;;) {
    if (xQueueReceive(self->m_notifyQueue, &job, portMAX_DELAY) != pdTRUE) continue;
    const int idx = job->idx;
    if (job->generation != self->m_subGeneration[idx] ||
        (generationFailed[idx] && job->generation == failedGeneration[idx])) {
      delete job;
      continue;
    }

    // One attempt per job. Retry snapshots are paced per subscriber in the main loop.
    WiFiClient c;
    bool sent = false;
#if LOG_LEVEL >= 2
    bool written = false;
    int replyCode = 0;
#endif
    if (WiFi.status() == WL_CONNECTED && c.connect(job->host.c_str(), job->port, 250)) {
      size_t wrote = 0;
      const uint32_t writeStart = millis();
      while (wrote < job->request.length() && millis() - writeStart < 100 &&
             job->generation == self->m_subGeneration[idx]) {
        int count = ::send(c.fd(), job->request.c_str() + wrote,
                           job->request.length() - wrote, MSG_DONTWAIT);
        if (count > 0) wrote += count;
        else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) break;
        else vTaskDelay(pdMS_TO_TICKS(1));
      }
      if (wrote == job->request.length()) {
#if LOG_LEVEL >= 2
        written = true;
        if (idx % GenaServiceCount == 0) {
          LOGD("[TL] us=%u gen=%u list=%u stage=gena_sent slot=%d seq=%u\n", (unsigned)micros(),
               (unsigned)job->playbackGeneration, (unsigned)job->playlistId, idx, (unsigned)job->sequence);
        }
#endif
        String status;
        const uint32_t replyStart = millis();
        while (millis() - replyStart < 150 && status.length() < 96 &&
               job->generation == self->m_subGeneration[idx]) {
          while (c.available() && status.length() < 96) {
            char ch = c.read(); status += ch;
            if (ch == '\n') break;
          }
          if (status.endsWith("\n")) break;
          vTaskDelay(pdMS_TO_TICKS(1));
        }
        int sp = status.indexOf(' ');
        int code = sp >= 0 ? status.substring(sp + 1).toInt() : 0;
#if LOG_LEVEL >= 2
        replyCode = code;
#endif
        sent = code >= 200 && code < 300;
      }
    }
    c.stop();
#if LOG_LEVEL >= 2
    if (idx % GenaServiceCount == 0) {
      LOGD("[TL] us=%u gen=%u list=%u stage=gena_result slot=%d seq=%u written=%u http=%d\n",
           (unsigned)micros(), (unsigned)job->playbackGeneration, (unsigned)job->playlistId, idx,
           (unsigned)job->sequence, (unsigned)written, replyCode);
    }
#endif
    if (job->generation == self->m_subGeneration[idx]) {
      // Do not send later SEQs from the failed generation while recovery is queued.
      generationFailed[idx] = !sent;
      failedGeneration[idx] = job->generation;
      NotifyResult result{idx, job->generation, job->initial, sent};
      xQueueSend(self->m_notifyResults, &result, portMAX_DELAY);
    }
    delete job;
  }
}

void ControlPanel::collectNotifyResults() {
  if (!m_notifyResults) return;
  NotifyResult result;
  while (xQueueReceive(m_notifyResults, &result, 0) == pdTRUE) {
    if (result.generation != m_subGeneration[result.idx]) continue;
    SubState& s = m_sub[result.idx];
    if (!s.active(millis())) continue;
    if (result.sent) {
      if (s.queued) --s.queued;
      s.failures = 0;
      continue;
    }
    // Recover only the failed subscriber. Other phones keep their original SEQ and event order.
    ++m_subGeneration[result.idx];
    s.queued = 0;
    if (result.initial) s.seq = 0;
    if (s.failures < 4) ++s.failures;
    s.retryAt = millis() + (1000u << (s.failures - 1));
    s.needInitial = true;
  }
}

// AVTransport 的 LastChange 事件（控制点据此切下一首）
// ⚠️ 格式必须是 "属性形式"：<InstanceID val="0"><TransportState val="STOPPED"/></InstanceID>
// 原来写成元素文本 <TransportState>STOPPED</TransportState>，严格的 UPnP 解析器
// （Android 的 cling 系）读不到状态 → 收不到 STOPPED → 放完不自动跳下一首。
String ControlPanel::avtLastChangeBody(const char* state) {
  const String& uri = avtCurrentUri();
  const String duration = upnpTime(m_src && !playlistFetchPending() && m_origin != PlaybackOrigin::Radio && !uri.isEmpty()
                                   ? m_src->durationSec() : 0);
  const String mediaDuration = avtTrackCount() > 1 ? upnpTime(0) : duration;
  return genaLastChangeBody("<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\">"
              "<InstanceID val=\"0\">"
              "<TransportState val=\"" + String(state) + "\"/>"
              "<TransportStatus val=\"" + avtTransportStatus() + "\"/>"
              "<TransportPlaySpeed val=\"1\"/>"
              "<AVTransportURI val=\"" + xmlEscape(avtMediaUri()) + "\"/>"
              "<CurrentTrackURI val=\"" + xmlEscape(uri) + "\"/>"
              "<NumberOfTracks val=\"" + String(avtTrackCount()) + "\"/>"
              "<CurrentTrack val=\"" + String(avtTrackNumber()) + "\"/>"
              "<CurrentTrackDuration val=\"" + duration + "\"/>"
              "<CurrentMediaDuration val=\"" + mediaDuration + "\"/>"
              "<NextAVTransportURI val=\"" + xmlEscape(avtNextUri()) + "\"/>"
              "<CurrentTransportActions val=\"" + avtActions() + "\"/>"
              "</InstanceID></Event>");
}

bool ControlPanel::sendEventLastChange(const char* state) {
  LOGD("[TL] us=%u gen=%u list=%u stage=avt_state state=%s\n", (unsigned)micros(),
       (unsigned)(m_src ? m_src->generation() : 0),
       (unsigned)(playlistFetchPending() ? m_playlistFetchGeneration : 0), state);
  const bool ok = hasGenaSubscriber(0) && sendEventService(0, avtLastChangeBody(state));
  return ok;
}

const String& ControlPanel::avtCurrentUri() const {
  static const String empty;
  if (playlistFetchPending()) return m_playlistFetchUri;
  if (m_radioSelected) return hasRadioCast() ? m_lastURI : empty;
  return m_origin == PlaybackOrigin::Radio ? m_phoneURI : m_lastURI;
}

const String& ControlPanel::avtMediaUri() const {
  return !m_radioSelected && !playlistFetchPending() && !m_playlistUri.isEmpty()
      ? m_playlistUri : avtCurrentUri();
}

const String& ControlPanel::avtNextUri() const {
  static const String empty;
  if (playlistFetchPending() || m_radioSelected) return empty;
  if (m_playlist.empty()) return m_nextURI;
  return canStepPlaylist(1) ? m_playlist[m_playlistIndex + 1].uri : empty;
}

size_t ControlPanel::avtTrackCount() const {
  if (avtCurrentUri().isEmpty()) return 0;
  return playlistFetchPending() || m_playlist.empty() ? 1 : m_playlist.size();
}

size_t ControlPanel::avtTrackNumber() const {
  if (avtCurrentUri().isEmpty()) return 0;
  return playlistFetchPending() || m_playlist.empty() ? 1 : m_playlistIndex + 1;
}

bool ControlPanel::sourceOutputActive() const {
  return m_src && m_src->isRunning() && !m_src->connectionPending() &&
         m_src->lastDecodedPcmMs() && (!m_player || (m_player->isPlaying() && m_src->lastOutputPcmMs()));
}

const char* ControlPanel::avtActions() const {
  if (avtCurrentUri().isEmpty()) return "";
  if (hasRadioCast()) return "Play,Stop";
  return m_origin == PlaybackOrigin::Radio ? "Play,Next" : "Play,Pause,Stop,Seek,Next,Previous";
}

const char* ControlPanel::avtState() const {
  if (avtCurrentUri().isEmpty()) return "NO_MEDIA_PRESENT";
  if (playlistFetchPending()) return m_playlistFetchPaused ? "PAUSED_PLAYBACK" : "TRANSITIONING";
  if (hasRadioCast() && m_radioStartPending) return "TRANSITIONING";
  if ((m_origin == PlaybackOrigin::Radio && !hasRadioCast()) || m_userStopped) return "STOPPED";
  const char* state = panelStateLabel();
  if (!strcmp(state, "PAUSED")) return "PAUSED_PLAYBACK";
  if (!strcmp(state, "PLAYING")) return "PLAYING";
  if (!strcmp(state, "BUFFERING") || !m_pendingNext.isEmpty() || m_playlistAdvancePending) return "TRANSITIONING";
  return "STOPPED";
}

const char* ControlPanel::avtTransportStatus() const {
  if (hasRadioCast() && m_radioFailed) return "ERROR_OCCURRED";
  if (m_radioSelected || playlistFetchPending()) return "OK";
  return panelPlaybackRecoveryFailed() ||
      (m_src && m_origin != PlaybackOrigin::Radio && !m_userStopped && m_src->connectionFailed())
      ? "ERROR_OCCURRED" : "OK";
}

void ControlPanel::handleRoot() {
  if (isSetupClient()) {
    m_server.sendHeader("Location", "/wifi", true);
    m_server.send(302);
    return;
  }
  handleLanDeckRoot();
}

void ControlPanel::handlePlay() {
  if (isSetupClient() || playbackBlocked() || !m_src) {
    m_server.send(503, "text/plain", "Player busy");
    return;
  }
  String url = m_server.arg("url");
  if (!url.length()) { m_server.send(400, "text/plain", "no url"); return; }
  LOGD("[PLAY] Web request\n");
  startTrack(url, PlaybackOrigin::Local);
  m_server.sendHeader("Location", "/");
  m_server.send(302, "text/plain", "OK");
}

void ControlPanel::handleStop() {
  if (isSetupClient()) { m_server.send(403); return; }
  stopPlayback();
  m_server.sendHeader("Location", "/");
  m_server.send(302, "text/plain", "OK");
}

// 向所有从机广播 CLR <seq> 并安排 ~500ms 短窗重发（Seek 成功后调用）
void ControlPanel::sendClrAll() {
  if (!m_dist) return;
  int n = m_dist->slaveCount();
  if (n == 0) return;
  m_clrSeq++;
  char msg[20];
  snprintf(msg, sizeof(msg), "CLR %u", (unsigned)m_clrSeq);
  for (int i = 0; i < n; i++)
    m_dist->sendCtrl(m_dist->slaveIP(i), msg);
  m_clrRetries = 4;
  m_clrLastMs = millis();
  LOGD("[CTRL] CLR seq=%u → %d 从机\n", (unsigned)m_clrSeq, n);
}

// 从机控制页：列出所有已注册从机，每台带音量/延迟滑块
void ControlPanel::handleSlaves() {
  if (isSetupClient()) {
    m_server.sendHeader("Location", "/wifi", true);
    m_server.send(302);
    return;
  }
  const int n = m_dist ? m_dist->slaveCount() : 0;
  String h;
  h.reserve(4000);
  LanDeckWebUi::begin(h, "从机控制", LanDeckWebUi::Page::Slaves, false, nullptr, !m_authorizeAdmin,
                      m_name.c_str(), LanDeckWebUi::roleLabel(m_role));
  if (n == 0) {
    h += F("<section><p class='muted'>暂无从机接入</p></section>");
  } else {
    h += F("<div class='actions'><button class='secondary' type='button' onclick='setGroupVolume(0)'>全静音</button>"
           "<button class='secondary' type='button' onclick='setGroupVolume(100)'>恢复满音量</button></div>"
           "<p aria-live='polite' id='slave-feedback'></p>");
  }
  // DistributeUDP is the only Distribute implementation.
  auto* distribution = static_cast<DistributeUDP*>(m_dist);
  for (int i = 0; i < n; i++) {
    const DistributeUDP::SlaveState* state = distribution->slaveState(i);
    const String volume(state ? state->vol : 100);
    const String delay(state ? state->delayMs : 0);
    const String ip = distribution->slaveIP(i).toString();
    const String id(i);
    const bool online = distribution->slaveOnline(i);
    h += "<section><h2>从机 #" + String(i + 1) + "</h2><p class='muted'>" + ip + " · ";
    h += online ? F("<span class='status-ok'>在线</span>") : F("离线");
    if (online && state && state->playing) h += F(" · 播放中");
    h += "</p><form class='slave-controls' method='post' action='/slave/ctl'>"
         "<input type='hidden' name='ip' value='" + ip + "'>"
         "<label for='vol" + id + "'>音量</label><div class='row'>"
         "<input id='vol" + id + "' type='range' name='vol' min='0' max='100' value='" + volume +
         "' oninput='this.nextElementSibling.value=this.value+&quot;%&quot;'>"
         "<output for='vol" + id + "'>" + volume + "%</output></div>"
         "<label>延迟（ms）<input type='number' name='dly' min='0' max='5000' value='" + delay +
         "' required></label><button type='submit'>应用</button></form></section>";
  }
  if (n > 0) h += F(R"JS(<script>
const feedback = document.getElementById('slave-feedback');
const slaveForms = document.querySelectorAll('.slave-controls');
async function sendSlaveParams(form, values) {
  const response = await fetch(form.action, {
    method: 'POST',
    mode: 'same-origin',
    body: new URLSearchParams({ip: form.elements.ip.value, ...values})
  });
  if (response.redirected) {
    window.location.assign(response.url);
    return false;
  }
  if (!response.ok) throw new Error('slave control failed');
  for (const [key, value] of Object.entries(values)) form.elements[key].defaultValue = value;
  return true;
}
for (const form of slaveForms) {
  form.addEventListener('submit', async event => {
    event.preventDefault();
    const values = {};
    for (const key of ['vol', 'dly']) {
      const field = form.elements[key];
      if (field.value !== field.defaultValue) values[key] = field.value;
    }
    if (!Object.keys(values).length) return;
    try {
      if (!await sendSlaveParams(form, values)) return;
      feedback.textContent = '已发送调整';
    } catch {
      feedback.textContent = '调整未能发送，请重试';
    }
  });
}
async function setGroupVolume(volume) {
  let failed = 0;
  for (const form of slaveForms) {
    try {
      if (!await sendSlaveParams(form, {vol: volume})) return;
      const field = form.elements.vol;
      field.value = volume;
      field.nextElementSibling.value = volume + '%';
    } catch {
      failed++;
    }
  }
  feedback.textContent = failed ? '部分调整未能发送，请重试' : '已向所有从机发送音量调整';
}
</script>)JS");
  LanDeckWebUi::end(h);
  m_server.sendHeader("Cache-Control", "no-store");
  m_server.sendHeader("X-Frame-Options", "DENY");
  m_server.send(200, "text/html; charset=utf-8", h);
}

// POST /slave/ctl?ip=x&vol=y&dly=z → 向从机发 VOL/DLY 控制消息
void ControlPanel::handleSlaveCtl() {
  if (isSetupClient()) { m_server.send(403); return; }
  String ipStr = m_server.arg("ip");
  String volStr = m_server.arg("vol");
  String dlyStr = m_server.arg("dly");
  // 无条件先打日志：确认 handler 被调用 + 收到的参数
  LOGD("[CTL] ip=%s vol=%s dly=%s\n",
                ipStr.c_str(), volStr.c_str(), dlyStr.c_str());
  IPAddress ip;
  if (!ip.fromString(ipStr) || !m_dist) {
    m_server.send(400, "text/plain", "bad ip");
    return;
  }
  bool sent = true;
  if (volStr.length() > 0) {
    int v = constrain(volStr.toInt(), 0, 100);
    char msg[16];
    snprintf(msg, sizeof(msg), "VOL %d", v);
    sent = m_dist->sendCtrl(ip, msg);
    LOGD("[WEB] 从机 %s 音量 %d%%\n", ipStr.c_str(), v);
  }
  if (dlyStr.length() > 0) {
    int d = constrain(dlyStr.toInt(), 0, 5000);
    char msg[16];
    snprintf(msg, sizeof(msg), "DLY %d", d);
    sent = m_dist->sendCtrl(ip, msg) && sent;
    LOGD("[WEB] 从机 %s 延迟 %dms\n", ipStr.c_str(), d);
  }
  m_server.send(sent ? 200 : 502, "text/plain", sent ? "OK" : "send failed");
}

void ControlPanel::handleDesc() {
  // buf 必须够大！三服务描述约 1200B，600 会被截断 → XML 非法 → DLNA 失败
  char buf[2048];
  const String escapedName = xmlEscape(m_name);
  snprintf(buf, sizeof(buf), g_descTmpl, escapedName.c_str(), m_udn.c_str());
  m_server.send(200, "text/xml; charset=utf-8", buf);
}

// 标准 AVTransport SCPD（含 DLNA 需要的核心动作）
static const char SCPD_AVT[] PROGMEM =
  "<?xml version=\"1.0\"?>"
  "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
  "<specVersion><major>1</major><minor>0</minor></specVersion>"
  "<actionList>"
  "<action><name>SetAVTransportURI</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
  "<argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>Play</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>Stop</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>Pause</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetTransportInfo</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>"
  "<argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>"
  "<argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetMediaInfo</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>NrTracks</name><direction>out</direction><relatedStateVariable>NumberOfTracks</relatedStateVariable></argument>"
  "<argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentMediaDuration</relatedStateVariable></argument>"
  "<argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
  "<argument><name>CurrentURIMetaData</name><direction>out</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
  "<argument><name>NextURI</name><direction>out</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>"
  "<argument><name>NextURIMetaData</name><direction>out</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>"
  "<argument><name>PlayMedium</name><direction>out</direction><relatedStateVariable>PlaybackStorageMedium</relatedStateVariable></argument>"
  "<argument><name>RecordMedium</name><direction>out</direction><relatedStateVariable>RecordStorageMedium</relatedStateVariable></argument>"
  "<argument><name>WriteStatus</name><direction>out</direction><relatedStateVariable>RecordMediumWriteStatus</relatedStateVariable></argument>"
  "</argumentList></action>"
  // Optional AVTransport:1 action for supplying the next URI.
  "<action><name>SetNextAVTransportURI</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>NextURI</name><direction>in</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>"
  "<argument><name>NextURIMetaData</name><direction>in</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>Seek</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Unit</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekMode</relatedStateVariable></argument>"
  "<argument><name>Target</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekTarget</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetPositionInfo</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>"
  "<argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
  "<argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>"
  "<argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>"
  "<argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>"
  "<argument><name>AbsTime</name><direction>out</direction><relatedStateVariable>AbsoluteTimePosition</relatedStateVariable></argument>"
  "<argument><name>RelCount</name><direction>out</direction><relatedStateVariable>RelativeCounterPosition</relatedStateVariable></argument>"
  "<argument><name>AbsCount</name><direction>out</direction><relatedStateVariable>AbsoluteCounterPosition</relatedStateVariable></argument>"
  "</argumentList></action>"
  // 控制点通过这些动作查询设备能力并控制播放。
  // GetCurrentTransportActions 尤其关键：网易云靠它判断"这个设备能不能拖动进度条"，
  // 缺了以后进度条是灰的/拖了回弹 —— 也就是"跳转不可控"。
  "<action><name>GetCurrentTransportActions</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Actions</name><direction>out</direction><relatedStateVariable>CurrentTransportActions</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetDeviceCapabilities</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>PlayMedia</name><direction>out</direction><relatedStateVariable>PossiblePlaybackStorageMedia</relatedStateVariable></argument>"
  "<argument><name>RecMedia</name><direction>out</direction><relatedStateVariable>PossibleRecordStorageMedia</relatedStateVariable></argument>"
  "<argument><name>RecQualityModes</name><direction>out</direction><relatedStateVariable>PossibleRecordQualityModes</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetTransportSettings</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>PlayMode</name><direction>out</direction><relatedStateVariable>CurrentPlayMode</relatedStateVariable></argument>"
  "<argument><name>RecQualityMode</name><direction>out</direction><relatedStateVariable>CurrentRecordQualityMode</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>SetPlayMode</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>NewPlayMode</name><direction>in</direction><relatedStateVariable>CurrentPlayMode</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>Next</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>Previous</name>"
  "<argumentList><argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "</argumentList></action>"
  "</actionList>"
  "<serviceStateTable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType>"
  // TRANSITIONING 是 AVTransport 规范内的状态：切歌建连期间如实上报，避免控制点误判播完
  "<allowedValueList><allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue>"
  "<allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>TRANSITIONING</allowedValue>"
  "<allowedValue>NO_MEDIA_PRESENT</allowedValue></allowedValueList></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>TransportStatus</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>NumberOfTracks</name><dataType>ui4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentMediaDuration</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>PlaybackStorageMedium</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>RecordStorageMedium</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>RecordMediumWriteStatus</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekMode</name><dataType>string</dataType>"
  "<allowedValueList><allowedValue>ABS_TIME</allowedValue><allowedValue>REL_TIME</allowedValue></allowedValueList></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekTarget</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>"
  // 新增动作要用到的状态变量（缺了 SCPD 不合法，控制点会整份丢弃）
  "<stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentTransportActions</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentPlayMode</name><dataType>string</dataType>"
  "<allowedValueList><allowedValue>NORMAL</allowedValue></allowedValueList></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>CurrentRecordQualityMode</name><dataType>string</dataType>"
  "<allowedValueList><allowedValue>NOT_IMPLEMENTED</allowedValue></allowedValueList></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>PossiblePlaybackStorageMedia</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>PossibleRecordStorageMedia</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>PossibleRecordQualityModes</name><dataType>string</dataType></stateVariable>"
  "</serviceStateTable></scpd>";

// ConnectionManager SCPD：含 GetProtocolInfo —— 控制点据此判断渲染器能播什么，缺失=不可用
static const char SCPD_CM[] PROGMEM =
  "<?xml version=\"1.0\"?>"
  "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
  "<specVersion><major>1</major><minor>0</minor></specVersion>"
  "<actionList>"
  "<action><name>GetProtocolInfo</name>"
  "<argumentList>"
  "<argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>"
  "<argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetCurrentConnectionIDs</name>"
  "<argumentList><argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>GetCurrentConnectionInfo</name>"
  "<argumentList>"
  "<argument><name>ConnectionID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>"
  "<argument><name>RcsID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_RcsID</relatedStateVariable></argument>"
  "<argument><name>AVTransportID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_AVTransportID</relatedStateVariable></argument>"
  "<argument><name>ProtocolInfo</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ProtocolInfo</relatedStateVariable></argument>"
  "<argument><name>PeerConnectionManager</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionManager</relatedStateVariable></argument>"
  "<argument><name>PeerConnectionID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>"
  "<argument><name>Direction</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Direction</relatedStateVariable></argument>"
  "<argument><name>Status</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionStatus</relatedStateVariable></argument>"
  "</argumentList></action>"
  "</actionList>"
  "<serviceStateTable>"
  "<stateVariable sendEvents=\"yes\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"yes\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"yes\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_RcsID</name><dataType>i4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_AVTransportID</name><dataType>i4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ProtocolInfo</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionManager</name><dataType>string</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Direction</name><dataType>string</dataType><allowedValueList>"
  "<allowedValue>Input</allowedValue><allowedValue>Output</allowedValue></allowedValueList></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionStatus</name><dataType>string</dataType><allowedValueList>"
  "<allowedValue>OK</allowedValue><allowedValue>ContentFormatMismatch</allowedValue><allowedValue>InsufficientBandwidth</allowedValue>"
  "<allowedValue>UnreliableChannel</allowedValue><allowedValue>Unknown</allowedValue></allowedValueList></stateVariable>"
  "</serviceStateTable></scpd>";

// RenderingControl SCPD：音量（BubbleUPnP 拉到渲染器后会立即查音量）
static const char SCPD_RC[] PROGMEM =
  "<?xml version=\"1.0\"?>"
  "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
  "<specVersion><major>1</major><minor>0</minor></specVersion>"
  "<actionList>"
  "<action><name>GetVolume</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
  "<argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>SetVolume</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
  "<argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
  "</argumentList></action>"
  // P3：静音。缺了 SetMute，控制点会落到未知动作分支 → 判定设备出错
  "<action><name>GetMute</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
  "<argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
  "</argumentList></action>"
  "<action><name>SetMute</name>"
  "<argumentList>"
  "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
  "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
  "<argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
  "</argumentList></action>"
  "</actionList>"
  "<serviceStateTable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType><allowedValueList><allowedValue>Master</allowedValue></allowedValueList></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum></allowedValueRange></stateVariable>"
  "<stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>"
  "<stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>"
  "</serviceStateTable></scpd>";

// UPnP 时长格式: H:MM:SS（位置同步/时长上报用）
static String upnpTime(uint32_t sec) {
  char t[16];
  snprintf(t, sizeof(t), "%u:%02u:%02u",
           (unsigned)(sec / 3600), (unsigned)((sec / 60) % 60), (unsigned)(sec % 60));
  return String(t);
}

// 转义设备名、SOAP 文本和 GENA 属性中的 XML 保留字符。
static String xmlEscape(const String& s) {
  String o = s;
  o.replace("&", "&amp;");
  o.replace("<", "&lt;");
  o.replace(">", "&gt;");
  o.replace("\"", "&quot;");
  o.replace("'", "&apos;");
  return o;
}

// 解析 UPnP Seek Target: "H:MM:SS"（兼容 "MM:SS"）。失败返回 false
static bool parseHMS(const String& s, uint32_t& secOut) {
  int c1 = s.indexOf(':');
  if (c1 < 0) return false;
  int c2 = s.indexOf(':', c1 + 1);
  if (c2 < 0) {   // MM:SS
    secOut = (uint32_t)s.substring(0, c1).toInt() * 60
           + (uint32_t)s.substring(c1 + 1).toInt();
    return true;
  }
  secOut = (uint32_t)s.substring(0, c1).toInt() * 3600
         + (uint32_t)s.substring(c1 + 1, c2).toInt() * 60
         + (uint32_t)s.substring(c2 + 1).toInt();
  return true;
}

// 回 UPnP 错误（AVTransport: 710=Seek mode not supported, 711=Illegal seek target）
static void sendSoapFault(WebServer& srv, int code, const char* desc) {
  String resp =
    "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><s:Fault>"
    "<faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
    "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>" + String(code) +
    "</errorCode><errorDescription>" + desc + "</errorDescription></UPnPError>"
    "</detail></s:Fault></s:Body></s:Envelope>";
  srv.send(500, "text/xml; charset=utf-8", resp);
  LOGD("[AVT] UPnP Fault %d %s\n", code, desc);
}

void ControlPanel::handleSCPD() {  const char* xml = NULL;
  int which = -1;
  if (m_server.uri().indexOf("AVTransport") != -1) { xml = SCPD_AVT; which = 0; }
  else if (m_server.uri().indexOf("ConnectionManager") != -1) { xml = SCPD_CM; which = 1; }
  else if (m_server.uri().indexOf("RenderingControl") != -1) { xml = SCPD_RC; which = 2; }
  if (!xml) { m_server.send(404, "text/plain", "no scpd"); return; }
  // ⚠️ 缓冲必须容下最长的一份 SCPD。2026-10-19 实测 SCPD_AVT = 7339B；后又补了
  // GetCurrentTransportActions / GetDeviceCapabilities / SetPlayMode / Next / Previous
  // 五个动作与对应状态变量（约 +1.4KB）→ 现在约 8.7KB。原 6800 会截断 → XML 非法 →
  // 控制点读不到动作表 → 设备可见但推流/拖动全废。取 12288 留足余量。
  static char buf[12288];
  // 控制点会反复取同一份 SCPD（一次投屏能取几十次），只在换服务时重建
  static int lastWhich = -1;
  if (which != lastWhich) {
    int n = snprintf_P(buf, sizeof(buf), xml);
    if (n >= (int)sizeof(buf))
      LOGW("[SCPD] 超长截断（truncated）%d>=%u，需加大缓冲!\n", n, (unsigned)sizeof(buf));
    else
      lastWhich = which;
  }
  m_server.send(200, "text/xml; charset=utf-8", buf);
}

static String soapAction(WebServer& srv, const String& body, SoapRequest::Element* action = nullptr) {
  SoapRequest::Element node;
  if (!SoapRequest::action(body, node)) return {};
  const String name = body.substring(node.localStart, node.nameEnd);
  String header = srv.header("SOAPACTION");
  header.trim();
  if (!header.isEmpty()) {
    if (header.startsWith("\"") && header.endsWith("\"")) {
      header = header.substring(1, header.length() - 1);
    }
    const int separator = header.indexOf('#');
    if (separator < 0 || header.substring(separator + 1) != name) return {};
  }
  if (action) *action = node;
  return name;
}

static bool normalizeMediaUri(String& url) {
  const int schemeEnd = url.indexOf("://");
  if (schemeEnd < 0) return false;
  const String scheme = url.substring(0, schemeEnd);
  if (!scheme.equalsIgnoreCase("http") && !scheme.equalsIgnoreCase("https")) return false;
  const unsigned host = schemeEnd + 3;
  if (host == url.length() || url[host] == '/' || url[host] == '?' || url[host] == '#') return false;
  bool authority = true;
  for (unsigned i = host; i < url.length(); ++i) {
    const unsigned char c = url[i];
    if (c == '/' || c == '?' || c == '#') authority = false;
    if (c < 0x20 || c == 0x7f || (authority && c == ' ')) return false;
  }
  if (scheme != "http" && scheme != "https") {
    url = String(schemeEnd == 4 ? "http" : "https") + url.substring(schemeEnd);
  }
  return true;
}

void ControlPanel::clearCastHandover() {
  m_castOwner = IPAddress();
  for (auto& peer : m_retiredCastPeers) peer = {};
}

void ControlPanel::recordCastController(const IPAddress& address) {
  if (address == IPAddress()) {
    clearCastHandover();
    return;
  }
  if (address == m_castOwner) return;
  if (m_castOwner != IPAddress()) {
    // Drop the reclaiming peer if already present, or the oldest retired peer.
    size_t index = 0;
    while (index + 1 < RetiredCastPeerCount && m_retiredCastPeers[index].address != address) ++index;
    for (; index > 0; --index) m_retiredCastPeers[index] = m_retiredCastPeers[index - 1];
    m_retiredCastPeers[0] = {m_castOwner, esp_timer_get_time()};
  }
  m_castOwner = address;
}

bool ControlPanel::isRetiredCastController(const IPAddress& address) const {
  if (m_origin != PlaybackOrigin::Phone || m_radioSelected ||
      address == IPAddress() || address == m_castOwner) return false;
  constexpr int64_t CastHandoverUs = 4 * 1000 * 1000;
  const int64_t now = esp_timer_get_time();
  for (const auto& peer : m_retiredCastPeers) {
    if (peer.address == address) return now - peer.retiredAtUs < CastHandoverUs;
  }
  return false;
}

void ControlPanel::handleAVTransport() {
#if LOG_LEVEL >= 2
  const uint32_t rxUs = micros();
#endif
  const String b = m_server.arg("plain");
  const bool showingRadio = m_radioSelected || m_origin == PlaybackOrigin::Radio;
  const bool loadingPlaylist = playlistFetchPending();
  SoapRequest::Element action;
  const String act = soapAction(m_server, b, &action);
#if LOG_LEVEL >= 2
  const auto previousGeneration = m_src ? m_src->generation() : 0;
  const auto previousPlaylist = loadingPlaylist ? m_playlistFetchGeneration : 0;
  const bool traceCommand = act == "SetAVTransportURI" || act == "SetNextAVTransportURI" || act == "Play" ||
                            act == "Pause" || act == "Stop" || act == "Next" || act == "Previous" || act == "Seek";
  const int query = act == "GetTransportInfo" ? 0 : act == "GetPositionInfo" ? 1 : act == "GetMediaInfo" ? 2 : -1;
  const char* replyState = "-";
  uint32_t replyPosition = 0;
  uint32_t replyDuration = 0;
  const auto traceReply = [&](uint32_t sendUs, int fault) {
    if (!traceCommand && query < 0) return;
    const uint32_t doneUs = micros();
    const auto generation = m_src ? m_src->generation() : 0;
    const auto playlist = playlistFetchPending() ? m_playlistFetchGeneration : 0;
    if (query >= 0) {
      auto& sample = m_avQuerySamples[query];
      if (sample.state && sample.generation == generation && sample.playlistId == playlist &&
          !strcmp(sample.state, replyState) && doneUs - sample.atUs < 1000000) return;
      sample = {doneUs, generation, playlist, replyState};
    }
    LOGD("[TL] us=%u gen=%u list=%u stage=soap_reply op=%s rx_us=%u send_us=%u prev_gen=%u prev_list=%u "
         "fault=%d state=%s pos=%u dur=%u\n", (unsigned)doneUs, (unsigned)generation, (unsigned)playlist,
         act.c_str(), (unsigned)rxUs, (unsigned)sendUs, (unsigned)previousGeneration, (unsigned)previousPlaylist,
         fault, replyState, (unsigned)replyPosition, (unsigned)replyDuration);
  };
#endif
  const auto replyFault = [&](int code, const char* description) {
#if LOG_LEVEL >= 2
    const uint32_t sendUs = micros();
#endif
    sendSoapFault(m_server, code, description);
#if LOG_LEVEL >= 2
    traceReply(sendUs, code);
#endif
  };
  if (act.isEmpty()) {
    replyFault(401, "Invalid Action");
    return;
  }
  if (playbackBlocked() && (act == "SetAVTransportURI" || act == "SetNextAVTransportURI" ||
      act == "Play" || (act == "Pause" && !canPauseWhileOffline()) ||
      act == "Seek" || act == "Next" || act == "Previous")) {
    replyFault(701, "Transition not available");
    return;
  }
  // InstanceID 0 is shared. A pending playlist belongs to the peer which supplied its URI.
  // Other peers may query state or take over by supplying a nonempty URI.
  const IPAddress controller = m_server.client().remoteIP();
  const bool retired = !(loadingPlaylist && controller == m_playlistFetchController) &&
                       isRetiredCastController(controller);
  const bool foreignPlaylist = loadingPlaylist && controller != m_playlistFetchController;
  if ((retired || foreignPlaylist) && (act == "SetNextAVTransportURI" || act == "Play" || act == "Pause" ||
                  act == "Stop" || act == "Seek" || act == "Next" || act == "Previous")) {
    replyFault(701, "Transition not available");
    return;
  }
  // Commit the new URI and position now. Only release the HTTP open after the SOAP reply.
  const bool mayOpenTrack = act == "SetAVTransportURI" || act == "Play" || act == "Next" || act == "Previous";
  struct DeferredOpen {
    Source* source;
    ~DeferredOpen() { if (source) source->setOpenDeferred(false); }
  } deferredOpen{mayOpenTrack ? m_src : nullptr};
  if (deferredOpen.source) deferredOpen.source->setOpenDeferred(true);

  String body = "";
  const char* eventAfterReply = nullptr;

  if (!loadingPlaylist && m_radioSelected && (act == "SetNextAVTransportURI" || act == "Play" || act == "Pause" ||
                          act == "Stop" || act == "Next" || act == "Previous")) {
    if (hasRadioCast() && controller == m_radioCastOwner) {
      if (act == "Stop" || act == "Pause") {
        m_radioStartPending = false;
        stopPlayback();
        sendEventLastChange("STOPPED");
      } else if (act == "Play" && m_userStopped && !m_radioStartPending) {
        requestRadioPlayback();
        m_radioCastOwner = controller;
        sendEventLastChange("TRANSITIONING");
      }
    }
  } else if (act == "SetAVTransportURI" || act == "SetNextAVTransportURI") {
    const bool next = act == "SetNextAVTransportURI";
    String url;
    if (!SoapRequest::argument(b, action, next ? "NextURI" : "CurrentURI", url)) {
      replyFault(402, "Invalid Args");
      return;
    }
    url.trim();
    if (!url.isEmpty() && (!normalizeMediaUri(url) || (m_src && !m_src->canPlay(url.c_str())))) {
      replyFault(402, "Invalid Args");
      return;
    }
    if (next) {
      if (url.isEmpty() && !loadingPlaylist) m_pendingNext = "";
      setNextTrackUri(url);
    } else if (url.isEmpty()) {
      if (retired || foreignPlaylist) {
        replyFault(701, "Transition not available");
        return;
      }
      // An empty URI is a clear for the active cast or pending owner. While the
      // panel owns playback, keep the cached phone track available for the panel.
      if (!m_radioSelected || loadingPlaylist) {
        cancelPlaylistFetch();
        clearPlaylist();
        clearCastHandover();
        m_phoneURI = "";
        m_nextURI = "";
        m_pendingNext = "";
        if (!showingRadio) {
          stopPlayback();
          m_lastURI = "";
          m_previousURI = "";
          m_currentWasPlayed = m_lastRunning = m_durationPending = false;
          m_seekSuppressUntil = m_falseSince = m_stopRetryUntil = 0;
          m_stopSent = true;
        }
        sendEventLastChange(avtState());
      }
    } else if (!startSomaFmCast(url, controller) &&
               !(m_src && MusicPlaylist::isM3uUri(url) && beginPlaylistFetch(url, controller))) {
      String previousNext = std::move(m_nextURI);
      m_nextURI = "";
      if (!startTrack(url, PlaybackOrigin::Phone)) {
        m_nextURI = std::move(previousNext);
        replyFault(501, "Action Failed");
        return;
      }
      recordCastController(controller);
    }
  } else if (act == "GetTransportInfo") {
    // 暂停态优先：pauseResume() 让 audioI2S isRunning=false，必须区分"暂停"与"停止"。
    // 切歌过渡窗内未起播要报 TRANSITIONING：报 STOPPED 会让控制点误判"播完"去推下一首。
    const char* state = avtState();
#if LOG_LEVEL >= 2
    replyState = state;
#endif
    body = String("<CurrentTransportState>") + state + "</CurrentTransportState>"
           "<CurrentTransportStatus>" + avtTransportStatus() + "</CurrentTransportStatus>"
           "<CurrentSpeed>1</CurrentSpeed>";
  } else if (act == "GetMediaInfo") {
    const bool hasTrack = !avtCurrentUri().isEmpty();
    const size_t trackCount = avtTrackCount();
    const uint32_t dur = m_src && trackCount == 1 && !showingRadio && !loadingPlaylist ? m_src->durationSec() : 0;
#if LOG_LEVEL >= 2
    replyDuration = dur;
#endif
    body = "<NrTracks>" + String(trackCount) + "</NrTracks><MediaDuration>" + upnpTime(dur) + "</MediaDuration>"
           "<CurrentURI>" + xmlEscape(avtMediaUri()) + "</CurrentURI>"
           "<CurrentURIMetaData></CurrentURIMetaData>"
           "<NextURI>" + xmlEscape(avtNextUri()) + "</NextURI>"
           "<NextURIMetaData></NextURIMetaData>"
           "<PlayMedium>" + (hasTrack ? "NETWORK" : "NONE") + "</PlayMedium>"
           "<RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
           "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>";
  } else if (act == "GetTransportSettings") {
    body = "<PlayMode>NORMAL</PlayMode><RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>";
  } else if (act == "Play") {
    LOGD("[AVT] Play\n");
    if (loadingPlaylist) {
      if (m_playlistFetchPaused) resumePlayback();
    } else if (showingRadio) {
      replayCurrentTrack();
    } else if (m_paused) {
      resumePlayback();                // 暂停 → 恢复（与 API 同一套）
    } else if (m_src && m_pendingNext.isEmpty() && !m_playlistAdvancePending && !panelPlaybackRecovering() &&
               !m_src->isRunning() && m_lastURI.length() &&
               (m_playlist.empty() || m_userStopped || !m_transitionUntil ||
                static_cast<int32_t>(millis() - m_transitionUntil) >= 0)) {
      // UPnP 规范：STOPPED 状态下 Play 应回到 CurrentURI 重播（有些控制点的
      // "继续播放"就是发 Play 而不是重新 SetAVTransportURI）
      LOGD("[AVT] Play（从 CurrentURI 重播）\n");
      replayCurrentTrack();
    }
    // 未暂停的 Play（新歌 SetAVTransportURI 后）：connecttohost 已自动开播，无需动作
  } else if (act == "Pause") {
    // P6：去掉 isRunning 条件——建连/攒水阶段也要能暂停（原来这时点暂停会被忽略，
    // 控制点以为已暂停、设备却在下一秒自己响）。只要设过曲目就把暂停标志立起来。
    if (loadingPlaylist || (!showingRadio && !m_paused && m_lastURI.length())) {
      pausePlayback();
      LOGD("[AVT] Pause → 暂停\n");
    } else {
      LOGD("[AVT] Pause (无可暂停的播放)\n");
    }
  } else if (act == "Stop") {
    LOGD("[AVT] Stop\n");
    if (showingRadio) {
      cancelPlaylistFetch();
      if (loadingPlaylist) sendEventLastChange(avtState());
    } else {
      if (m_origin == PlaybackOrigin::Phone && !m_userStopped && !m_stopSent && !m_lastURI.isEmpty())
        eventAfterReply = "STOPPED";
      stopPlayback();
    }
  } else if (act == "GetPositionInfo") {
    // The control point chooses its GetPositionInfo polling interval.
    const bool hasTrack = !avtCurrentUri().isEmpty();
    const uint32_t pos = m_src && hasTrack && !showingRadio && !loadingPlaylist ? m_src->positionSec() : 0;
    const uint32_t dur = m_src && hasTrack && !showingRadio && !loadingPlaylist ? m_src->durationSec() : 0;
#if LOG_LEVEL >= 2
    replyState = avtState();
    replyPosition = pos;
    replyDuration = dur;
#endif
    body = "<Track>" + String(avtTrackNumber()) + "</Track><TrackDuration>" + upnpTime(dur) + "</TrackDuration>"
           "<TrackMetaData></TrackMetaData><TrackURI>" + xmlEscape(avtCurrentUri()) + "</TrackURI>"
           "<RelTime>" + upnpTime(pos) + "</RelTime><AbsTime>" + upnpTime(pos) + "</AbsTime>"
           "<RelCount>0</RelCount><AbsCount>0</AbsCount>";
  } else if (act == "Seek") {
    // DLNA 拖进度条 → 真跳转（仅 mp3 webfile）。失败按 UPnP 规范回 Fault，不静默吞掉
    if (!m_src || showingRadio || loadingPlaylist || panelPlaybackRecovering()) {
      replyFault(710, "Seek mode not supported"); return;
    }
    String unit;
    if (!SoapRequest::argument(b, action, "Unit", unit)) {
      replyFault(402, "Invalid Args"); return;
    }
    unit.trim();
    if (unit != "ABS_TIME" && unit != "REL_TIME") {
      replyFault(710, "Seek mode not supported"); return;
    }
    uint32_t dur = m_src->durationSec();
    if (dur == 0) {   // 直播流/时长未知：不支持 Seek
      replyFault(710, "Seek mode not supported"); return;
    }
    String position;
    if (!SoapRequest::argument(b, action, "Target", position)) {
      replyFault(402, "Invalid Args"); return;
    }
    position.trim();
    uint32_t target = 0;
    if (!parseHMS(position, target)) {
      replyFault(711, "Illegal seek target"); return;
    }
    // REL_TIME 相对的是本曲开头，不是当前位置；加当前进度会让拖回 0:00 仍接着播。
    // 当前只播放单曲，ABS_TIME 与 REL_TIME 都直接使用解析出的目标秒数。
    if (target > dur) target = dur;   // 夹到末尾，避免超界请求
    // ⚠️ 暂停态不要自动解除暂停：UPnP 规范里 Seek 只改位置，暂停状态保持。
    // 原来先 sendAllSlaves("PLY") + m_paused=false，控制点若紧接着发 Play 就会
    // 变成"跳转后再从头播"的观感；而且这一步让"暂停中拖进度条"直接失控。
    bool wasPaused = m_paused;
    const bool notifySeek = m_origin == PlaybackOrigin::Phone && !wasPaused &&
                            std::strcmp(avtState(), "TRANSITIONING") != 0;
    if (!m_src->seek(target)) {
      replyFault(710, "Seek mode not supported"); return;   // 如非 mp3/库判定不可续传
    }
    m_castRadioPending = false;
    sendClrAll();  // 丢弃跳转前的从机缓冲。CLR 保持暂停标记。
    if (wasPaused) {
      // 暂停中 Seek：位置改了、缓冲清了，仍保持暂停；控制点发 Play 才继续
      m_pauseNotified = false;
      LOGD("[AVT] Seek → %us（暂停中，保持暂停）\n", (unsigned)target);
    } else {
      // Seek(Range 续传) 会让 isRunning 短暂 false，正常抑制 2s 内的 STOPPED 误报。
      // 但 seek 到接近末尾（剩余 ≤5s）：续传后立即 EOF，"播完 STOPPED" 必须能发出
      // （否则网易云收不到事件 → 不跳下一首）→ 不设抑制窗。
      if (dur - target > 5) {
        m_seekSuppressUntil = millis() + 2000;
      } else {
        m_seekSuppressUntil = 0;
        m_stopSent = false;
      }
      LOGD("[AVT] Seek → %us\n", (unsigned)target);
      if (m_origin == PlaybackOrigin::Phone) {
        m_lastRunning = false;
        m_falseSince = millis();
        m_stopSent = false;
        if (notifySeek) eventAfterReply = "TRANSITIONING";
      }
    }
  } else if (act == "GetCurrentTransportActions") {
    // 网易云/部分控制点靠这个决定"进度条能不能拖"：不实现或回空 → 拖动被禁用
    body = String("<Actions>") + avtActions() + "</Actions>";
  } else if (act == "GetDeviceCapabilities") {
    body = "<PlayMedia>NETWORK,NONE</PlayMedia><RecMedia>NOT_IMPLEMENTED</RecMedia>"
           "<RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>";
  } else if (act == "SetPlayMode") {
    body = "";     // 只支持 NORMAL（单曲模式）；连播由控制点自己发 URI
  } else if (act == "Next") {
    // SetNextAVTransportURI stores the URI. Opening the stream starts when advancing.
    if (queueNextTrack(true) && (m_pendingNext.isEmpty() || startQueuedNextTrack())) {
      LOGD("[AVT] Next → 预载的下一首\n");
    } else {
      LOGD("[AVT] Next（无预载，等控制点发 URI）\n");
    }
  } else if (act == "Previous") {
    if ((!m_playlist.empty() || (m_origin == PlaybackOrigin::Phone && m_previousOrigin == PlaybackOrigin::Phone &&
         m_previousCastOwner == m_castOwner)) && playPreviousTrack()) {
      LOGD("[AVT] Previous → 上一首\n");
    } else {
      LOGD("[AVT] Previous（无上一首记录，等控制点发 URI）\n");
    }
  } else {
    // 取证：识别控制点发来的未实现动作。响应名沿用真实动作名（act）——
    // 原来一律回 SetAVTransportURIResponse，动作名对不上会被控制点判定设备出错，
    // 后续命令（SetAVTransportURI/Play/Seek）就被它自己停掉了。
    LOGD("[AVT] Unhandled action\n");
  }

  String ns = "urn:schemas-upnp-org:service:AVTransport:1";
  String resp = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + act + "Response xmlns:u=\"" + ns + "\">" + body + "</u:" + act + "Response></s:Body></s:Envelope>";
#if LOG_LEVEL >= 2
  const uint32_t sendUs = micros();
#endif
  m_server.send(200, "text/xml; charset=utf-8", resp);
#if LOG_LEVEL >= 2
  traceReply(sendUs, 0);
#endif
  if (eventAfterReply && sendEventLastChange(eventAfterReply) && act == "Stop") m_stopSent = true;
}

// ============ ConnectionManager SOAP（GetProtocolInfo 等） ============
void ControlPanel::handleCM() {
  String b = m_server.arg("plain");
  String ns = "urn:schemas-upnp-org:service:ConnectionManager:1";
  String act = soapAction(m_server, b);   // P5：精确动作名
  if (!act.length()) act = "GetProtocolInfo";
  String body;
  if (act == "GetProtocolInfo") {
    body = String("<Source></Source><Sink>") + SinkProtocols + "</Sink>";
  } else if (act == "GetCurrentConnectionInfo") {
    body = "<RcsID>0</RcsID><AVTransportID>0</AVTransportID>"
           "<ProtocolInfo>http-get:*:audio/mpeg:*</ProtocolInfo>"
           "<PeerConnectionManager></PeerConnectionManager><PeerConnectionID>-1</PeerConnectionID>"
           "<Direction>Input</Direction><Status>OK</Status>";
  } else if (act == "GetCurrentConnectionIDs") {
    body = "<ConnectionIDs>0</ConnectionIDs>";
  } else {
    body = "";   // 未实现动作：回真实动作名的空响应（与 AVT 兜底一致）
    LOGD("[CM] 未实现动作（unhandled action）: %s\n", act.c_str());
  }
  String resp = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + act + "Response xmlns:u=\"" + ns + "\">" + body + "</u:" + act + "Response></s:Body></s:Envelope>";
  m_server.send(200, "text/xml; charset=utf-8", resp);
  LOGD("[CM] %s\n", act.c_str());
}

// ============ RenderingControl SOAP（音量 0-100 + 静音；P3 统一入口，P5 精确动作名） ============
void ControlPanel::handleRC() {
  String b = m_server.arg("plain");
  String ns = "urn:schemas-upnp-org:service:RenderingControl:1";
  SoapRequest::Element action;
  String act = soapAction(m_server, b, &action);
  if (!act.length()) act = "GetVolume";
  String body;
  if (act == "SetVolume") {
    String value;
    if (!SoapRequest::argument(b, action, "DesiredVolume", value)) {
      sendSoapFault(m_server, 402, "Invalid Args"); return;
    }
    value.trim();
    if (!value.length() || value.length() > 3) {
      sendSoapFault(m_server, 402, "Invalid Args"); return;
    }
    for (unsigned i = 0; i < value.length(); ++i) {
      if (value[i] < '0' || value[i] > '9') {
        sendSoapFault(m_server, 402, "Invalid Args"); return;
      }
    }
    const int volume = value.toInt();
    if (volume > 100) {
      sendSoapFault(m_server, 402, "Invalid Args"); return;
    }
    setVolumePct(volume, true);
  } else if (act == "SetMute") {
    String value;
    if (!SoapRequest::argument(b, action, "DesiredMute", value)) {
      sendSoapFault(m_server, 402, "Invalid Args"); return;
    }
    value.trim();
    const bool on = value == "1" || value.equalsIgnoreCase("true") || value.equalsIgnoreCase("yes");
    const bool off = value == "0" || value.equalsIgnoreCase("false") || value.equalsIgnoreCase("no");
    if (!on && !off) {
      sendSoapFault(m_server, 402, "Invalid Args"); return;
    }
    setMuteState(on);
  } else if (act == "GetMute") {
    body = "<CurrentMute>" + String(muted() ? 1 : 0) + "</CurrentMute>";
  } else if (act == "GetVolume") {
    body = "<CurrentVolume>" + String(panelVolumePct()) + "</CurrentVolume>";
  } else {
    // 未知动作：回真实动作名的空响应（和 AVT 兜底一致），控制点不会判定设备出错
    LOGD("[RC] 未实现动作（unhandled action）: %s\n", act.c_str());
  }
  String resp = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + act + "Response xmlns:u=\"" + ns + "\">" + body + "</u:" + act + "Response></s:Body></s:Envelope>";
  m_server.send(200, "text/xml; charset=utf-8", resp);
}

// ============ GENA 事件订阅 ============
// 应答 SUBSCRIBE/UNSUBSCRIBE（eventSubURL）并记录订阅者 callback——
// 播完/停止时向其发 LastChange(STOPPED)，控制点据此自动切下一首。
void ControlPanel::handleEvent() {
  const int service = subIdxFromUri(m_server.uri());
  const bool subscribing = m_server.method() == HTTP_SUBSCRIBE;
  const String sid = m_server.header("SID");
  const uint32_t now = millis();
  expireGenaSubscriptions(now);
  String callback;
  int idx = -1;
  if (sid.isEmpty() && subscribing) {
    callback = m_server.header("CALLBACK");
    callback.trim();
    if (callback.startsWith("<")) {
      const int end = callback.indexOf('>');
      callback = end > 1 ? callback.substring(1, end) : String();
    }
    bool valid = callback.startsWith("http://") && callback.length() > 7 && callback.length() <= 512 &&
                 callback[7] != '/' && callback[7] != ':';
    for (size_t i = 7; valid && i < callback.length(); ++i) {
      const unsigned char ch = callback[i];
      valid = ch > ' ' && ch != 127 && ch != '<' && ch != '>';
    }
    if (!valid) {
      m_server.send(412, "text/plain", "");
      return;
    }
    int freeSlot = -1, stalledSlot = -1;
    for (int i = service; i < GenaSlotCount; i += GenaServiceCount) {
      const SubState& s = m_sub[i];
      if (s.ok() && s.callback == callback) { idx = i; break; }
      if (!s.ok() && freeSlot < 0) freeSlot = i;
      if (s.failures >= 3 && stalledSlot < 0) stalledSlot = i;
    }
    if (idx < 0) idx = freeSlot >= 0 ? freeSlot : stalledSlot;
    if (idx < 0) {
      m_server.send(503, "text/plain", "");
      return;
    }
  } else if (!sid.isEmpty()) {
    for (int i = service; i < GenaSlotCount; i += GenaServiceCount) {
      if (m_sub[i].ok() && sid == m_sub[i].sid) { idx = i; break; }
    }
  }
  if (idx < 0) {
    m_server.send(412, "text/plain", "");
    return;
  }

  SubState& subscription = m_sub[idx];
  switch (subscription.classify(subscribing, sid.c_str(), callback.length() > 4)) {
    case Gena::Request::Reject:
      m_server.send(412, "text/plain", "");
      return;
    case Gena::Request::Unsubscribe:
      clearGenaSlot(idx);
      m_server.send(200, "text/plain", "");
      LOGD("[GENA] 订阅已取消（svc=%d）\n", service);
      return;
    case Gena::Request::Subscribe: {
      uint8_t random[16];
      esp_fill_random(random, sizeof(random));
      clearGenaSlot(idx);
      subscription.callback = std::move(callback);
      subscription.start(random);
      LOGD("[GENA] 新订阅（svc=%d）\n", service);
      break;
    }
    case Gena::Request::Renew:
      break;
  }
  subscription.expiresAt = now + GenaLeaseMs;
  m_server.sendHeader("SID", subscription.sid);
  m_server.sendHeader("TIMEOUT", "Second-1800");
  m_server.send(200, "text/plain", "");
}

// UPnP 规范要求：SUBSCRIBE 成功后立即给新订阅者发一包 SEQ=0 的完整状态事件。
// 不发的话，部分控制点（含网易云的 Android 事件库）认为订阅无效，后续 STOPPED
// 一律丢弃。这里在 loop 里补发（不能在 HTTP 回调里发，会占住 WebServer）。
void ControlPanel::sendPendingInitialEvents() {
  const uint32_t now = millis();
  expireGenaSubscriptions(now);
  for (int service = 0; service < GenaServiceCount; ++service) {
    String body;
    for (int i = service; i < GenaSlotCount; i += GenaServiceCount) {
      SubState& s = m_sub[i];
      if (!s.ok() || !s.needInitial || s.queued >= GenaPendingPerSlot ||
          (s.failures && static_cast<int32_t>(now - s.retryAt) < 0)) continue;
      if (body.isEmpty()) {
        if (service == 0) body = avtLastChangeBody(avtState());
        else if (service == 1) body = rcLastChangeBody();
        else body = String("<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
                           "<e:property><SourceProtocolInfo/></e:property>"
                           "<e:property><SinkProtocolInfo>") + SinkProtocols +
                    "</SinkProtocolInfo></e:property>"
                    "<e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property></e:propertyset>";
      }
      if (sendEventSub(i, body)) s.needInitial = false;
    }
  }
}

// ============ UPnP/SSDP ============
static constexpr char DEV_MR[] = "urn:schemas-upnp-org:device:MediaRenderer:1";
// The root device and the types described in /desc.xml. The UDN also has
// its own announcement and search response, with no type suffix on the USN.
static constexpr const char* SsdpTypes[] = {
  "upnp:rootdevice", DEV_MR,
  "urn:schemas-upnp-org:service:AVTransport:1",
  "urn:schemas-upnp-org:service:ConnectionManager:1",
  "urn:schemas-upnp-org:service:RenderingControl:1",
};

// BubbleUPnP 等严格控制点要求 SSDP 响应带 BOOTID.UPNP.ORG（UPnP 1.1 设备属性，
// 控制点靠它识别"同一设备的新一轮 alive"并容忍/丢弃旧缓存）。缺它多数 App 也能
// 工作，但部分栈会把无 BOOTID 的响应当过期缓存忽略。
static const uint32_t s_bootId = 1;

bool ControlPanel::sendNotify() {
  if (playbackBlocked() || m_ssdpAddress == IPAddress() || WiFi.status() != WL_CONNECTED) return false;
  String h = "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nCACHE-CONTROL: max-age=180\r\n";
  h += "LOCATION: http://" + m_ssdpAddress.toString() + "/desc.xml\r\n";
  h += "SERVER: ESP32/1.0 UPnP/1.0 ESP32_Multiroom/1.0\r\nNTS: ssdp:alive\r\n";
  h += "BOOTID.UPNP.ORG: " + String(s_bootId) + "\r\nCONFIGID.UPNP.ORG: " + String(m_configId) + "\r\n";
  const auto announce = [&](const char* type, const String& usn) {
    if (!m_udpUpnp.beginMulticastPacket()) return false;
    m_udpUpnp.print(h + "NT: " + type + "\r\nUSN: " + usn + "\r\n\r\n");
    return m_udpUpnp.endPacket() != 0;
  };
  bool sent = false;
  for (const char* type : SsdpTypes) {
    if (announce(type, m_udn + "::" + type)) sent = true;
  }
  return announce(m_udn.c_str(), m_udn) || sent;
}

// 发单条单播 SSDP 响应（M-SEARCH 的应答必须是单播到来源端口）
void ControlPanel::sendSearchResp(const IPAddress& ip, uint16_t port,
                                  const String& st, const String& usn) {
  if (WiFi.status() != WL_CONNECTED) return;
  String r = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=180\r\nEXT:\r\n";
  r += "LOCATION: http://" + m_ssdpAddress.toString() + "/desc.xml\r\n";
  r += "SERVER: ESP32/1.0 UPnP/1.0 ESP32_Multiroom/1.0\r\n";
  r += "BOOTID.UPNP.ORG: " + String(s_bootId) + "\r\nCONFIGID.UPNP.ORG: " + String(m_configId) + "\r\n";
  r += "ST: " + st + "\r\nUSN: " + usn + "\r\n\r\n";
  if (!m_udpUpnp.beginPacket(ip, port)) { LOGW("[SSDP] beginPacket 失败\n"); return; }
  m_udpUpnp.print(r);
  if (m_udpUpnp.endPacket() == 0)
    LOGW("[SSDP] endPacket 失败(ENOMEM?)\n");
  else if ((++s_ssdpResp % 20) == 0)
    LOGV("[SSDP] 已响应累计 x%u\n", s_ssdpResp);
}

void ControlPanel::handleSearch() {
  // WiFi 未连接时 UDP socket 无效 → parsePacket EBADF 报错刷屏，直接跳过
  if (m_ssdpAddress == IPAddress() || WiFi.status() != WL_CONNECTED) return;
  if (m_udpUpnp.parsePacket() <= 0) return;
  char buf[600];
  const int count = m_udpUpnp.read(buf, sizeof(buf) - 1);
  // WiFiUDP::parsePacket() waits for the current datagram to be fully consumed.
  m_udpUpnp.flush();
  if (count <= 0) return;
  buf[count] = '\0';
  if (strncmp(buf, "M-SEARCH ", 9) != 0) return;
  const String req(buf);

  IPAddress fromIP = m_udpUpnp.remoteIP();
  uint16_t fromPort = m_udpUpnp.remotePort();

  // ST 的头字段名不区分大小写，保留字段值用于匹配服务类型。
  String st = "ssdp:all";
  for (int nl = req.indexOf('\n'); nl >= 0; nl = req.indexOf('\n', nl + 1)) {
    const char* header = req.c_str() + nl + 1;
    if (*header == '\r' || *header == '\n') break;
    if (strncasecmp(header, "ST:", 3) != 0) continue;
    const int end = req.indexOf('\n', nl + 1);
    String value = end < 0 ? req.substring(nl + 4) : req.substring(nl + 4, end);
    value.trim();
    if (value.length() > 0) st = value;
    break;
  }

  // 按请求类型回一条或多条、ST 与 USN 后缀严格对应的响应（UPnP 规范）
  const bool all = st == "ssdp:all";
  for (const char* type : SsdpTypes) {
    if (all || st == type || (type == DEV_MR && st.indexOf("MediaRenderer") != -1)) {
      sendSearchResp(fromIP, fromPort, type, m_udn + "::" + type);
    }
  }
  if (all || st.equalsIgnoreCase(m_udn)) sendSearchResp(fromIP, fromPort, m_udn, m_udn);
}

// ============================================================
// 参数页 /settings 与局域网 API /api/*
// 单机版专用：m_set 为空时这些路由不会注册（一对多版不受影响）
// 设计：所有可调参数存 NVS（lib/settings），改完立即生效，不用重新烧录
// ============================================================

bool ControlPanel::apiAuthorized() {
  if (!m_set) return false;
  if (!m_set->get().apiEnabled) return false;
  String t = m_server.arg("token");
  if (!t.length()) t = m_server.header("X-Token");
  return t.length() && t == m_set->get().apiToken;
}

void ControlPanel::apiJson(int code, const String& body) {
  m_server.sendHeader("Access-Control-Allow-Origin", "*");
  m_server.send(code, "application/json; charset=utf-8", body);
}

// 保存后把参数推到运行中的模块（能热改的立刻生效，改不了的提示重启）
void ControlPanel::applySettingsToRuntime() {
  if (!m_set) return;
  const AppSettings& s = m_set->get();
  if (m_player && !m_tuningPreviewOwner[0]) m_player->setTuning(m_set->tuning());
  // 音量也走唯一入口（P3）。persist=false：NVS 里已经是这个值，不用再排一次写盘。
  setVolumePct(s.volumePct, false);
}

void ControlPanel::handleSettingsPage() {
  if (!m_set) { m_server.send(404, "text/plain", "no settings"); return; }
  if (m_authorizeAdmin && !m_authorizeAdmin(false)) return;
  renderSettingsPage(200, m_server.arg("security") == "1");
}

void ControlPanel::renderSettingsPage(int status, bool securityExpanded, const char* securityMessage) {
  using namespace LanDeckWebUi;
  const AppSettings& s = m_set->get();
  const esp_partition_t* part = esp_ota_get_running_partition();

  String page;
  page.reserve(11500);
  LanDeckWebUi::begin(page, "专业设置", Page::Settings, false, nullptr, false, m_name.c_str(),
                      roleLabel(m_role));

  page += F("<section><h2>设置与诊断</h2><nav class='actions' aria-label='专业设置分类'>"
            "<a class='button secondary' href='/tuning'>调音</a>"
            "<a class='button secondary' href='/wifi'>网络</a>"
            "<a class='button secondary' href='/display'>屏幕</a>"
            "<a class='button secondary' href='/update'>固件更新</a>"
            "<a class='button secondary' href='/diagnostics'>运行诊断</a>");
  if (m_role != DeviceRole::Slave) {
    if (panelRadioAvailable()) page += F("<a class='button secondary' href='/radio'>电台管理</a>");
    page += F("<a class='button secondary' href='/playback/url'>网络音频地址</a>");
  }
  if (m_dist) page += F("<a class='button secondary' href='/slaves'>接收设备</a>");
  page += F("</nav></section>");

  page += F("<div class='status-grid settings-grid'><section><h2>");
  icon(page, Icon::Device);
  page += F("设备名称</h2><form method='post' action='/settings/name'>"
            "<label>名称<input name='name' maxlength='39' required value='");
  page += escapeHtml(m_name);
  page += F("'></label><button type='submit'>保存名称</button></form></section>");

  if (m_switchRole) {
    page += F("<section><h2>工作模式</h2><form method='post' action='/settings/role'>"
              "<label>模式<select name='role'>");
    const DeviceRole roles[] = {DeviceRole::Single, DeviceRole::Host, DeviceRole::Slave};
    const char* codes[] = {"mono", "host", "slave"};
    for (size_t i = 0; i < sizeof(roles) / sizeof(roles[0]); ++i) {
      page += F("<option value='");
      page += codes[i];
      page += roles[i] == m_role ? F("' selected>") : F("'>");
      page += roleLabel(roles[i]);
      page += F("</option>");
    }
    page += F("</select></label><div class='actions' style='flex-wrap:nowrap'>"
              "<button type='submit' style='flex:none' aria-describedby='role-restart-note'>切换模式</button>"
              "<small id='role-restart-note'>切换会停止播放并重启设备</small></div></form></section>");
  }
  page += F("</div>");
  if (m_role != DeviceRole::Slave) {
    page += F("<section id='cast-settings'><h2>手机投播</h2>");
    if (m_server.arg("castSaved") == "1") {
      page += F("<p class='status-ok' role='status'>已保存投播设置。</p>");
    }
    page += F("<form method='post' action='/settings/cast'>"
              "<label for='cast-radio-delay'>从电台进入投播后，播完等待多久回原台（秒）</label>"
              "<input id='cast-radio-delay' name='seconds' type='number' inputmode='numeric' "
              "min='0' max='");
    page += String(Settings::CastRadioDelayMaxSeconds);
    page += F("' step='1' required aria-describedby='cast-radio-delay-note' value='");
    page += String(m_set->castRadioDelaySeconds());
    page += F("'><small id='cast-radio-delay-note' class='field-note'>"
              "最后一首播完后开始计时。等待期间收到下一首会直接接播。填 0 则关闭自动回原台。"
              "</small><div class='actions'><button type='submit'>保存投播设置</button>"
              "</div></form></section>");
  }
  if (m_webLogin.appendForm) {
    page += F("<section><h2>安全</h2>");
    m_webLogin.appendForm(page, securityExpanded, securityMessage);
    page += F("</section>");
  }
  page += F("<section><button class='secondary' type='button' data-open-dialog='factory-reset'>恢复出厂</button></section>");
  confirmDialog(page, "factory-reset", "恢复出厂", "将清除已保存的网络和设备设置，并重启设备。",
                "/factory", "清除并重启");

  page += F("<section><details><summary>局域网 API</summary><form method='post' action='/settings'>"
            "<label>允许 API 调用<select name='api'>");
  page += s.apiEnabled ? F("<option value='1' selected>开启</option><option value='0'>关闭</option>")
                       : F("<option value='1'>开启</option><option value='0' selected>关闭</option>");
  page += F("</select></label><label>访问令牌<input type='text' name='token' maxlength='23' value='");
  page += escapeHtml(s.apiToken);
  page += F("'></label><small>状态 <code>/api/status</code> · 音量 <code>/api/volume</code>");
  if (m_role != DeviceRole::Slave) page += F(" · 播放 <code>/api/play</code> · 控制 <code>/api/control</code>");
  page += F("</small><div class='actions'><button type='submit'>保存 API 设置</button></div></form></details></section>");

  page += F("<section><details><summary>固件信息</summary><dl class='facts'><dt>分区</dt><dd>");
  page += part ? String(part->label) : String("—");
  page += F("</dd><dt>固件占用</dt><dd>");
  page += String(ESP.getSketchSize() / 1024);
  page += F(" KB");
  page += F("</dd></dl></details></section><script defer src='/assets/dialog.js'></script>");
  LanDeckWebUi::end(page);
  m_server.sendHeader("Cache-Control", "no-store");
  m_server.send(status, "text/html; charset=utf-8", page);
}

void ControlPanel::sendSettingsNotice(int status, const char* title, const char* message) {
  String page;
  LanDeckWebUi::begin(page, title, LanDeckWebUi::Page::Settings, false, nullptr, false,
                     m_name.c_str(), LanDeckWebUi::roleLabel(m_role));
  page += F("<section><p>");
  page += LanDeckWebUi::escapeHtml(message);
  page += F("</p><a class='button secondary' href='/settings'>返回设备</a></section>");
  LanDeckWebUi::end(page);
  m_server.sendHeader("Cache-Control", "no-store");
  m_server.send(status, "text/html; charset=utf-8", page);
}

void ControlPanel::handleDeviceNameSave() {
  if (!m_set || !m_authorizeAdmin) { m_server.send(503); return; }
  if (!m_authorizeAdmin(true)) return;
  String name = m_server.arg("name");
  name.trim();
  if (!validDeviceName(name)) {
    sendSettingsNotice(400, "名称无效", "请填写 1–39 个 UTF-8 字节且不含控制字符的名称。");
    return;
  }
  if (!m_set->saveDeviceName(name.c_str())) {
    sendSettingsNotice(500, "保存失败", "设备未能保存名称，请重试。");
    return;
  }
  updateDeviceName(name.c_str());
  m_server.sendHeader("Location", "/settings", true);
  m_server.send(303, "text/plain", "");
}

void ControlPanel::handleCastSettingsSave() {
  if (!m_set || !m_authorizeAdmin) { m_server.send(503); return; }
  if (!m_authorizeAdmin(true)) return;
  const String field = m_server.arg("seconds");
  unsigned seconds = 0;
  bool valid = !field.isEmpty();
  for (size_t i = 0; valid && i < field.length(); ++i) {
    const char digit = field[i];
    if (digit < '0' || digit > '9') {
      valid = false;
    } else {
      seconds = seconds * 10 + (digit - '0');
      valid = seconds <= Settings::CastRadioDelayMaxSeconds;
    }
  }
  if (!valid) {
    sendSettingsNotice(400, "等待时间无效", "请输入 0–300 秒之间的整数。");
    return;
  }
  if (!m_set->saveCastRadioDelaySeconds(static_cast<uint16_t>(seconds))) {
    sendSettingsNotice(500, "保存失败", "设备未能保存投播设置，请重试。");
    return;
  }
  m_server.sendHeader("Location", "/settings?castSaved=1#cast-settings", true);
  m_server.send(303, "text/plain", "");
}

void ControlPanel::handleRoleChange() {
  if (!m_switchRole || !m_authorizeAdmin) { m_server.send(503); return; }
  if (!m_authorizeAdmin(true)) return;
  const String value = m_server.arg("role");
  DeviceRole requested;
  if (value == "mono") requested = DeviceRole::Single;
  else if (value == "host") requested = DeviceRole::Host;
  else if (value == "slave") requested = DeviceRole::Slave;
  else { sendSettingsNotice(400, "模式无效", "请在设备设置中选择工作模式。"); return; }
  if (requested == m_role) {
    m_server.sendHeader("Location", "/settings", true);
    m_server.send(303, "text/plain", "");
    return;
  }
  if (!m_switchRole(requested)) {
    sendSettingsNotice(409, "暂无法切换", "请等设备空闲，或稍后重试。");
    return;
  }
  sendSettingsNotice(202, "设备正在重启", "工作模式已保存。等设备重新联网后，在此地址打开控制页。");
}

void ControlPanel::handleWebLoginSave() {
  if (!m_set || !m_authorizeAdmin || !m_webLogin.save) { m_server.send(503); return; }
  if (!m_authorizeAdmin(true)) return;
  const char* message = nullptr;
  const int status = m_webLogin.save(message);
  if (status != 200) {
    renderSettingsPage(status, true, message);
    return;
  }
  m_server.sendHeader("Location", "/settings?security=1#web-login", true);
  m_server.send(303, "text/plain", "");
}

void ControlPanel::handleSettingsSave() {
  if (!m_set) { m_server.send(404, "text/plain", "no settings"); return; }
  if (m_server.arg("security") == "1") {
    handleWebLoginSave();
    return;
  }
  if (m_server.hasArg("name") && m_server.args() == 1 && m_authorizeAdmin) {
    handleDeviceNameSave();
    return;
  }
  if (m_authorizeAdmin && !m_authorizeAdmin(true)) return;
  String name;
  if (m_server.hasArg("name")) {
    name = m_server.arg("name");
    name.trim();
    if (!validDeviceName(name)) {
      sendSettingsNotice(400, "名称无效", "请填写 1–39 个 UTF-8 字节且不含控制字符的名称。");
      return;
    }
  }
  AppSettings& s = m_set->mutableGet();
  const AppSettings previous = s;
  const uint16_t target = m_server.hasArg("target") ? constrain(m_server.arg("target").toInt(), 300, 4000) : s.targetMs;
  const uint16_t start = m_server.hasArg("start") ? constrain(m_server.arg("start").toInt(), 150, 1000) : s.startMs;
  if (!Settings::validBufferWatermarks(target, start)) {
    sendSettingsNotice(400, "缓冲参数无效", "目标水位至少比首声门槛高 100 毫秒。");
    return;
  }
  const uint16_t previousPeakHz = m_set->peakHz, previousPeakQ = m_set->peakQ100;
  const int8_t previousPeakDb = m_set->peakDb;
  if (m_server.hasArg("vol"))    s.volumePct  = constrain(m_server.arg("vol").toInt(), 0, 100);
  if (m_server.hasArg("bass"))   s.bassDb     = constrain(m_server.arg("bass").toInt(), -12, 12);
  if (m_server.hasArg("treble")) s.trebleDb   = constrain(m_server.arg("treble").toInt(), -12, 12);
  if (m_server.hasArg("eqHz")) m_set->peakHz = constrain(m_server.arg("eqHz").toInt(),
                                                       TuningLimits::PeakMinHz, TuningLimits::PeakMaxHz);
  if (m_server.hasArg("eqDb")) m_set->peakDb = constrain(m_server.arg("eqDb").toInt(), -12, 12);
  if (m_server.hasArg("eqQ")) m_set->peakQ100 = constrain((int)(m_server.arg("eqQ").toFloat() * 100), 30, 500);
  if (m_server.hasArg("gain"))   s.gainCeilDb = constrain(m_server.arg("gain").toInt(), -12, 0);
  if (m_server.hasArg("limit"))  s.limitThPct = constrain(m_server.arg("limit").toInt(), 50, 95);
  s.targetMs = target;
  s.startMs = start;
  if (m_server.hasArg("api"))   s.apiEnabled = (m_server.arg("api").toInt() != 0) ? 1 : 0;
  if (m_server.hasArg("token")) {
    String v = m_server.arg("token"); v.trim();
    if (v.length() >= 4) snprintf(s.apiToken, sizeof(s.apiToken), "%s", v.c_str());
  }
  if (!m_set->save()) {
    s = previous;
    m_set->peakHz = previousPeakHz;
    m_set->peakQ100 = previousPeakQ;
    m_set->peakDb = previousPeakDb;
    sendSettingsNotice(500, "保存失败", "设备未能保存参数，请重试。");
    return;
  }
  m_volSavePending = false;
  if (s.volumePct != previous.volumePct || s.bassDb != previous.bassDb || s.trebleDb != previous.trebleDb ||
      s.gainCeilDb != previous.gainCeilDb || s.limitThPct != previous.limitThPct ||
      m_set->peakHz != previousPeakHz || m_set->peakQ100 != previousPeakQ || m_set->peakDb != previousPeakDb) {
    applySettingsToRuntime();
  }
  if (!name.isEmpty() && name != m_name) {
    if (!m_set->saveDeviceName(name.c_str())) {
      sendSettingsNotice(500, "名称保存失败", "其余参数已保存，请重新填写名称。");
      return;
    }
    updateDeviceName(name.c_str());
  }
  LOGI("[设置] 网页保存完成（saved from web），已应用\n");
  m_server.sendHeader("Location", "/settings", true);
  m_server.send(303, "text/plain", "");
}

void ControlPanel::handleFactory() {
  if (!m_requestReset || !m_authorizeAdmin) { m_server.send(503); return; }
  if (!m_authorizeAdmin(true)) return;
  if (m_server.arg("confirm") != "yes") { m_server.send(400); return; }
  switch (m_requestReset()) {
    case FactoryResetResult::Scheduled:
      sendSettingsNotice(202, "正在恢复出厂", "即将清除网络和设备设置。重启后请按屏幕提示配网。");
      break;
    case FactoryResetResult::Busy:
      sendSettingsNotice(409, "暂无法恢复出厂", "设备正在更新或重启，请稍后重试。");
      break;
    case FactoryResetResult::StorageError:
      sendSettingsNotice(500, "无法恢复出厂", "设备未能保存重置请求，请重试。");
      break;
  }
}

// ---------------- 局域网 API（给 MCP server / 脚本用）----------------
void ControlPanel::handleApiStatus() {
  if (!apiAuthorized()) { apiJson(401, "{\"error\":\"unauthorized\"}"); return; }
  Player::Stats st = m_player ? m_player->stats() : Player::Stats();
  String j = "{";
  j += "\"playing\":" + String(strcmp(panelStateLabel(), "PLAYING") == 0 ? "true" : "false");
  j += ",\"paused\":" + String(m_paused ? "true" : "false");
  j += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
  j += ",\"rssi\":" + String(WiFi.RSSI());
  j += ",\"volume\":" + String(panelVolumePct());
  j += ",\"sampleRate\":" + String(m_receiver.sampleRate ? m_receiver.sampleRate() : st.sampleRate);
  j += ",\"bufferMs\":" + String(st.ringMs);
  j += ",\"under\":" + String(st.under);
  j += ",\"drop\":" + String(st.drop);
  j += ",\"limit\":" + String(st.limitBlocks);
  j += ",\"position\":" + String(m_src ? m_src->positionSec() : 0);
  j += ",\"duration\":" + String(m_src ? m_src->durationSec() : 0);
  j += ",\"uri\":\"" + jsonEscape(m_lastURI) + "\"";
  j += ",\"name\":\"" + jsonEscape(m_name) + "\"";
  j += "}";
  apiJson(200, j);
}

void ControlPanel::handleApiControl() {
  if (!apiAuthorized()) { apiJson(401, "{\"error\":\"unauthorized\"}"); return; }
  String cmd = m_server.arg("cmd");
  if (playbackBlocked() && cmd != "stop" && !(cmd == "pause" && canPauseWhileOffline())) {
    apiJson(503, "{\"error\":\"player busy\"}"); return;
  }
  if (!m_src) { apiJson(500, "{\"error\":\"no source\"}"); return; }
  if (cmd == "play") {
    if (playlistFetchPending()) {
      if (m_playlistFetchPaused) resumePlayback();
    } else if (m_paused) resumePlayback();      // 暂停 → 恢复（含从机 PLY）
    else if (panelRadioMode()) panelPlay();
    else if (!panelPlaybackRecovering() && m_origin != PlaybackOrigin::Radio && m_lastURI.length()) {
      replayCurrentTrack();
    }
  } else if (cmd == "pause") {
    if (playlistFetchPending() || (!m_paused && m_lastURI.length())) pausePlayback();   // 与 AVT Pause 同一套
  } else if (cmd == "stop") {
    stopPlayback();                      // 含 m_userStopped / 清 pendingNext / 从机解冻
  } else if (cmd == "next") {
    if (panelRadioMode()) panelNext();
    else queueNextTrack(true);
  } else {
    apiJson(400, "{\"error\":\"cmd must be play|pause|stop|next\"}"); return;
  }
  LOGD("[API] cmd=%s\n", cmd.c_str());
  apiJson(200, "{\"ok\":true}");
}

void ControlPanel::handleApiVolume() {
  if (!apiAuthorized()) { apiJson(401, "{\"error\":\"unauthorized\"}"); return; }
  int v = constrain(m_server.arg("v").toInt(), 0, 100);
  setVolumePct(v, true);   // 唯一入口：Player/回退 + 延迟写 NVS + RC 事件（手机滑块跟随）
  LOGD("[API] volume=%d%%\n", m_volPct);
  apiJson(200, "{\"ok\":true,\"volume\":" + String(m_volPct) + "}");
}

void ControlPanel::handleApiPlay() {
  if (!apiAuthorized()) { apiJson(401, "{\"error\":\"unauthorized\"}"); return; }
  if (playbackBlocked()) { apiJson(503, "{\"error\":\"player busy\"}"); return; }
  String url = m_server.arg("url");
  url.replace("&amp;", "&");
  if (!url.startsWith("http")) { apiJson(400, "{\"error\":\"bad url\"}"); return; }
  if (!m_src) { apiJson(500, "{\"error\":\"no source\"}"); return; }
  startTrack(url, PlaybackOrigin::Local);
    LOGD("[API] play request\n");
  apiJson(200, "{\"ok\":true}");
}
