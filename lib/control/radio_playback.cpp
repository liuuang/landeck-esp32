#include "control.h"
#include "logx.h"
#include "player.h"
#include "radio.h"
#include "settings.h"

namespace {
constexpr uint32_t RadioFirstPcmTimeoutMs = 12000;
constexpr uint32_t RadioStallMs = 6000;
constexpr uint32_t RadioLocalStallMs = 3500;
constexpr uint32_t RadioStableMs = 30000;
constexpr uint32_t RadioRecoveryPcmGapMs = 2500;
constexpr uint32_t RadioRetryDelaysMs[] = {300, 1500, 4000};
constexpr size_t MaxRadioRetries = sizeof(RadioRetryDelaysMs) / sizeof(RadioRetryDelaysMs[0]);
}

void ControlPanel::attachRadio(RadioCatalog& radio, bool allowBootAutoPlay) {
  m_radio = &radio;
  m_radioSelected = radio.radioMode();
  if (m_radioSelected && allowBootAutoPlay) requestRadioPlayback();
}

bool ControlPanel::panelRadioAvailable() const {
  return m_radio && m_src;
}

bool ControlPanel::panelRadioHasStations() const {
  return panelRadioAvailable() && m_radio->count() != 0;
}

String ControlPanel::panelRadioStationName() const {
  RadioCatalog::Station station;
  if (!panelRadioHasStations()) return {};
  const int index = m_radio->indexOf(m_radio->selectedId());
  return index >= 0 && m_radio->station(index, station) ? station.name : String();
}

bool ControlPanel::panelSetRadioMode(bool radio) {
  if (!panelRadioAvailable() || playbackBlocked() || !m_radio->setSelection(radio, "")) return false;
  if (radio) {
    requestRadioPlayback();
  } else {
    m_radioSelected = false;
    m_radioStartPending = false;
    resetRadioRecovery();
    if (m_origin == PlaybackOrigin::Radio && !m_userStopped) stopPlayback();
  }
  return true;
}

bool ControlPanel::panelSelectRadio(const String& id) {
  if (id.isEmpty() || !panelRadioHasStations() || playbackBlocked() ||
      !m_radio->setSelection(true, id)) return false;
  requestRadioPlayback();
  return true;
}

RadioCatalog::Result ControlPanel::removeRadioStations(const String* ids, size_t count) {
  if (!panelRadioAvailable()) return RadioCatalog::Result::Missing;
  const String selected = m_radio->selectedId();
  const auto result = m_radio->removeMany(ids, count);
  if (result == RadioCatalog::Result::Ok && selected != m_radio->selectedId() && m_radioSelected)
    stopPlayback();
  return result;
}

bool ControlPanel::stepRadioStation(int direction) {
  if (!panelRadioHasStations()) return false;
  const int count = m_radio->count();
  const int current = m_radio->indexOf(m_radio->selectedId());
  const int index = current < 0 ? 0 : (current + direction + count) % count;
  RadioCatalog::Station station;
  return m_radio->station(index, station) && panelSelectRadio(station.id);
}

void ControlPanel::requestRadioPlayback() {
  cancelPlaylistFetch();
  const bool releasePhone = !m_radioSelected && m_origin != PlaybackOrigin::Radio && !m_lastURI.isEmpty();
  if (!m_lastURI.isEmpty() && !m_userStopped) stopPlayback();
  else resetRadioRecovery();
  m_nextURI = "";
  m_pendingNext = "";
  m_castRadioPending = false;
  m_radioSelected = true;
  m_radioStartPending = panelRadioHasStations();
  if (releasePhone) sendEventLastChange("NO_MEDIA_PRESENT");
}

void ControlPanel::resetRadioRecovery() {
  m_radioOpening = false;
  m_radioFailed = false;
  m_radioRetryPending = false;
  m_radioRetryCount = 0;
  m_radioRetryAt = 0;
  m_radioPcmDeadline = 0;
  m_radioStableSince = 0;
  m_radioRecoveryPcm = 0;
  m_radioDrainSince = 0;
}

void ControlPanel::failRadio(uint32_t now, const char* reason) {
  const uint32_t generation = m_src->generation();
  stopPlayback();
  m_radioFailed = true;
  LOGW("[RADIO] gen=%u %lu ms stopped: %s (%s)\n", unsigned(generation), (unsigned long)now,
       reason, m_radio->selectedId().c_str());
}

void ControlPanel::retryRadio(uint32_t now, const char* reason) {
  if (m_radioRetryCount >= MaxRadioRetries) {
    failRadio(now, reason);
    return;
  }

  m_radioOpening = false;
  m_radioRetryPending = true;
  const uint32_t delayMs = RadioRetryDelaysMs[m_radioRetryCount];
  m_radioRetryAt = now + delayMs;
  m_radioPcmDeadline = 0;
  m_radioStableSince = 0;
  m_radioRecoveryPcm = 0;
  m_radioDrainSince = 0;
  m_transitionUntil = 0;
  const uint32_t generation = m_src->generation();
  m_src->stop();
  sendClrAll();
  LOGD("[RADIO] gen=%u %lu ms station=%s: %s; retry in %lu ms (%u/%u)\n",
       unsigned(generation), (unsigned long)now, m_radio->selectedId().c_str(), reason,
       (unsigned long)delayMs, unsigned(m_radioRetryCount + 1), unsigned(MaxRadioRetries));
}

