// ============================================================
// control.h — 控制面层（主机侧）
// 职责：Web 控制页 + UPnP/DLNA 发现与播放控制
// 依赖：Source(控制播放) + Distribute(显示从机数)
// 实现：ControlPanel —— main/slave 应用组装时挂载
// ============================================================
#pragma once
#include <Arduino.h>
#include "http_deadline.h"
#include "gena_subscription.h"
#include "music_playlist.h"
#include <WiFiUdp.h>
#include <freertos/queue.h>
#include <atomic>
#include "source.h"
#include "distribute.h"
#include "radio.h"
#include "tuning.h"

class Player;    // 播放引擎（调音/统计）——只在 .cpp 引用，避免头文件互相拖着
class Settings;  // 设备参数（NVS 持久化）
class WifiMgr;   // 配网
enum class DeviceRole : uint8_t;

class ControlPanel {
public:
  enum class FactoryResetResult : uint8_t { Scheduled, Busy, StorageError };
  enum class PlaybackAccess : uint8_t { Offline, Available, Maintenance };

  struct WebLoginControls {
    void (*appendForm)(String& page, bool expanded, const char* message) = nullptr;
    int (*save)(const char*& message) = nullptr;
  };

  struct ReceiverControls {
    int (*volumePct)() = nullptr;
    void (*setVolumePct)(int) = nullptr;
    bool (*isPlaying)() = nullptr;
    uint32_t (*sampleRate)() = nullptr;
    String (*hostAddress)() = nullptr;
  };

