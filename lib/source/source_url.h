// URL decoding and network I/O belong to the decoder task. Control publishes
// only the latest command and reads a short, generation-consistent snapshot.
#pragma once

#include "source.h"
#include <Audio.h>
#include <atomic>

class SourceURL : public Source {
public:
  SourceURL(int bck, int ws, int data, bool bypassI2SDrain = false);

  void setCallback(SourcePCMCallback cb) override { m_cb = cb; }
  void setEofCallback(SourceEofCallback cb) override { m_eofCb = cb; }
  bool canPlay(const char* url) const override;
  bool play(const char* url) override;
  void stop() override;
  void pause() override { m_userPaused.store(true); }
  void resume() override { m_userPaused.store(false); }
  void suspendNetwork() override;
  bool resumeNetwork(const char* url, bool live) override;
  void clearNetworkSuspension() override { m_networkSuspended.store(false); }
  bool networkSuspended() const override { return m_networkSuspended.load(); }
  bool seek(uint32_t targetSec) override;
  void setVolume(int volume) override { m_volume.store(constrain(volume, 0, 21)); }
  void setLiveRecoveryManaged(bool enabled) override { m_liveRecoveryManaged.store(enabled); }
  void manageCurrentLive(uint32_t current) override { m_manageLiveGeneration.store(current); }
  void setOpenDeferred(bool defer) override { m_openDeferred.store(defer); }
  void setInputBufferPSRAM(uint32_t bytes) { m_inBufPSRAM = bytes; }

  void loop() override { service(true); }
  // Drain commands even if the PCM buffer is full or the host network is disabled.
  void service(bool decodeAllowed);
  bool acceptsDecoderPCM() const;
  uint32_t decoderGeneration() const { return m_decoderGeneration; }
  uint32_t generation() const override { return m_generation.load(); }

  bool isRunning() override;
  int channels() override { return status().channels; }
  uint32_t sampleRate() override { return status().sampleRate; }
  uint32_t durationSec() override { return status().duration; }
  uint32_t positionSec() override;
  uint32_t bufferedBytes() override { return status().bufferedBytes; }
  bool userPaused() const { return m_userPaused.load(); }
  bool completed() const override { return status().completed; }
  bool completedFor(uint32_t generation) const;
  bool hasDecodedAudio() const override { return status().hasDecoded; }
  uint32_t lastDecodedPcmMs() const override { return status().lastPcmMs; }
  uint32_t lastOutputPcmMs() const override { return status().lastOutputPcmMs; }
  uint32_t outputBacklogBytes() const override { return status().outputBacklog; }
  bool connectionPending() const override { return status().pending; }
  bool connectionFailed() const override { return status().failed; }
  StreamKind streamKind() const override { return status().streamKind; }
  String streamStationName() const override { return status().stationName; }

  // Called in decoder context by the library hooks.
  bool onPCM(const int16_t* pcm, uint16_t samples);
  void onEof();
  // Superseded I2S writes cannot update the new track's position or buffer level.
  void reportOutput(uint32_t generation, uint32_t frames, uint32_t backlog);

private:
  static constexpr size_t UrlCapacity = 1024 - 10;
  enum class Action : uint8_t { None, Play, Stop, Seek, ResumeRange };
  struct Command {
    Action action = Action::None;
    uint32_t generation = 0;
    uint32_t target = 0;
    bool managedLive = false;
    char url[UrlCapacity];
  };
  struct Status {
    uint32_t sampleRate = 44100;
    uint32_t duration = 0;
    uint32_t lastPcmMs = 0;
    uint32_t lastOutputPcmMs = 0;
    uint32_t bufferedBytes = 0;
    uint32_t outputBacklog = 0;
    int channels = 2;
    StreamKind streamKind = StreamKind::Unknown;
    char stationName[65] = {};
    bool pending = false;
    bool running = false;
    bool failed = false;
    bool completed = false;
    bool canSeek = false;
    bool hasDecoded = false;
  };

  Status status() const;
  uint32_t advanceGeneration();  // holds m_stateMux
  void queueOpen(const char* url, size_t length);  // holds m_stateMux
  bool queueSeek(uint32_t targetSec, uint32_t expectedGeneration);
  void applyCommand(const Command& command);
  void publishDecoderStatus(uint32_t generation);
  void recoverFileStall(uint32_t generation, uint32_t now);

  Audio m_audio;
  SourcePCMCallback m_cb = nullptr;
  SourceEofCallback m_eofCb = nullptr;
  int m_bck, m_ws, m_data;
  uint32_t m_inBufPSRAM = 4 * 1024 * 1024;
  mutable portMUX_TYPE m_stateMux = portMUX_INITIALIZER_UNLOCKED;
  Command m_pending;
  Status m_status;
  uint64_t m_decodedFrames = 0;
  uint64_t m_outputFrames = 0;
  bool m_outputEnabled = false;

  std::atomic<uint32_t> m_generation{1};  // zero is reserved for absent events
  std::atomic<int> m_volume{12};
  std::atomic<bool> m_userPaused{false};
  std::atomic<bool> m_liveRecoveryManaged{false};
  std::atomic<uint32_t> m_manageLiveGeneration{0};
  std::atomic<bool> m_openDeferred{false};
  std::atomic<bool> m_networkSuspended{false};
  std::atomic<bool> m_suspendRequested{false};

  // The rest is exclusively owned by the decoder task.
  uint32_t m_decoderGeneration = 0;
#if defined(LOG_LEVEL) && LOG_LEVEL >= 2
  uint8_t m_tracedHttpRequests = 0;
#endif
  uint32_t m_openedAt = 0;
  uint32_t m_lastRecoverMs = 0;
  int m_appliedVolume = -1;
  bool m_audioStarted = false;
  bool m_decoderReady = false;
  bool m_libPaused = false;
  bool m_seekPending = false;
  bool m_managedLive = false;
};