bool ControlPanel::radioOutputDraining(uint32_t now, bool terminal) {
  const uint32_t backlog = m_src->outputBacklogBytes();
  bool busy = backlog != 0;
  if (m_player) {
    const auto output = m_player->stats();
    // Terminal states drain below-watermark samples. A decoder stall can leave
    // residual samples waiting for refill, so only protect active output there.
    busy = output.pendingBytes || (terminal ? busy || output.ringBytes : output.playing);
  }
  if (!busy) {
    m_radioDrainSince = 0;
    return false;
  }
  if (!m_radioDrainSince) m_radioDrainSince = now ? now : 1;
  const uint32_t lastWrite = m_src->lastOutputPcmMs();
  if (int32_t(now - m_radioDrainSince) < int32_t(RadioLocalStallMs) ||
      (lastWrite && int32_t(now - lastWrite) < int32_t(RadioLocalStallMs))) return true;

  // A short write counts as progress. A retained zero-write block cannot
  // prevent recovery forever when the output task no longer consumes it.
  m_radioDrainSince = 0;
  LOGW("[RADIO] gen=%u %lu ms output drain stalled (backlog=%u B)\n",
       unsigned(m_src->generation()), (unsigned long)now, unsigned(backlog));
  return false;
}

void ControlPanel::tickRadio() {
  const uint32_t now = millis();
  if (m_castRadioPending) {
    const uint32_t waitMs = m_set ? uint32_t(m_set->castRadioDelaySeconds()) * 1000 : 0;
    if (!waitMs || !panelRadioHasStations()) {
      m_castRadioPending = false;
    } else if (now - m_phoneEndedAt >= waitMs) {
      m_castRadioPending = false;
      panelSetRadioMode(true);
    }
  }
  if (!m_radioSelected || !panelRadioHasStations()) return;
  const bool retryDue = m_radioRetryPending && int32_t(now - m_radioRetryAt) >= 0;
  if (m_radioStartPending || retryDue) {
    m_radioStartPending = false;
    m_radioRetryPending = false;
    if (retryDue) ++m_radioRetryCount;
    RadioCatalog::Station station;
    const int index = m_radio->indexOf(m_radio->selectedId());
    if (index < 0 || !m_radio->station(index, station)) {
      failRadio(now, "station missing");
      return;
    }
    if (!startTrack(station.url, PlaybackOrigin::Radio, false)) {
      retryRadio(now, "play request rejected");
      return;
    }
    m_radioOpening = true;
    m_radioPcmDeadline = 0;
    return;
  }
  if (m_radioRetryPending || m_origin != PlaybackOrigin::Radio || m_userStopped || m_paused)
    return;

  const bool failed = m_src->connectionFailed();
  const uint32_t lastPcm = m_src->lastDecodedPcmMs();
  if (m_radioOpening) {
    if (lastPcm) {
      m_radioOpening = false;
      m_transitionUntil = 0;
      m_radioStableSince = m_radioRecoveryPcm = lastPcm;
    } else if (failed) {
      retryRadio(now, "connection failed before PCM");
    } else if (!m_radioPcmDeadline) {
      m_radioPcmDeadline = now + RadioFirstPcmTimeoutMs;
      if (!m_radioPcmDeadline) m_radioPcmDeadline = 1;
    } else if (int32_t(now - m_radioPcmDeadline) >= 0) {
      retryRadio(now, "first PCM timed out");
    }
    return;
  }

  const int32_t pcmAge = static_cast<int32_t>(now - lastPcm);
  const bool stalled = lastPcm && pcmAge >= int32_t(m_player ? RadioLocalStallMs : RadioStallMs);
  if (failed || stalled) {
    m_radioStableSince = m_radioRecoveryPcm = 0;
    if (!failed && m_src->lastDecodedPcmMs() != lastPcm) return;
    if (radioOutputDraining(now, failed)) return;
    retryRadio(now, failed ? "connection lost" : "no decoded PCM");
    return;
  }
  m_radioDrainSince = 0;
  if (!m_radioRetryCount || !lastPcm) return;

  if (pcmAge >= int32_t(RadioRecoveryPcmGapMs)) {
    m_radioStableSince = m_radioRecoveryPcm = 0;
    return;
  }
  if (!m_radioStableSince ||
      int32_t(lastPcm - m_radioRecoveryPcm) >= int32_t(RadioRecoveryPcmGapMs)) {
    m_radioStableSince = lastPcm;
  }
  m_radioRecoveryPcm = lastPcm;
  if (int32_t(lastPcm - m_radioStableSince) >= int32_t(RadioStableMs)) {
    m_radioRetryCount = 0;
    LOGD("[RADIO] gen=%u %lu ms station=%s: stable PCM, retry budget restored\n",
         unsigned(m_src->generation()), (unsigned long)now, m_radio->selectedId().c_str());
  }
}