  void attachDeviceRole(DeviceRole role, bool (*switchRole)(DeviceRole));
  void attachDeviceRole(DeviceRole role, bool (*switchRole)(DeviceRole), ReceiverControls receiver);
  void attachRadio(RadioCatalog& radio, bool allowBootAutoPlay = true);
  // 挂载依赖层（必须在 begin 前调用）
  void attach(Source* src, Distribute* dist, void (*hostVolumePct)(int) = nullptr) {
    m_src = src;
    m_dist = dist;
    m_hostVolumePct = hostVolumePct;
  }
  // 挂载可选服务（参数页 / 局域网 API）：单机版三个都传，一对多版可传 NULL
  void attachServices(Player* pl, Settings* st, WifiMgr* wm) {
    m_player = pl; m_set = st; m_wifi = wm;
  }
  // 应用层启动时调一次：把当前参数推到播放引擎（音量/调音），不经过网页也能对齐
  void applySettingsNow() { applySettingsToRuntime(); }
  // 启动：注册 HTTP 路由 + UPnP 监听
  void begin(const char* friendlyName);
  // 每周期调用：处理 Web 请求 + UPnP 搜索响应
  void loop();
  // 主动重启前保存待落盘的音量，失败时可取消重启。
  bool flushVolumeSave();
  // 主循环接收 EOF 后调用，推进预载曲目或发 STOPPED。
  void onTrackEnded();
  // 实体键从主循环调用。返回 false 表示当前没有可执行的动作。
  bool panelToggle();
  bool panelStop();
  bool panelVolume(int delta);
  int panelVolumePct() const;
  bool panelMuted() const { return muted(); }
  bool panelNext();
  bool panelPrevious();
  bool panelRadioAvailable() const;
  bool panelRadioHasStations() const;
  bool panelRadioMode() const { return m_radioSelected; }
  String panelRadioStationName() const;
  bool panelRadioFailed() const { return m_radioFailed; }
  bool panelRadioReconnecting() const {
    return m_radioRetryPending || (m_radioOpening && m_radioRetryCount != 0);
  }
  bool panelSetRadioMode(bool radio);
  bool panelSelectRadio(const String& id);
  const char* panelStateLabel() const;
  bool panelPlaybackRecovering() const;
  bool panelPlaybackRecoveryFailed() const;
  bool idleForUpdate() const;
  void setPlaybackAccess(PlaybackAccess access);
  DeadlineWebServer& webServer() { return m_server; }
  void attachAdministration(bool (*authorize)(bool write), FactoryResetResult (*reset)()) {
    m_authorizeAdmin = authorize;
    m_requestReset = reset;
  }
  void attachWebLogin(const WebLoginControls& login) { m_webLogin = login; }

private:
  enum class PlaybackOrigin : uint8_t { Local, Phone, Radio, Direct };
  enum class DirectStationSave : uint8_t { Pending, Saved, Failed };
  enum class PlaybackRecovery : uint8_t { None, Waiting, Reopening, Failed };
  Source* m_src = NULL;
  Distribute* m_dist = NULL;
  DeadlineWebServer m_server{80};
  WiFiUDP m_udpUpnp;
  IPAddress m_ssdpAddress;
  IPAddress m_genaAddress;
  uint32_t m_lastSsdpBindAttempt = 0;
  uint32_t m_lastSsdpNotify = 0;
  uint32_t m_ssdpBurstAt = 0;
  uint8_t m_ssdpBurstLeft = 0;
  uint8_t m_ssdpFailedRounds = 0;
  bool m_ssdpRadioMode = false;
  PlaybackAccess m_playbackAccess = PlaybackAccess::Offline;
  PlaybackRecovery m_playbackRecovery = PlaybackRecovery::None;
  bool m_trackEndedOffline = false;
  String m_name;
  String m_udn;
  uint32_t m_configId = 0;
  DeviceRole m_role{};
  bool (*m_switchRole)(DeviceRole) = nullptr;
  ReceiverControls m_receiver;
  String m_lastURI;        // 当前曲目地址（GetMediaInfo 回显）
  String m_previousURI;    // 面板回退用，仅保留一首已确认起播的曲目
  String m_phoneURI;
  PlaybackOrigin m_origin = PlaybackOrigin::Local;
  PlaybackOrigin m_previousOrigin = PlaybackOrigin::Local;
  struct RetiredCastPeer {
    IPAddress address;
    int64_t retiredAtUs;
  };
  static constexpr size_t RetiredCastPeerCount = 3;
  IPAddress m_castOwner;
  IPAddress m_previousCastOwner;
  IPAddress m_radioCastOwner;
  RetiredCastPeer m_retiredCastPeers[RetiredCastPeerCount]{};
  RadioCatalog* m_radio = nullptr;
  uint32_t m_directSession = 0;
  uint32_t m_liveCastCheckedGeneration = 0;
  DirectStationSave m_directSave = DirectStationSave::Pending;
  bool m_radioSelected = false;
  bool m_radioStartPending = false;
  bool m_radioOpening = false;
  bool m_radioFailed = false;
  bool m_radioRetryPending = false;
  bool m_castRadioPending = false;
  String m_returnRadioId;
  String m_returnRadioUrl;
  uint8_t m_radioRetryCount = 0;
  uint32_t m_radioRetryAt = 0;
  uint32_t m_radioPcmDeadline = 0;
  uint32_t m_radioStableSince = 0;
  uint32_t m_radioRecoveryPcm = 0;
  uint32_t m_radioDrainSince = 0;
  uint32_t m_phoneEndedAt = 0;
  bool m_currentWasPlayed = false;
  String m_nextURI;        // URI supplied by SetNextAVTransportURI, opened when advancing
  String m_pendingNext;    // 播完待推进的下一首（EOF 回调在解码泵上下文不能直接 play，交给 poll 执行）
  MusicPlaylist::Tracks m_playlist;
  String m_playlistUri;
  size_t m_playlistIndex = 0;
  bool m_playlistAdvancePending = false;
  struct PlaylistFetch {
    String uri;
    uint32_t generation = 0;
    MusicPlaylist::Tracks tracks;
    MusicPlaylist::Result result = MusicPlaylist::Result::Unreachable;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
  };
  PlaylistFetch* m_playlistFetchJobs[2]{};
  String m_playlistFetchUri;
  String m_playlistFetchNextUri;
  IPAddress m_playlistFetchController;
  uint32_t m_playlistFetchGeneration = 0;
  bool m_playlistFetchPaused = false;
  int m_volPct = DefaultVolumePct;   // RenderingControl 音量 0-100
  // ---- 音量/静音（P3：唯一入口 + RC 事件节流 + 延迟落盘）----
  bool     m_muted = false;
  void (*m_hostVolumePct)(int) = nullptr;
  bool     m_rcDirty = false;    // 音量/静音变了，待发 RenderingControl LastChange
  uint32_t m_rcLastMs = 0;       // 上次 RC LastChange 发送时间（loop 里 ≥200ms 才发，天然节流）
  bool     m_volSavePending = false;
  uint32_t m_volSaveAt = 0;      // 拖动结束后延迟落盘
  bool     m_durationPending = false; // 起播时还没解析出时长 → 拿到后补发一次 PLAYING（P6）
  uint32_t m_clrSeq = 0;        // 单调递增 CLR 序号（从机靠它忽略乱序/重复旧包）
  int      m_clrRetries = 0;    // CLR 短窗重发剩余次数（UDP 丢包兜底）
  uint32_t m_clrLastMs = 0;     // 上次发送/重发 CLR 的时间
  // GENA 每个服务有独立的订阅槽。槽位对服务数取模，即所属服务下标。
  static constexpr int GenaServiceCount = 3;
  static constexpr int GenaSlotCount = GenaServiceCount * 4;
  static constexpr uint8_t GenaPendingPerSlot = 2;
  struct SubState : Gena::Subscription {
    String callback;
    uint32_t expiresAt = 0;
    uint32_t retryAt = 0;
    uint8_t queued = 0;
    uint8_t failures = 0;
    bool active(uint32_t now) const { return ok() && static_cast<int32_t>(now - expiresAt) < 0; }
  };
  // 只有主循环读写订阅 String；后台任务只持有事件快照，避免跨核改 SID/序号。
  struct NotifyJob {
    String host, request;
    uint16_t port;
    int idx;
    uint32_t generation;
    bool initial;
#if defined(LOG_LEVEL) && LOG_LEVEL >= 2
    uint32_t playbackGeneration;
    uint32_t playlistId;
    uint32_t sequence;
#endif
  };
  struct NotifyResult { int idx; uint32_t generation; bool initial; bool sent; };
  QueueHandle_t m_notifyQueue = NULL, m_notifyResults = NULL;
  std::atomic<uint32_t> m_subGeneration[GenaSlotCount]{};
#if defined(LOG_LEVEL) && LOG_LEVEL >= 2
  struct AvQuerySample {
    uint32_t atUs;
    uint32_t generation;
    uint32_t playlistId;
    const char* state;
  };
  AvQuerySample m_avQuerySamples[3]{};
#endif
  static void notifyTask(void* arg);
  void collectNotifyResults();
  SubState m_sub[GenaSlotCount];
  void clearGenaSlot(int idx);
  void expireGenaSubscriptions(uint32_t now);
  bool hasGenaSubscriber(int service) const;
  bool sendEventService(int service, const String& body);
  bool sendEventSub(int idx, const String& propXml);
  String rcLastChangeBody();
  String avtLastChangeBody(const char* state);
  bool     m_lastRunning = false;  // 上次检测的播放状态（边沿检测用）
  uint32_t m_runningChkMs = 0;  // 上次状态检测时间
  uint32_t m_falseSince = 0;    // isRunning 连续为 false 的起点（去抖：躲过 Seek 的瞬时断流）
  bool     m_stopSent = false;  // STOPPED 是否已发（防止重复；直到下次 PLAYING 复位）
  uint32_t m_seekSuppressUntil = 0; // Seek 后此时间前不报 STOPPED（Range 续传有短暂断流窗口）
  bool m_paused = false;        // DLNA 暂停状态（TransportState=PAUSED_PLAYBACK）
  bool m_pauseNotified = false; // PAUSED 事件已发（边沿去重）
  uint32_t m_stopRetryUntil = 0; // STOPPED 发送失败后的重试冷却（1s）
  // ---- 切歌过渡窗（P1：修"切歌瞬间误报 STOPPED → 控制点连跳/跳错歌"）----
  // play() 到真正起播之间有 0.5–2s（新 URL 建连 + 攒水），此间 isRunning()==false 是
  // 预期，不是"播完"。窗口内不发 STOPPED、对外报 TRANSITIONING；8s 超时（地址失效）
  // 仍允许报 STOPPED，让控制点能切走。
  uint32_t m_transitionUntil = 0;
  bool m_userStopped = false;    // 用户/DLNA 主动 Stop：兜底分支不得再自动推进预载的下一首

