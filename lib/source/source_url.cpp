#include "source_url.h"
#include "logx.h"

namespace {
constexpr uint32_t FirstPcmTimeoutMs = 12000;
constexpr uint32_t StallTimeoutMs = 6000;
constexpr uint32_t RecoveryCooldownMs = 10000;
SourceURL* activeSource = nullptr;
}

void audio_eof_stream(const char*) {
  if (activeSource) activeSource->onEof();
}

void codex_audio_callback(int16_t* buffer, uint16_t frames) {
  if (activeSource) activeSource->onPCM(buffer, frames);
}

SourceURL::SourceURL(int bck, int ws, int data, bool bypassI2SDrain) : m_bck(bck), m_ws(ws), m_data(data) {
  activeSource = this;
  m_audio.setExternalPcmOutput(bypassI2SDrain);
}

SourceURL::Status SourceURL::status() const {
  portENTER_CRITICAL(&m_stateMux);
  const Status value = m_status;
  portEXIT_CRITICAL(&m_stateMux);
  return value;
}

uint32_t SourceURL::advanceGeneration() {
  const uint32_t wrapped = m_generation.load() + 1;
  const uint32_t next = wrapped ? wrapped : 1;
  m_generation.store(next);
  return next;
}

void SourceURL::queueOpen(const char* url, size_t length) {
  m_pending.action = Action::Play;
  m_pending.managedLive = m_liveRecoveryManaged.load();
  memcpy(m_pending.url, url, length + 1);
  m_status = {};
  m_status.pending = true;
  m_decodedFrames = m_outputFrames = 0;
  m_pending.generation = advanceGeneration();
}

bool SourceURL::canPlay(const char* url) const {
  return url && *url && strnlen(url, UrlCapacity) < UrlCapacity;
}

bool SourceURL::play(const char* url) {
  if (!canPlay(url)) return false;
  const size_t length = strlen(url);

  portENTER_CRITICAL(&m_stateMux);
  queueOpen(url, length);
  m_userPaused.store(false);
  portEXIT_CRITICAL(&m_stateMux);
  return true;
}

void SourceURL::stop() {
  portENTER_CRITICAL(&m_stateMux);
  m_pending.action = Action::Stop;
  m_status = {};
  m_decodedFrames = m_outputFrames = 0;
  m_userPaused.store(false);
  m_pending.generation = advanceGeneration();
  portEXIT_CRITICAL(&m_stateMux);
}

void SourceURL::suspendNetwork() {
  portENTER_CRITICAL(&m_stateMux);
  m_networkSuspended.store(true);
  m_suspendRequested.store(true);
  if (m_pending.action != Action::Stop) m_pending.action = Action::None;
  // The I2S task can still emit queued PCM and report its position in this generation.
  m_status.pending = m_status.running = m_status.failed = false;
  m_status.bufferedBytes = 0;
  portEXIT_CRITICAL(&m_stateMux);
}

bool SourceURL::resumeNetwork(const char* url, bool live) {
  const size_t length = url ? strnlen(url, UrlCapacity) : 0;
  portENTER_CRITICAL(&m_stateMux);
  const uint64_t emitted = m_outputEnabled ? m_outputFrames : m_decodedFrames;
  const bool reopen = live || emitted == 0;
  const bool allowed = networkSuspended() && length && length < UrlCapacity &&
                       !m_status.completed && (reopen || m_status.canSeek);
  if (allowed && reopen) {
    queueOpen(url, length);
  } else if (allowed) {
    m_pending.action = Action::ResumeRange;
    m_pending.target = min(static_cast<uint32_t>(emitted / m_status.sampleRate), m_status.duration);
    m_pending.generation = advanceGeneration();
    m_status.pending = true;
    m_status.running = m_status.failed = m_status.hasDecoded = false;
    m_status.lastPcmMs = m_status.lastOutputPcmMs = m_status.bufferedBytes = m_status.outputBacklog = 0;
    m_decodedFrames = m_outputFrames = uint64_t(m_pending.target) * m_status.sampleRate;
  }
  clearNetworkSuspension();
  portEXIT_CRITICAL(&m_stateMux);
  return allowed;
}

