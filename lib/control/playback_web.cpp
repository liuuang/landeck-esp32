#include "control.h"
#include "lan_deck_web_ui.h"
#include <cstdlib>

namespace {
enum PlaybackAction : uint8_t {
  Play = 1 << 0, Pause = 1 << 1, Stop = 1 << 2, Previous = 1 << 3,
  Next = 1 << 4, Phone = 1 << 5, Radio = 1 << 6
};

constexpr struct {
  PlaybackAction action;
  const char* command;
  const char* label;
  const char* radioLabel;
} Buttons[] = {
    {Play, "play", "播放", nullptr}, {Pause, "pause", "暂停", nullptr}, {Stop, "stop", "停止", nullptr},
    {Previous, "prev", "上一首", "上一台"}, {Next, "next", "下一首", "下一台"},
    {Phone, "phone", "手机投播", nullptr}, {Radio, "radio", "网络电台", nullptr}};

const char PlaybackScript[] PROGMEM = R"JS(
(() => {
  const controls = document.getElementById('playback-controls');
  const volume = document.getElementById('playback-volume-controls');
  const mode = document.getElementById('playback-mode');
  const phoneGuide = document.getElementById('playback-phone-guide');
  const stationRow = document.getElementById('playback-station');
  const station = document.getElementById('selected-station');
  const playlistRow = document.getElementById('playback-playlist');
  const catalog = document.getElementById('radio-catalog');
  const directPlay = document.getElementById('direct-play');
  const directSave = document.getElementById('direct-save');
  const directNote = document.getElementById('direct-note');
  const sourceMessage = document.getElementById('source-message');
  const primary = document.getElementById('playback-primary');
  const status = document.getElementById('playback-state');
  const connection = document.getElementById('playback-connection');
  const message = document.getElementById('playback-message');
  const setFact = (id, value) => {
    const field = document.getElementById(id);
    const text = value || '—';
    if (field && field.textContent !== text) field.textContent = text;
  };
  let acting = false;
  let refreshing = false;
  let revision = 0;
  const pendingVolume = [];

  async function request(path, options) {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 6000);
    try {
      const response = await fetch(path, {...options, signal: controller.signal});
      if (response.redirected || response.status === 204) return {response};
      const type = response.headers.get('Content-Type') || '';
      return {response, data: type.startsWith('application/json') ? await response.json()
        : type.startsWith('text/plain') ? await response.text() : null};
    } finally {
      clearTimeout(timer);
    }
  }

  async function refresh() {
    if (document.hidden || acting || refreshing) return;
    refreshing = true;
    const requestedRevision = revision;
    try {
      const {response, data: playback} = await request('/playback/status', {mode: 'same-origin', cache: 'no-store'});
      if (!response.ok || !playback) throw new Error();
      if (acting || requestedRevision !== revision) return;
      if (connection) connection.hidden = true;
      const radioMode = playback.modeKey === 'radio';
      if (status && status.textContent !== playback.status) status.textContent = playback.status;
      if (status && status.className !== playback.badge) status.className = playback.badge;
      const playlistTrack = playback.playlistTrack;
      if (phoneGuide) phoneGuide.hidden = radioMode || !!playlistTrack ||
        ['播放中', '已暂停', '缓冲中', '正在恢复播放', '正在读取歌单'].includes(playback.status);
      if (playlistRow) {
        setFact('playlist-current-track', playlistTrack);
        playlistRow.hidden = !playlistTrack;
      }
      setFact('playback-progress', playback.progress);
      setFact('playback-volume', playback.volume);
      setFact('playback-host', playback.host);
      if (stationRow) {
        setFact('selected-station', playback.station || '暂无电台');
        station.title = playback.station;
        stationRow.hidden = !radioMode;
      }
      if (catalog && catalog.hidden === radioMode) catalog.hidden = !radioMode;
      if (mode) {
        for (const button of mode.querySelectorAll('button')) {
          button.setAttribute('aria-pressed', String(button.value === playback.modeKey));
          button.disabled = !playback.canSwitchMode;
        }
      }
      if (controls) {
        const pause = playback.actions.includes('pause');
        primary.value = pause ? 'pause' : 'play';
        if (primary.textContent !== (pause ? '暂停' : '播放')) primary.textContent = pause ? '暂停' : '播放';
        for (const button of controls.querySelectorAll('button')) {
          if (button.dataset.radioLabel) {
            const label = radioMode ? button.dataset.radioLabel : button.dataset.phoneLabel;
            if (button.textContent !== label) button.textContent = label;
          }
          button.disabled = !playback.actions.includes(button.value);
        }
      }
      if (directPlay) document.getElementById('direct-play-button').disabled = !playback.canPlayUrl;
      if (volume) {
        for (const button of volume.querySelectorAll('button')) button.disabled = !playback.canAdjustVolume;
      }
      if (directNote && directNote.textContent !== playback.directNote) directNote.textContent = playback.directNote;
      if (directSave) {
        const available = playback.directSession !== 0;
        directSave.toggleAttribute('data-visible', available);
        directSave.elements.session.value = available ? playback.directSession : '';
        directSave.querySelector('button').disabled = !available;
      }
    } catch {
      if (connection && !acting && requestedRevision === revision) connection.hidden = false;
    } finally {
      refreshing = false;
      if (!acting && requestedRevision !== revision) refresh();
    }
  }

  function bindForm(form, feedback) {
    if (!form) return;
    async function submit(body) {
      acting = true;
      ++revision;
      let accepted = false;
      form.setAttribute('aria-busy', 'true');
      feedback.textContent = '正在处理…';
      if (form === directPlay && directNote) directNote.textContent = '';
      if (feedback === sourceMessage && directNote) directNote.hidden = false;
      try {
        const {response, data} = await request(form.action, {method: 'POST', mode: 'same-origin', body});
        if (response.redirected) {
          pendingVolume.length = 0;
          window.location.assign(response.url);
          return;
        }
        accepted = response.ok;
        if (accepted && form === volume && data && Number.isInteger(data.volumePct)) {
          setFact('playback-volume', data.volumePct + (data.muted ? '% · 已静音' : '%'));
        }
        feedback.textContent = response.ok ? '' : typeof data === 'string' && data ? data : '操作失败，请重试。';
      } catch {
        feedback.textContent = '连接失败，请重试。';
      } finally {
        if (feedback === sourceMessage && directNote) directNote.hidden = !!feedback.textContent;
        form.removeAttribute('aria-busy');
        acting = false;
        if (form === volume && !accepted) pendingVolume.length = 0;
        if (pendingVolume.length) pendingVolume.shift()();
        else refresh();
      }
    }
    form.addEventListener('submit', event => {
      event.preventDefault();
      const button = event.submitter || form.querySelector('button[type=submit],button[name]');
      if (button && (button.disabled || button.getAttribute('aria-pressed') === 'true')) return;
      if (acting && form !== volume) return;
      const body = new URLSearchParams(new FormData(form));
      if (button && button.name) body.set(button.name, button.value);
      body.set('async', '1');
      if (acting) pendingVolume.push(() => submit(body));
      else submit(body);
    });
  }
  bindForm(mode, message);
  bindForm(controls, message);
  bindForm(volume, message);
  bindForm(directPlay, sourceMessage);
  bindForm(directSave, sourceMessage);
  setInterval(refresh, 2000);
  document.addEventListener('visibilitychange', refresh);
  document.addEventListener('radio-change', () => {
    ++revision;
    refresh();
  });
})();
)JS";