  void handleRoot();
  void handleLanDeckRoot();
  struct WebPlaybackState {
    const char* status;
    const char* badge;
    const char* mode;
    String station;
    String playlistTrack;
    String progress;
    String volume;
    String host;
    uint8_t actions = 0;
  };
  WebPlaybackState webPlaybackState();
  uint8_t webTrackActions() const;
  void registerPlaybackRoutes();
  void registerPlaylistRoutes();
  void handlePlaybackAction();
  void handlePlaybackStatus();
  bool beginDirectUrl(const String& url, String& error);
  const char* directStationState() const;
  uint32_t directStationSession() const;
  bool saveDirectStation(uint32_t expectedSession, String& error);
  RadioCatalog::Result storePlayingStation(bool select);
  void tickDirectStation();
  void tickLiveRadioCast();
  static String jsonEscape(const String& value);
  bool panelPlay();
  bool panelPause();
  void registerRadioRoutes();
  RadioCatalog::Result removeRadioStations(const String* ids, size_t count);
  void requestRadioPlayback();
  void clearRadioReturn();
  bool startSomaFmCast(const String& url, const IPAddress& controller);
  bool hasRadioCast() const { return m_radioSelected && m_radioCastOwner != IPAddress(); }
  void resetRadioRecovery();
  bool radioOutputDraining(uint32_t now, bool terminal);
  void retryRadio(uint32_t now, const char* reason);
  bool stepRadioStation(int direction);
  void tickRadio();
  void failRadio(uint32_t now, const char* reason);
  void handlePlay();
  void handleStop();
  void handleDesc();
  void handleSCPD();
  void handleAVTransport();
  void clearCastHandover();
  void recordCastController(const IPAddress& address);
  bool isRetiredCastController(const IPAddress& address) const;
  void handleCM();
  void handleRC();
  void handleEvent();
  void sendPendingInitialEvents();   // SUBSCRIBE 后补发 SEQ 0 初始事件（UPnP 规范）
  void handleSlaves();      // GET: 从机列表页（音量/延迟滑块）
  void handleSlaveCtl();    // POST: 设置某从机 VOL/DLY
  bool sendNotify();
  void queueSsdpBurst();
  void tickSsdpAnnouncements();
  void refreshDiscovery();
  void sendSearchResp(const IPAddress& ip, uint16_t port, const String& st, const String& usn);
  void handleSearch();
  void sendClrAll();        // 向所有从机广播 CLR <seq> 并安排 ~600ms 内重发数次
  void sendAllSlaves(const char* msg); // 向所有从机单发一条 UDP 控制消息（PSE/PLY 等）
  bool sendEventLastChange(const char* state); // GENA LastChange → 订阅 callback（成功返回 true）
  static constexpr size_t NoPlaylistTrack = static_cast<size_t>(-1);
  bool startTrack(const String& url, PlaybackOrigin origin, bool rememberPrevious = true,
                  size_t playlistIndex = NoPlaylistTrack);
  bool playPlaylist(MusicPlaylist::Tracks tracks, PlaybackOrigin origin = PlaybackOrigin::Local,
                    String playlistUri = String());
  void clearPlaylist();
  bool canStepPlaylist(int direction) const;
  bool stepPlaylist(int direction);
  bool replayCurrentTrack();
  bool playlistFetchPending() const { return !m_playlistFetchUri.isEmpty(); }
  bool beginPlaylistFetch(const String& uri, const IPAddress& controller);
  bool schedulePlaylistFetch();
  static void playlistFetchTask(void* arg);
  void pollPlaylistFetch();
  void cancelPlaylistFetch();
  bool playbackBlocked() const { return m_playbackAccess != PlaybackAccess::Available; }
  bool canPauseWhileOffline() const {
    return m_playbackAccess == PlaybackAccess::Offline && m_playbackRecovery == PlaybackRecovery::Waiting;
  }
  void pollPlaybackRecovery();
  void failPlaybackRecovery();
  const String& avtCurrentUri() const;
  const String& avtMediaUri() const;
  const String& avtNextUri() const;
  size_t avtTrackCount() const;
  size_t avtTrackNumber() const;
  bool sourceOutputActive() const;
  const char* avtActions() const;
  const char* avtState() const;
  const char* avtTransportStatus() const;
  bool queueNextTrack(bool manual = false);    // 手动切歌也能从暂停状态进入下一首
  bool startQueuedNextTrack();
  bool canPlayPreviousTrack() const;
  bool playPreviousTrack();
  bool canQueueNextTrack() const;
  void setNextTrackUri(const String& url);
  // 媒体控制共用入口：DLNA（AVT）与局域网 API 走同一套，避免两处状态分叉
  void resumePlayback();                       // 暂停 → 恢复
  void pausePlayback();                        // 暂停（含从机冻结）
  void stopPlayback();                         // 停止（含"用户主动停止"标记）
  // 音量/静音：唯一入口（DLNA RenderingControl / 网页 / API / 设置页都调这里）
  void setVolumePct(int v, bool persist = true);
  void setMuteState(bool m);
  void applyVolumeToOutput();
  bool muted() const;                          // 当前静音（单机版读 Player 的真实值）
  void sendRcLastChange();                     // 发 RenderingControl LastChange（Volume + Mute）
  void pollTransportState();                   // 状态边沿检测（loop 里 100ms 轮询）