bool SourceURL::queueSeek(uint32_t targetSec, uint32_t expectedGeneration) {
  portENTER_CRITICAL(&m_stateMux);
  const bool allowed = generation() == expectedGeneration && !networkSuspended() && !m_status.pending &&
                       m_status.canSeek && m_status.duration;
  if (allowed) {
    m_pending.action = Action::Seek;
    m_pending.target = min(targetSec, m_status.duration);
    m_status.pending = true;
    m_status.running = m_status.failed = m_status.completed = false;
    m_status.lastPcmMs = m_status.lastOutputPcmMs = m_status.bufferedBytes = m_status.outputBacklog = 0;
    m_decodedFrames = m_outputFrames = uint64_t(m_pending.target) * m_status.sampleRate;
    m_pending.generation = advanceGeneration();
  }
  portEXIT_CRITICAL(&m_stateMux);
  return allowed;
}

bool SourceURL::seek(uint32_t targetSec) {
  return queueSeek(targetSec, generation());
}

void SourceURL::applyCommand(const Command& command) {
#if LOG_LEVEL >= 2
  const uint32_t previous = m_decoderGeneration;
  const char* action = command.action == Action::Play ? "play" : command.action == Action::Stop ? "stop" :
                       command.action == Action::Seek ? "seek" : "resume_range";
  LOGD("[TL] us=%u gen=%u stage=source_apply op=%s previous=%u target=%u\n", (unsigned)micros(),
       (unsigned)command.generation, action, (unsigned)previous,
       (unsigned)(command.action == Action::Play || command.action == Action::Stop ? 0 : command.target));
  m_tracedHttpRequests = 0;
#endif
  m_decoderReady = false;
  m_decoderGeneration = command.generation;
  m_libPaused = m_seekPending = false;
  if (command.action == Action::Stop) {
    if (m_audioStarted) m_audio.stopWebStream();
    LOGD("[TL] us=%u gen=%u stage=old_http_closed\n", (unsigned)micros(), (unsigned)command.generation);
    return;
  }

  if (!m_audioStarted) {
    m_audio.setPinout(m_bck, m_ws, m_data);
    m_audio.setBufsize(0, m_inBufPSRAM);
    m_audio.setConnectionTimeout(4000, 5000);
    m_audio.setHandshakeTimeout(5);
    m_audio.setRequestCancellation([](void* context) {
      const auto* source = static_cast<SourceURL*>(context);
      return source->decoderGeneration() != source->generation() || source->networkSuspended() ||
             source->m_suspendRequested.load();
    }, this);
#if LOG_LEVEL >= 2
    m_audio.setHttpObserver([](void* context, Audio::HttpStage stage, uint32_t detail) {
      auto* source = static_cast<SourceURL*>(context);
      if (source->decoderGeneration() != source->generation() || source->networkSuspended()) return;
      const char* name;
      switch (stage) {
        case Audio::HttpStage::Open:
          if (source->m_tracedHttpRequests != UINT8_MAX) ++source->m_tracedHttpRequests;
          name = detail ? "range_open" : "http_open";
          break;
        case Audio::HttpStage::Sent: name = "http_request_sent"; break;
        case Audio::HttpStage::Header: name = "http_header"; break;
        case Audio::HttpStage::Body: name = "http_first_body"; break;
        case Audio::HttpStage::Range: name = "range_accepted"; break;
        case Audio::HttpStage::PreviousClosed: name = "old_http_closed"; break;
        default: return;
      }
      // Bound redirects, HLS segments and library-level retries per decoder generation.
      if (source->m_tracedHttpRequests <= 8) {
        LOGD("[TL] us=%u gen=%u stage=%s request=%u detail=%u\n", (unsigned)micros(),
             (unsigned)source->decoderGeneration(), name, (unsigned)source->m_tracedHttpRequests, (unsigned)detail);
      }
    }, this);
#endif
    m_audioStarted = true;
  }

  bool connected;
  if (command.action == Action::Play) {
    m_managedLive = command.managedLive;
    m_lastRecoverMs = 0;
    m_audio.setStreamAutoReconnect(!m_managedLive);
    m_audio.stopWebStream();
    LOGD("[TL] us=%u gen=%u stage=old_http_closed\n", (unsigned)micros(), (unsigned)command.generation);
    connected = m_audio.connecttohost(command.url);
  } else {
    connected = m_audio.resumeWebStreamToSecond(command.target, command.action == Action::ResumeRange);
    m_seekPending = connected;
  }

  if (command.generation != generation() || networkSuspended() || m_suspendRequested.load()) {
    m_audio.stopWebStream();
    LOGD("[TL] us=%u gen=%u stage=source_cancelled current=%u\n", (unsigned)micros(),
         (unsigned)command.generation, (unsigned)generation());
    return;
  }
  if (!connected) m_audio.stopWebStream();
  if (!connected) LOGD("[TL] us=%u gen=%u stage=source_open_failed\n", (unsigned)micros(), (unsigned)command.generation);
  m_decoderReady = connected;
  m_openedAt = millis();
  portENTER_CRITICAL(&m_stateMux);
  if (command.generation == generation() && !networkSuspended() && !m_suspendRequested.load()) {
    m_status.pending = connected && m_seekPending;
    m_status.running = connected;
    m_status.failed = !connected;
  }
  portEXIT_CRITICAL(&m_stateMux);
}