void appendFact(String& page, const char* label, const char* id, const String& value) {
  page += F("<dt>");
  page += label;
  page += F("</dt><dd id='");
  page += id;
  page += F("'>");
  page += value.isEmpty() ? F("—") : LanDeckWebUi::escapeHtml(value);
  page += F("</dd>");
}

void finishPlaybackPost(WebServer& server, const char* location = "/") {
  if (server.arg("async") == "1") {
    server.send(204);
    return;
  }
  server.sendHeader("Location", location, true);
  server.send(303);
}

bool canSaveDirectStation(const char* state) {
  return !strcmp(state, "unknown") || !strcmp(state, "failed");
}

const char* directStationNote(const char* state) {
  if (!strcmp(state, "checking")) return "正在识别音源…";
  if (!strcmp(state, "connection-failed")) return "无法连接或播放此音频，请检查地址后重试。";
  if (!strcmp(state, "unknown")) return "暂无法判断是否为直播。";
  if (!strcmp(state, "saved")) return "已加入电台。";
  if (!strcmp(state, "failed")) return "自动保存失败。";
  return "";
}

void appendDirectUrl(String& page, bool disabled, bool radioAvailable, const char* state, uint32_t session) {
  page += F("<section><form action='/playback/url' method='post' id='direct-play'><label>网络音频地址"
            "<input type='url' name='url' placeholder='https://…' autocapitalize='none' "
            "spellcheck='false' maxlength='2048' required></label></form><div class='player-source-actions'>"
            "<button type='submit' form='direct-play' id='direct-play-button'");
  if (disabled) page += F(" disabled");
  page += F(">播放</button>");
  if (radioAvailable) {
    page += F("<form action='/playback/url/save' method='post' id='direct-save' class='source-save'");
    if (session) page += F(" data-visible");
    page += F("><input type='hidden' name='session' value='");
    if (session) page += String(session);
    page += F("'><button class='secondary'");
    if (!session) page += F(" disabled");
    page += F(">加入电台</button></form>");
  }
  page += F("</div><p class='player-feedback' role='status'><span id='direct-note'>");
  page += directStationNote(state);
  page += F("</span><span id='source-message'></span></p></section>");
}
}