  // ---- 参数页与局域网 API（单机版用；未 attachServices 时相关路由不注册）----
  Player*   m_player = NULL;
  Settings* m_set = NULL;
  WifiMgr*  m_wifi = NULL;
  void handleSettingsPage();   // GET /settings
  void renderSettingsPage(int status, bool securityExpanded, const char* securityMessage = nullptr);
  void handleSettingsSave();   // POST /settings
  void registerTuningRoutes();
  void renderTuningPage(int status = 200, const char* feedback = nullptr);
  void handleTuningSave();
  void handleTuningPreview();
  void sendTuningStatus();
  void clearTuningPreview();
  void expireTuningPreview();
  uint32_t tuningSampleRate() const;
  char m_tuningPreviewOwner[25]{};
  uint32_t m_tuningPreviewAt = 0;
  void handleWebLoginSave();
  void handleDeviceNameSave(); // POST /settings/name
  void handleCastSettingsSave(); // POST /settings/cast
  void handleRoleChange();     // POST /settings/role
  void sendSettingsNotice(int status, const char* title, const char* message);
  void updateDeviceName(const char* name);
  bool isSetupClient();
  void handleFactory();        // POST /factory ：恢复出厂 + 重启
  bool (*m_authorizeAdmin)(bool write) = nullptr;
  FactoryResetResult (*m_requestReset)() = nullptr;
  WebLoginControls m_webLogin;
  void handleApiStatus();      // GET /api/status
  void handleApiControl();     // GET /api/control?cmd=play|pause|stop|next
  void handleApiVolume();      // GET /api/volume?v=0..100
  void handleApiPlay();        // GET /api/play?url=...
  bool apiAuthorized();        // token 校验（?token= 或 X-Token 头）
  void apiJson(int code, const String& body);
  void applySettingsToRuntime();   // 保存后立即生效（调音/音量）
};