void SourceURL::service(bool decodeAllowed) {
  Command command;
  portENTER_CRITICAL(&m_stateMux);
  const bool closeTransport = m_suspendRequested.exchange(false);
  const bool holdOpen = m_pending.action == Action::Play && m_openDeferred.load();
  if ((!networkSuspended() && !holdOpen) || m_pending.action == Action::Stop) command.action = m_pending.action;
  if (command.action != Action::None) {
    command.generation = m_pending.generation;
    command.target = m_pending.target;
    command.managedLive = m_pending.managedLive;
    if (command.action == Action::Play) {
      memcpy(command.url, m_pending.url, strlen(m_pending.url) + 1);
    }
    m_pending.action = Action::None;
  }
  portEXIT_CRITICAL(&m_stateMux);

  if (closeTransport) {
    m_decoderReady = m_libPaused = m_seekPending = false;
    if (m_audioStarted) m_audio.stopWebStream();
    LOGD("[TL] us=%u gen=%u stage=http_suspended\n", (unsigned)micros(), (unsigned)m_decoderGeneration);
  }

  const int volume = m_volume.load();
  if (volume != m_appliedVolume) {
    m_audio.setVolume(volume);
    m_appliedVolume = volume;
  }
  if (command.action != Action::None && command.generation == generation()) applyCommand(command);
  if (!acceptsDecoderPCM()) return;

  const uint32_t current = m_decoderGeneration;
  if (!m_managedLive && m_manageLiveGeneration.load() == current) {
    m_managedLive = true;
    m_audio.setStreamAutoReconnect(false);
  }
  const bool paused = userPaused();
  if (!paused && m_libPaused) {
    m_audio.pauseResume();
    m_libPaused = false;
    m_openedAt = millis();
  }
  if (paused && !m_libPaused && m_audio.isRunning()) m_libPaused = m_audio.pauseResume();
  if (decodeAllowed && !m_libPaused && current == generation()) m_audio.loop();
  if (current != generation() || networkSuspended() || m_suspendRequested.load()) {
    LOGD("[TL] us=%u gen=%u stage=source_superseded current=%u\n", (unsigned)micros(),
         (unsigned)current, (unsigned)generation());
    return;
  }

  if (paused && !m_libPaused && m_audio.isRunning()) m_libPaused = m_audio.pauseResume();
  const uint32_t now = millis();
  if (decodeAllowed && !paused && !status().lastPcmMs && now - m_openedAt >= FirstPcmTimeoutMs) {
    m_audio.stopWebStream();
  }
  publishDecoderStatus(current);
  if (!m_audio.isRunning() && !m_libPaused) {
    m_decoderReady = false;
    m_audio.stopWebStream();
  }
  if (decodeAllowed && !paused && !m_managedLive && m_decoderReady) recoverFileStall(current, now);
}

void SourceURL::publishDecoderStatus(uint32_t current) {
  const bool running = m_audio.isRunning();
  const uint32_t duration = m_audio.getAudioFileDuration();
  const uint32_t buffered = m_audio.inBufferFilled();
  const bool canSeek = m_audio.canResumeWebStream();
  const Audio::StreamKind kind = m_audio.streamKind();
  portENTER_CRITICAL(&m_stateMux);
  if (current == generation() && !networkSuspended() && !m_suspendRequested.load()) {
    m_status.running = running;
    m_status.bufferedBytes = buffered;
    if (duration) m_status.duration = duration;
    if (kind == Audio::StreamKind::Finite || duration) {
      m_status.streamKind = StreamKind::Finite;
      m_status.stationName[0] = '\0';
    } else if (m_status.streamKind != StreamKind::Finite) {
      m_status.streamKind = kind == Audio::StreamKind::Live ? StreamKind::Live : StreamKind::Unknown;
      strcpy(m_status.stationName, m_audio.streamStationName());
    }
    if (!m_seekPending) m_status.canSeek = !m_managedLive && canSeek;
    if (!running && !m_libPaused && !m_status.completed) {
      m_status.pending = false;
      m_status.failed = true;
    }
  }
  portEXIT_CRITICAL(&m_stateMux);
}