bool ControlPanel::panelPlay() {
  if (playbackBlocked() || !m_src) return false;
  if (playlistFetchPending()) {
    if (m_playlistFetchPaused) resumePlayback();
    return true;
  }
  if (!m_paused && (!m_pendingNext.isEmpty() || m_playlistAdvancePending)) return false;
  if (panelRadioMode() && !panelRadioHasStations()) return false;
  if (m_paused) {
    resumePlayback();
    return true;
  }
  const char* state = panelStateLabel();
  if (!strcmp(state, "PLAYING") || !strcmp(state, "BUFFERING")) return true;
  if (panelRadioMode()) {
    requestRadioPlayback();
    return true;
  }
  return replayCurrentTrack();
}

bool ControlPanel::panelPause() {
  if (!m_src || (playbackBlocked() && !canPauseWhileOffline())) return false;
  if (playlistFetchPending()) {
    if (!m_playlistFetchPaused) pausePlayback();
    return true;
  }
  if (panelRadioMode() || m_origin == PlaybackOrigin::Radio) return false;
  if (m_paused) return true;
  if (m_userStopped) return false;
  const char* state = panelStateLabel();
  if (strcmp(state, "PLAYING") && strcmp(state, "BUFFERING")) return false;
  pausePlayback();
  return true;
}

uint8_t ControlPanel::webTrackActions() const {
  if (m_role == DeviceRole::Slave || playbackBlocked() || !m_src || playlistFetchPending()) return 0;
  if (panelRadioMode()) return panelRadioHasStations() && m_radio->count() > 1 ? Previous | Next : 0;
  if (m_playlistAdvancePending || !m_pendingNext.isEmpty()) return 0;
  uint8_t actions = 0;
  if (m_playlist.empty() ? !m_previousURI.isEmpty() : canStepPlaylist(-1)) actions |= Previous;
  if (m_playlist.empty() ? canQueueNextTrack() : canStepPlaylist(1)) actions |= Next;
  return actions;
}

