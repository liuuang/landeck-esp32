#include "control.h"
#include "logx.h"
#include <cstring>

namespace {
String stationNameFromHost(const String& url) {
  const unsigned start = url.startsWith("https://") ? 8 : 7;
  unsigned end = start;
  while (end < url.length() && end - start < RadioCatalog::MaxNameBytes &&
         url[end] != '/' && url[end] != ':') {
    ++end;
  }
  return url.substring(start, end);
}
}

bool ControlPanel::beginDirectUrl(const String& input, String& error) {
  if (playbackBlocked() || !m_src) {
    error = "播放暂不可用。";
    return false;
  }
  String url = input;
  url.trim();
  const size_t scheme = url.startsWith("https://") ? 8 : url.startsWith("http://") ? 7 : 0;
  if (!scheme || url.length() <= scheme || url.indexOf('\r') >= 0 ||
      url.indexOf('\n') >= 0 || !startTrack(url, PlaybackOrigin::Direct)) {
    error = "请输入有效的 HTTP(S) 音频地址。";
    return false;
  }
  return true;
}

uint32_t ControlPanel::directStationSession() const {
  return m_src && m_origin == PlaybackOrigin::Direct && !m_userStopped
      ? m_directSession : 0;
}

const char* ControlPanel::directStationState() const {
  if (!directStationSession()) return "none";
  if (m_src->connectionFailed()) return "connection-failed";
  if (!m_radio) return m_src->connectionPending() ? "checking" : "none";
  if (m_radio->containsUrl(m_lastURI)) return "saved";
  if (m_src->streamKind() == Source::StreamKind::Finite || m_src->completed()) return "finite";
  if (!m_src->hasDecodedAudio()) return "checking";
  if (m_directSave == DirectStationSave::Failed || !RadioCatalog::validUrl(m_lastURI)) return "failed";
  if (m_src->streamKind() == Source::StreamKind::Live && m_directSave == DirectStationSave::Pending) return "checking";
  return "unknown";
}

RadioCatalog::Result ControlPanel::storePlayingStation(bool select) {
  using Result = RadioCatalog::Result;
  if (!RadioCatalog::validUrl(m_lastURI)) return Result::Invalid;
  if (!select && m_radio->containsUrl(m_lastURI)) return Result::Ok;
  RadioCatalog::Station station;
  station.url = m_lastURI;
  station.name = m_src->streamStationName();
  const auto save = [&]() {
    return select ? m_radio->selectOrAdd(station) : m_radio->add(&station, 1);
  };
  if (!station.name.isEmpty()) {
    const Result named = save();
    if (named != Result::Invalid) return named;
  }
  station.name = stationNameFromHost(m_lastURI);
  return save();
}

bool ControlPanel::saveDirectStation(uint32_t expectedSession, String& error) {
  if (!m_radio || !expectedSession || expectedSession != directStationSession() || playbackBlocked()) {
    error = "当前音源已切换，请刷新播放状态。";
    return false;
  }
  const char* state = directStationState();
  if (strcmp(state, "saved") == 0) return true;
  if (strcmp(state, "unknown") != 0 && strcmp(state, "failed") != 0) {
    error = "当前音源暂不可添加为电台。";
    return false;
  }
  using Result = RadioCatalog::Result;
  const Result result = storePlayingStation(false);
  if (result == Result::Ok || result == Result::Duplicate) {
    m_directSave = DirectStationSave::Saved;
    return true;
  }
  m_directSave = DirectStationSave::Failed;
  if (result == Result::Full) error = "电台列表已满，请删除一项后重试。";
  else if (result == Result::Invalid) error = "此音频地址无法保存为电台，地址最多 384 字节。";
  else error = "暂时无法保存电台，请重试。";
  return false;
}

void ControlPanel::tickDirectStation() {
  if (!m_radio || !directStationSession() || m_directSave != DirectStationSave::Pending || m_paused ||
      m_src->streamKind() != Source::StreamKind::Live || m_src->connectionFailed() ||
      !m_src->isRunning() || !m_src->hasDecodedAudio() || m_src->positionSec() == 0) return;
  using Result = RadioCatalog::Result;
  const Result result = storePlayingStation(false);
  m_directSave = result == Result::Ok || result == Result::Duplicate
      ? DirectStationSave::Saved : DirectStationSave::Failed;
}

void ControlPanel::tickLiveRadioCast() {
  if (!m_radio || !m_src || m_origin != PlaybackOrigin::Phone || m_paused || m_userStopped ||
      !m_playlist.empty() || !m_nextURI.isEmpty() || !m_pendingNext.isEmpty() ||
      m_src->streamKind() != Source::StreamKind::Live || m_src->durationSec() ||
      m_src->connectionFailed() || !sourceOutputActive() || !m_src->positionSec()) return;

  const uint32_t generation = m_src->generation();
  if (m_liveCastCheckedGeneration == generation) return;
  m_liveCastCheckedGeneration = generation;
  if (storePlayingStation(true) != RadioCatalog::Result::Ok) {
    LOGW("[RADIO] Could not save live phone stream, keeping current cast");
    return;
  }

  // The decoder and output tasks keep playing the same generation.
  m_src->setLiveRecoveryManaged(true);
  m_src->manageCurrentLive(generation);
  clearRadioReturn();
  resetRadioRecovery();
  m_radioCastOwner = m_castOwner;
  m_phoneURI = "";
  m_previousURI = "";
  m_origin = PlaybackOrigin::Radio;
  m_radioSelected = true;
  m_transitionUntil = 0;
  sendEventLastChange(avtState());
}