void SourceURL::recoverFileStall(uint32_t current, uint32_t now) {
  const Status playback = status();
  if (!playback.canSeek || playback.outputBacklog || !playback.lastPcmMs ||
      int32_t(now - playback.lastPcmMs) < int32_t(StallTimeoutMs) ||
      (m_lastRecoverMs && now - m_lastRecoverMs < RecoveryCooldownMs)) return;

  const uint32_t seconds = positionSec();
  if (!seconds) return;
  // A dropped connection near the end remains a failure unless the whole HTTP body arrived.
  if (m_audio.webFileBodyComplete() && playback.duration && seconds + 2 >= playback.duration) {
    m_audio.stopWebStream();
    onEof();
    return;
  }
  if (queueSeek(seconds, current)) {
    m_lastRecoverMs = now;
    LOGD("[SRC] MP3 stalled, resuming at %us\n", static_cast<unsigned>(seconds));
  }
}

bool SourceURL::acceptsDecoderPCM() const {
  return m_decoderReady && m_decoderGeneration == generation() && !networkSuspended() &&
         !m_suspendRequested.load();
}

bool SourceURL::onPCM(const int16_t* pcm, uint16_t samples) {
  const uint32_t current = m_decoderGeneration;
  if (!samples || !acceptsDecoderPCM()) return false;
  const uint32_t rate = m_audio.getSampleRate();
  const int channels = m_audio.getChannels();
  const uint32_t now = millis();
  const bool resetPosition = m_seekPending && !m_audio.resumeAccepted();
  m_seekPending = false;

  portENTER_CRITICAL(&m_stateMux);
  const bool accepted = current == generation() && !networkSuspended() && !m_suspendRequested.load();
#if LOG_LEVEL >= 2
  const bool firstPcm = accepted && !m_status.lastPcmMs;
#endif
  if (accepted) {
    if (resetPosition) m_decodedFrames = m_outputFrames = 0;
    if (rate >= 8000 && rate <= 192000) m_status.sampleRate = rate;
    m_status.channels = channels == 1 ? 1 : 2;
    m_status.pending = false;
    m_status.hasDecoded = true;
    m_status.lastPcmMs = now ? now : 1;
    m_decodedFrames += samples;
  }
  portEXIT_CRITICAL(&m_stateMux);
#if LOG_LEVEL >= 2
  if (firstPcm) {
    LOGD("[TL] us=%u gen=%u stage=first_pcm frames=%u rate=%u fallback=%u\n", (unsigned)micros(),
         (unsigned)current, (unsigned)samples, (unsigned)rate, (unsigned)resetPosition);
  }
#endif
  if (accepted && m_cb && acceptsDecoderPCM() && !userPaused()) m_cb(pcm, samples);
  return accepted;
}

void SourceURL::onEof() {
  const uint32_t current = m_decoderGeneration;
  if (m_managedLive || !acceptsDecoderPCM()) return;
  portENTER_CRITICAL(&m_stateMux);
  const bool finished = current == generation() && !networkSuspended() && !m_suspendRequested.load() &&
                        m_status.hasDecoded;
  if (finished) {
    m_status.pending = m_status.running = m_status.failed = false;
    m_status.completed = true;
  }
  portEXIT_CRITICAL(&m_stateMux);
  if (finished && m_eofCb) m_eofCb();
}

bool SourceURL::completedFor(uint32_t current) const {
  portENTER_CRITICAL(&m_stateMux);
  const bool complete = current == generation() && m_status.completed;
  portEXIT_CRITICAL(&m_stateMux);
  return complete;
}

bool SourceURL::isRunning() {
  const Status playback = status();
  return playback.pending || playback.running || playback.outputBacklog;
}

uint32_t SourceURL::positionSec() {
  portENTER_CRITICAL(&m_stateMux);
  const Status playback = m_status;
  const uint64_t frames = m_outputEnabled ? m_outputFrames : m_decodedFrames;
  portEXIT_CRITICAL(&m_stateMux);
  if (playback.completed && playback.duration && !playback.outputBacklog) return playback.duration;
  const uint32_t seconds = frames / playback.sampleRate;
  return playback.completed && playback.duration ? min(seconds, playback.duration) : seconds;
}

void SourceURL::reportOutput(uint32_t current, uint32_t frames, uint32_t backlog) {
  const uint32_t now = frames ? millis() : 0;
  portENTER_CRITICAL(&m_stateMux);
  if (current == generation()) {
    m_outputEnabled = true;
    m_outputFrames += frames;
    if (frames) m_status.lastOutputPcmMs = now ? now : 1;
    m_status.outputBacklog = backlog;
  }
  portEXIT_CRITICAL(&m_stateMux);
}