ControlPanel::WebPlaybackState ControlPanel::webPlaybackState() {
  const bool receiver = m_role == DeviceRole::Slave;
  const bool ready = receiver ? m_receiver.setVolumePct != nullptr : m_src != nullptr;
  const bool radioMode = panelRadioMode();
  const bool hasStations = panelRadioHasStations();
  const char* current = panelStateLabel();
  const bool playing = !strcmp(current, "PLAYING");
  const bool paused = !strcmp(current, "PAUSED");
  const bool buffering = !strcmp(current, "BUFFERING");
  const bool active = playing || buffering;
  const bool fetchingPlaylist = playlistFetchPending();
  const bool playlist = !receiver && !fetchingPlaylist && m_playlistIndex < m_playlist.size();
  WebPlaybackState view{};
  view.badge = "";
  view.mode = receiver ? "" : radioMode ? "网络电台" : "手机投播";
  view.status = receiver ? "等待主机音频" : radioMode || playlist ? "已停止" : "等待手机投播";
  if (playlist) {
    view.playlistTrack = String(static_cast<unsigned>(m_playlistIndex + 1));
    view.playlistTrack += F(" / ");
    view.playlistTrack += static_cast<unsigned>(m_playlist.size());
    const String& title = m_playlist[m_playlistIndex].title;
    if (!title.isEmpty()) {
      view.playlistTrack += F(" · ");
      view.playlistTrack += title;
    }
  }
  if (playbackBlocked() && !playing) {
    view.status = "播放未就绪";
    view.badge = "status-pending";
  } else if (!ready) {
    view.status = "音频不可用";
    view.badge = "status-error";
  } else if (fetchingPlaylist) {
    view.status = paused ? "已暂停" : "正在读取歌单";
    if (!paused) view.badge = "status-pending";
  } else if (playing) {
    view.status = "播放中";
    view.badge = "status-ok";
  } else if (radioMode && !hasStations) {
    view.status = "没有可用电台";
  } else if (radioMode && panelRadioFailed()) {
    view.status = "电台连接失败";
    view.badge = "status-error";
  } else if (radioMode && panelRadioReconnecting()) {
    view.status = "正在重连";
    view.badge = "status-pending";
  } else if (paused) {
    view.status = "已暂停";
  } else if (panelPlaybackRecovering()) {
    view.status = "正在恢复播放";
    view.badge = "status-pending";
  } else if (panelPlaybackRecoveryFailed()) {
    view.status = "无法续播，请重新播放";
    view.badge = "status-error";
  } else if (buffering) {
    view.status = "缓冲中";
    view.badge = "status-pending";
  } else if (!radioMode && m_src && !m_userStopped && m_src->connectionFailed()) {
    view.status = "播放失败，请重试";
    view.badge = "status-error";
  }

  view.volume = String(panelVolumePct());
  view.volume += muted() ? F("% · 已静音") : F("%");
  if (receiver) {
    view.host = m_receiver.hostAddress ? m_receiver.hostAddress() : String();
    if (view.host.isEmpty()) view.host = "—";
  }
  if (hasStations) view.station = panelRadioStationName();
  const unsigned duration = m_src ? m_src->durationSec() : 0;
  const unsigned position = m_src ? m_src->positionSec() : 0;
  if (m_src && !fetchingPlaylist && (playing || paused || (buffering && (duration || position)))) {
    if (radioMode) {
      view.progress = F("直播");
    } else {
      const auto kind = m_src->streamKind();
      char timestamp[32];
      snprintf(timestamp, sizeof(timestamp), "%u:%02u", position / 60, position % 60);
      view.progress = timestamp;
      if (duration) {
        snprintf(timestamp, sizeof(timestamp), " / %u:%02u", duration / 60, duration % 60);
        view.progress += timestamp;
      } else if (kind != Source::StreamKind::Finite) {
        view.progress += kind == Source::StreamKind::Live ? F(" · 直播") : F(" · 流媒体");
      }
    }
  }
  if (receiver || !ready || playbackBlocked()) return view;
  if (panelRadioAvailable()) view.actions |= radioMode ? Phone : Radio;
  const bool hasSource = fetchingPlaylist || (radioMode ? hasStations :
      !(m_origin == PlaybackOrigin::Radio ? m_phoneURI : m_lastURI).isEmpty());
  const bool advancing = m_playlistAdvancePending || !m_pendingNext.isEmpty();
  if (hasSource && (paused || (!active && !advancing))) view.actions |= Play;
  if (active && (fetchingPlaylist || (!radioMode && m_origin != PlaybackOrigin::Radio))) view.actions |= Pause;
  if (active || paused || advancing) view.actions |= Stop;
  view.actions |= webTrackActions();
  return view;
}

