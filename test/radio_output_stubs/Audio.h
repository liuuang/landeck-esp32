#pragma once

#include <cstdint>

void audio_eof_stream(const char*);

// Replaces only the library boundary. SourceURL must publish and classify
// termination through its own service(), using these decoder signals.
class Audio {
public:
  enum class StreamKind { Unknown, Finite, Live };
  enum class HttpStage { Open, Sent, Header, Body, Range, PreviousClosed };
  inline static Audio* current = nullptr;

  Audio() { current = this; }
  void setExternalPcmOutput(bool) {}
  void setPinout(int, int, int) {}
  void setBufsize(uint32_t, uint32_t) {}
  void setConnectionTimeout(int, int) {}
  void setHandshakeTimeout(int) {}
  void setRequestCancellation(bool (*)(void*), void*) {}
  void setHttpObserver(void (*)(void*, HttpStage, uint32_t), void*) {}
  void setStreamAutoReconnect(bool enabled) { autoReconnect = enabled; }
  void stopWebStream() { running = false; }
  bool connecttohost(const char*) { return running = true; }
  bool resumeWebStreamToSecond(uint32_t, bool) { return running = true; }
  void setVolume(int) {}
  bool pauseResume() { return running = !running; }
  bool isRunning() const { return running; }
  unsigned getAudioFileDuration() const { return kind == StreamKind::Finite ? 60 : 0; }
  unsigned inBufferFilled() const { return 0; }
  bool canResumeWebStream() const { return kind == StreamKind::Finite; }
  StreamKind streamKind() const { return kind; }
  const char* streamStationName() const { return ""; }
  bool webFileBodyComplete() const { return eof; }
  int getSampleRate() const { return 44100; }
  int getChannels() const { return 2; }
  bool resumeAccepted() const { return true; }

  void loop() {
    if (!finished) return;
    running = false;
    if (eof) audio_eof_stream("fixture");
    finished = false;
  }

  StreamKind kind = StreamKind::Live;
  bool running = false;
  bool autoReconnect = true;
  bool finished = false;
  bool eof = false;
};