void ControlPanel::registerPlaybackRoutes() {
  m_server.on("/assets/playback.js", HTTP_GET, [this]() {
    if (isSetupClient()) { m_server.send(403); return; }
    m_server.sendHeader("X-Content-Type-Options", "nosniff");
    m_server.send_P(200, PSTR("application/javascript; charset=utf-8"), PlaybackScript);
  });
  m_server.on("/playback/status", HTTP_GET, [this]() { handlePlaybackStatus(); });
  m_server.on("/playback/volume", HTTP_POST, [this]() {
    if (!m_authorizeAdmin) { m_server.send(503); return; }
    if (!m_authorizeAdmin(true)) return;
    int adjustment;
    if (m_server.hasArg("vol")) {
      const String volume = m_server.arg("vol");
      const char* begin = volume.c_str();
      char* end = nullptr;
      const long value = std::strtol(begin, &end, 10);
      if (*begin < '0' || *begin > '9' || *end || value > 100) {
        m_server.send(400, "text/plain; charset=utf-8", "音量必须在 0–100% 之间。");
        return;
      }
      adjustment = static_cast<int>(value) - panelVolumePct();
    } else {
      const String delta = m_server.arg("delta");
      if (delta != "-5" && delta != "5") {
        m_server.send(400, "text/plain; charset=utf-8", "音量调整无效。");
        return;
      }
      adjustment = delta == "5" ? 5 : -5;
    }
    if (!panelVolume(adjustment)) {
      m_server.send(409, "text/plain; charset=utf-8", "当前无法调整音量。");
      return;
    }
    if (m_server.arg("async") == "1") {
      String payload = String(F("{\"volumePct\":")) + panelVolumePct();
      payload += muted() ? F(",\"muted\":true}") : F(",\"muted\":false}");
      m_server.sendHeader("Cache-Control", "no-store");
      m_server.send(200, "application/json; charset=utf-8", payload);
      return;
    }
    finishPlaybackPost(m_server);
  });
  if (m_role == DeviceRole::Slave) return;
  registerPlaylistRoutes();
  m_server.on("/playback/control", HTTP_POST, [this]() { handlePlaybackAction(); });
  m_server.on("/playback/url", HTTP_GET, [this]() {
    if (!m_authorizeAdmin) { m_server.send(503); return; }
    if (!m_authorizeAdmin(false)) return;
    String page;
    LanDeckWebUi::begin(page, "播放网络音频", LanDeckWebUi::Page::Direct, false, nullptr, false,
                        m_name.c_str(), LanDeckWebUi::roleLabel(m_role));
    const char* state = directStationState();
    const uint32_t session = canSaveDirectStation(state) ? directStationSession() : 0;
    appendDirectUrl(page, playbackBlocked() || !m_src, panelRadioAvailable(), state, session);
    page += F("<script src='/assets/playback.js' defer></script>");
    LanDeckWebUi::end(page);
    m_server.sendHeader("Cache-Control", "no-store");
    m_server.sendHeader("X-Frame-Options", "DENY");
    m_server.send(200, "text/html; charset=utf-8", page);
  });
  m_server.on("/playback/url", HTTP_POST, [this]() {
    if (!m_authorizeAdmin) { m_server.send(503); return; }
    if (!m_authorizeAdmin(true)) return;
    String url = m_server.arg("url");
    url.trim();
    if ((!url.startsWith("http://") && !url.startsWith("https://")) || url.length() > 2048) {
      m_server.send(400, "text/plain; charset=utf-8", "请输入有效的 HTTP(S) 音频地址。");
      return;
    }
    String error;
    if (!beginDirectUrl(url, error)) {
      m_server.send(409, "text/plain; charset=utf-8", error);
      return;
    }
    finishPlaybackPost(m_server, "/playback/url");
  });
  m_server.on("/playback/url/save", HTTP_POST, [this]() {
    if (!m_authorizeAdmin) { m_server.send(503); return; }
    if (!m_authorizeAdmin(true)) return;
    const String session = m_server.arg("session");
    const char* digits = session.c_str();
    char* end = nullptr;
    const unsigned long long value = std::strtoull(digits, &end, 10);
    if (!value || value > UINT32_MAX || *digits < '0' || *digits > '9' || *end) {
      m_server.send(400, "text/plain; charset=utf-8", "无效的音源记录。");
      return;
    }
    String error;
    if (!saveDirectStation(static_cast<uint32_t>(value), error)) {
      m_server.send(409, "text/plain; charset=utf-8", error);
      return;
    }
    finishPlaybackPost(m_server, "/playback/url");
  });
}

void ControlPanel::handlePlaybackStatus() {
  const String fetchSite = m_server.header("Sec-Fetch-Site");
  if (isSetupClient() || (!fetchSite.isEmpty() && fetchSite != "same-origin")) {
    m_server.send(403);
    return;
  }
  const auto view = webPlaybackState();
  String json = F("{\"status\":\"");
  json += view.status;
  json += F("\",\"badge\":\"");
  json += view.badge;
  json += F("\",\"mode\":\"");
  json += view.mode;
  json += F("\",\"modeKey\":\"");
  if (m_role != DeviceRole::Slave) json += panelRadioMode() ? F("radio") : F("phone");
  json += F("\",\"station\":\"");
  json += jsonEscape(view.station);
  json += F("\",\"playlistTrack\":\"");
  json += jsonEscape(view.playlistTrack);
  json += F("\",\"progress\":\"");
  json += view.progress;
  json += F("\",\"volume\":\"");
  json += view.volume;
  if (m_role == DeviceRole::Slave) {
    json += F("\",\"host\":\"");
    json += jsonEscape(view.host);
  }
  json += F("\",\"canSwitchMode\":");
  json += view.actions & (Phone | Radio) ? F("true") : F("false");
  json += F(",\"canPlayUrl\":");
  json += m_src && !playbackBlocked() ? F("true") : F("false");
  json += F(",\"canAdjustVolume\":");
  json += m_player || m_src || m_receiver.setVolumePct ? F("true") : F("false");
  if (m_role != DeviceRole::Slave) {
    const char* directState = directStationState();
    json += F(",\"directNote\":\"");
    json += directStationNote(directState);
    json += F("\",\"directSession\":");
    json += String(canSaveDirectStation(directState) ? directStationSession() : 0);
  }
  json += F(",\"actions\":[");
  bool first = true;
  for (const auto& button : Buttons) {
    if (!(view.actions & button.action)) continue;
    if (!first) json += ',';
    json += '"';
    json += button.command;
    json += '"';
    first = false;
  }
  json += F("]}");
  m_server.sendHeader("Cache-Control", "no-store");
  m_server.sendHeader("X-Content-Type-Options", "nosniff");
  m_server.send(200, "application/json; charset=utf-8", json);
}

void ControlPanel::handlePlaybackAction() {
  if (!m_authorizeAdmin) { m_server.send(503); return; }
  if (!m_authorizeAdmin(true)) return;
  const String cmd = m_server.arg("cmd");
  bool performed;
  if (cmd == "play") performed = panelPlay();
  else if (cmd == "pause") performed = panelPause();
  else if (cmd == "stop") performed = panelStop();
  else if (cmd == "prev") performed = (webTrackActions() & Previous) && panelPrevious();
  else if (cmd == "next") performed = (webTrackActions() & Next) && panelNext();
  else if (cmd == "phone" || cmd == "radio") {
    const bool radio = cmd == "radio";
    performed = panelRadioAvailable() && !playbackBlocked() &&
                (panelRadioMode() == radio || panelSetRadioMode(radio));
  } else { m_server.send(400, "text/plain; charset=utf-8", "未知的播放操作。"); return; }
  if (!performed) {
    m_server.send(409, "text/plain; charset=utf-8", "当前无法执行此操作。");
    return;
  }
  finishPlaybackPost(m_server);
}

void ControlPanel::handleLanDeckRoot() {
  using namespace LanDeckWebUi;
  const bool receiver = m_role == DeviceRole::Slave;
  const bool radioMode = panelRadioMode();
  const bool radioAvailable = !receiver && panelRadioAvailable();
  const auto view = webPlaybackState();
  String page;
  page.reserve(9400);
  LanDeckWebUi::begin(page, "日常播放", Page::Player, false, nullptr, false, m_name.c_str(),
                     roleLabel(m_role));
  if (radioAvailable) {
    page += F("<section class='player-mode-panel' aria-label='播放模式'>"
              "<form method='post' action='/playback/control' id='playback-mode' class='player-mode'>");
    for (const auto& button : Buttons) {
      if (button.action != Phone && button.action != Radio) continue;
      page += F("<button name='cmd' value='");
      page += button.command;
      page += F("' aria-pressed='");
      const bool selected = radioMode == (button.action == Radio);
      page += selected ? F("true'") : F("false'");
      if (!(view.actions & (Phone | Radio))) page += F(" disabled");
      page += '>';
      page += button.label;
      page += F("</button>");
    }
    page += F("</form></section>");
  }
  page += F("<section aria-labelledby='playback-status'><h2 id='playback-status'>");
  icon(page, Icon::Play);
  page += F("播放状态</h2><p class='state' role='status'><strong id='playback-state' class='");
  page += view.badge;
  page += F("'>");
  page += view.status;
  page += F("</strong></p><dl class='facts'>");
  if (radioAvailable) {
    page += F("<div id='playback-station'");
    if (!radioMode) page += F(" hidden");
    page += F("><dt>当前电台</dt><dd id='selected-station' title='");
    const String station = escapeHtml(view.station);
    page += station;
    page += F("'>");
    page += station.isEmpty() ? F("暂无电台") : station;
    page += F("</dd></div>");
  }
  if (!receiver) {
    page += F("<div id='playback-playlist'");
    if (view.playlistTrack.isEmpty()) page += F(" hidden");
    page += '>';
    appendFact(page, "歌单", "playlist-current-track", view.playlistTrack);
    page += F("</div>");
    appendFact(page, "进度", "playback-progress", view.progress);
  }
  if (receiver) appendFact(page, "主机", "playback-host", view.host);
  page += F("</dl>");
  page += F("<form method='post' action='/playback/volume' id='playback-volume-controls' class='player-volume' "
            "aria-label='调节音量'><button class='secondary' name='delta' value='-5'");
  const bool canAdjustVolume = m_player || m_src || m_receiver.setVolumePct;
  if (!canAdjustVolume) page += F(" disabled");
  page += F(">音量 −</button><span id='playback-volume' aria-live='polite'>");
  page += view.volume;
  page += F("</span><button class='secondary' name='delta' value='5'");
  if (!canAdjustVolume) page += F(" disabled");
  page += F(">音量 +</button></form>");
  if (!receiver) {
    page += F("<form method='post' action='/playback/control' id='playback-controls' class='player-transport'>");
    for (const auto& button : Buttons) {
      if (button.action == Phone || button.action == Radio) continue;
      if (button.action == (view.actions & Pause ? Play : Pause)) continue;
      page += F("<button name='cmd' value='");
      page += button.command;
      page += '\'';
      if (button.action == Play || button.action == Pause) page += F(" id='playback-primary'");
      else page += F(" class='secondary'");
      if (button.radioLabel) {
        page += F(" data-phone-label='");
        page += button.label;
        page += F("' data-radio-label='");
        page += button.radioLabel;
        page += '\'';
      }
      if (!(view.actions & button.action)) page += F(" disabled");
      page += '>';
      page += radioMode && button.radioLabel ? button.radioLabel : button.label;
      page += F("</button>");
    }
    page += F("</form>");
  }
  page += F("<p id='playback-message' class='player-feedback' role='status'></p>"
            "<p id='playback-connection' class='status-error' role='status' hidden>"
            "暂时连不上设备，正在重试。</p>");
  if (!receiver) page += F("<a class='button secondary' href='/playback/playlist'>导入歌单</a>");
  page += F("</section>");
  if (!receiver) {
    page += F("<section id='playback-phone-guide'");
    if (radioMode || playlistFetchPending() || !view.playlistTrack.isEmpty() || !strcmp(view.status, "播放中") ||
        !strcmp(view.status, "已暂停")) page += F(" hidden");
    page += F("><h2>用手机投播</h2><ol class='steps'>"
              "<li>把手机和设备连到同一个 Wi-Fi。</li>"
              "<li>打开支持投播的音乐软件，点击「投播」或「DLNA」。</li>"
              "<li>选择 <strong>");
    page += escapeHtml(m_name);
    page += F("</strong>，开始播放。</li></ol></section>");
  }
  if (radioAvailable) {
    page += F("<div id='radio-catalog' data-daily='true'");
    if (!radioMode) page += F(" hidden");
    page += F("><section><h2>电台列表</h2><p class='muted' role='status'>正在加载…</p>"
              "<noscript><a href='/radio'>打开电台列表</a></noscript></section></div>"
              "<script src='/assets/radio-import.js' defer></script>");
  }
  page += F("<script src='/assets/playback.js' defer></script>");
  LanDeckWebUi::end(page);
  m_server.sendHeader("Cache-Control", "no-store");
  m_server.sendHeader("X-Frame-Options", "DENY");
  m_server.send(200, "text/html; charset=utf-8", page);
}
