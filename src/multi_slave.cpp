#include "role_runtime.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include "audio_level.h"
#include "i2s_dac.h"
#include "logx.h"
#include "pcm_packet.h"
#include "pcm_write_progress.h"
#include "pcmbuf.h"
#include "tuning.h"

namespace LanDeckReceiver {
namespace {
constexpr int BckPin = 21;
constexpr int WsPin = 19;
constexpr int DataPin = 20;
constexpr int MclkPin = 47;
constexpr i2s_port_t ReceiverPort = I2S_NUM_0;
constexpr uint32_t RingBytes = 4 * 1024 * 1024;
constexpr uint32_t DefaultSampleRate = 44100;
constexpr uint32_t SequenceTimeoutMs = 3000;
constexpr uint32_t PeerTimeoutMs = 8000;
constexpr uint32_t StreamIdleMs = 1500;
constexpr uint32_t BufferTimeoutMs = 4000;

// Odd sessions receive and render audio. Every transition invalidates queued
// network work and makes both socket owners reopen on the next connection.
std::atomic<uint32_t> networkSession{0};
std::atomic<bool> ready{false};
std::atomic<uint32_t> masterAddress{0};
std::atomic<uint32_t> lastAudioAt{0};
std::atomic<uint32_t> requestedRate{0};
std::atomic<uint32_t> currentRate{DefaultSampleRate};
std::atomic<uint32_t> delayMs{0};
std::atomic<int> volume{DefaultVolumePct};
std::atomic<bool> paused{false};
std::atomic<bool> outputActive{false};
std::atomic<bool> resetOutput{false};
std::atomic<uint32_t> pendingBytes{0};
std::atomic<uint32_t> under{0}, rebufferCount{0}, shortWrites{0}, zeroWrites{0}, outputGapMaxUs{0};
std::atomic<uint32_t> sequenceGaps{0}, offsetGaps{0}, outOfOrder{0}, ringDrops{0};

portMUX_TYPE mediaMux = portMUX_INITIALIZER_UNLOCKED;
PCMBuf ring;
I2SDAC dac;
uint32_t lastClearSequence = 0;  // Protected alongside the receive buffer.
uint32_t pausedAt = 0;

bool isCurrentSession(uint32_t session) {
  return (session & 1U) && networkSession.load() == session;
}

uint32_t bufferedBytes() {
  portENTER_CRITICAL(&mediaMux);
  const uint32_t available = ring.length();
  portEXIT_CRITICAL(&mediaMux);
  return available;
}

void discardAudio() {
  portENTER_CRITICAL(&mediaMux);
  ring.reset();
  portEXIT_CRITICAL(&mediaMux);
}

// Caller owns mediaMux. A new sender or restarted stream starts clean.
void resetStream() {
  ring.reset();
  lastClearSequence = 0;
  requestedRate.store(0);
  paused.store(false);
  pausedAt = 0;
  resetOutput.store(true);
}

uint32_t readAudio(void* output, uint32_t bytes) {
  portENTER_CRITICAL(&mediaMux);
  const uint32_t read = ring.read(output, bytes);
  portEXIT_CRITICAL(&mediaMux);
  return read;
}

void sendHello(WiFiUDP& socket, IPAddress target, uint32_t session) {
  if (isCurrentSession(session) && socket.beginPacket(target, LanDeckNetwork::registrationPort)) {
    socket.print("HELLO slave_s3");
    socket.endPacket();
  }
}

enum class Command { Volume, Delay, Clear, Rate, Pause, Resume, Unknown };

void handleControl(const char* message, uint32_t sender, uint32_t session) {
  Command command = Command::Unknown;
  unsigned long value = 0;
  if (strcmp(message, "PSE") == 0) {
    command = Command::Pause;
  } else if (strcmp(message, "PLY") == 0) {
    command = Command::Resume;
  } else {
    const char* separator = strchr(message, ' ');
    if (!separator || separator[1] < '0' || separator[1] > '9') return;
    const size_t length = separator - message;
    if (length == 3 && strncmp(message, "VOL", 3) == 0) command = Command::Volume;
    else if (length == 3 && strncmp(message, "DLY", 3) == 0) command = Command::Delay;
    else if (length == 3 && strncmp(message, "CLR", 3) == 0) command = Command::Clear;
    else if (length == 2 && strncmp(message, "SR", 2) == 0) command = Command::Rate;
    else return;
    char* end;
    errno = 0;
    value = strtoul(separator + 1, &end, 10);
    if (*end || errno == ERANGE) return;
  }

  const uint32_t now = millis();
  portENTER_CRITICAL(&mediaMux);
  if (isCurrentSession(session) && sender == masterAddress.load() && sender) {
    switch (command) {
      case Command::Volume: volume.store(static_cast<int>(min(value, 100UL))); break;
      case Command::Delay: delayMs.store(min(value, 5000UL)); break;
      case Command::Clear:
        if (!lastClearSequence || static_cast<int32_t>(value - lastClearSequence) > 0) {
          lastClearSequence = value;
          ring.reset();
          resetOutput.store(true);
        }
        break;
      case Command::Rate:
        if (value >= 8000 && value <= 192000) requestedRate.store(value);
        break;
      case Command::Pause:
        if (!paused.load()) pausedAt = now;
        paused.store(true);
        break;
      case Command::Resume: paused.store(false); break;
      case Command::Unknown: break;
    }
  }
  portEXIT_CRITICAL(&mediaMux);
}

// Each task owns its sockets. Resetting a socket at every session change also
// discards datagrams that arrived before the new station connection.
bool syncSocket(WiFiUDP& socket, uint16_t port, uint32_t session, uint32_t& socketSession) {
  if (socketSession == session) return session & 1U;
  socket.stop();
  if ((session & 1U) && !socket.begin(port)) {
    vTaskDelay(pdMS_TO_TICKS(250));
    return false;
  }
  socketSession = session;
  return session & 1U;
}

void controlTask(void*) {
  WiFiUDP input;
  WiFiUDP status;
  uint32_t socketSession = 0;
  uint32_t lastHeartbeat = 0;
  for (;;) {
    const uint32_t session = networkSession.load();
    if (ready.load() && syncSocket(input, LanDeckNetwork::controlPort, session, socketSession)) {
      const uint32_t master = masterAddress.load();
      const uint32_t now = millis();
      if (master && now - lastHeartbeat >= 2000 && isCurrentSession(session)) {
        lastHeartbeat = now;
        char message[64];
        snprintf(message, sizeof(message), "ST %s:%d:%u:%u:%u", WiFi.localIP().toString().c_str(),
                 volume.load(), static_cast<unsigned>(delayMs.load()),
                 static_cast<unsigned>(isPlaying()), static_cast<unsigned>(bufferedBytes() / 1024));
        if (isCurrentSession(session) && status.beginPacket(IPAddress(master), LanDeckNetwork::registrationPort)) {
          status.print(message);
          status.endPacket();
        }
      }

      for (int bytes = input.parsePacket(); bytes > 0 && isCurrentSession(session); bytes = input.parsePacket()) {
        const uint32_t sender = input.remoteIP();
        char data[64];
        const int length = input.read(data, min(bytes, static_cast<int>(sizeof(data) - 1)));
        input.flush();
        if (length == bytes && length > 0) {
          data[length] = '\0';
          if (!memchr(data, '\0', length)) handleControl(data, sender, session);
        }
      }
    } else {
      status.stop();
    }
    vTaskDelay(1);
  }
}

struct PacketProgress {
  uint32_t sequence = 0;
  uint32_t seenAt = 0;
  uint16_t nextOffset = 0;
  bool started = false;
};

bool acceptPacket(uint32_t session, uint32_t sender, const PCMHeader& header, const uint8_t* data,
                  uint32_t now, PacketProgress& progress) {
  bool joined = false;
  portENTER_CRITICAL(&mediaMux);
  if (isCurrentSession(session)) {
    const uint32_t master = masterAddress.load();
    const bool isPaused = paused.load();
    const bool pauseExpired = isPaused && now - pausedAt > PeerTimeoutMs;
    const bool canRecover = !isPaused || pauseExpired;
    const bool peerExpired = canRecover && now - lastAudioAt.load() > PeerTimeoutMs;
    const bool orderingExpired = progress.started && now - progress.seenAt > SequenceTimeoutMs;
    const int32_t sequenceDelta = static_cast<int32_t>(header.seq - progress.sequence);
    const bool advances = sequenceDelta > 0 || (sequenceDelta == 0 && header.offset >= progress.nextOffset);
    const bool sequenceRestarted = sender == master && canRecover && orderingExpired && !advances;
    // A paused host stops transmitting PCM. New audio after the pause grace
    // period can recover a missing PLY, even when the sender's IP did not change.
    const bool missedResume = sender == master && pauseExpired && (advances || orderingExpired);
    if (!master || (sender != master && peerExpired) || sequenceRestarted || missedResume) {
      resetStream();
      progress = {};
      masterAddress.store(sender);
      joined = true;
    }
    if (sender == masterAddress.load()) {
      const bool restarted = !progress.started || now - progress.seenAt > SequenceTimeoutMs;
      const int32_t sequenceDelta = static_cast<int32_t>(header.seq - progress.sequence);
      const bool advances = sequenceDelta > 0 || (sequenceDelta == 0 && header.offset >= progress.nextOffset);
      if (restarted || advances) {
        if (!restarted) {
          if (sequenceDelta > 1) sequenceGaps.fetch_add(static_cast<uint32_t>(sequenceDelta - 1));
          const uint16_t expectedOffset = sequenceDelta == 0 ? progress.nextOffset : 0;
          if (header.offset > expectedOffset) ++offsetGaps;
        }
        progress.sequence = header.seq;
        progress.seenAt = now;
        progress.nextOffset = header.offset + header.size;
        progress.started = true;
        lastAudioAt.store(now);
        if (ring.push(data, header.size) != header.size) ++ringDrops;
      } else {
        ++outOfOrder;
      }
    }
  }
  portEXIT_CRITICAL(&mediaMux);
  return joined;
}

void receiveTask(void*) {
  WiFiUDP input;
  uint32_t socketSession = 0;
  uint32_t lastHello = 0;
  PacketProgress progress;
  for (;;) {
    const uint32_t session = networkSession.load();
    const bool changed = socketSession != session;
    if (ready.load() && syncSocket(input, LanDeckNetwork::audioPort, session, socketSession)) {
      if (changed) progress = {};
      const uint32_t now = millis();
      const bool recent = masterAddress.load() && now - lastAudioAt.load() <= SequenceTimeoutMs;
      if (changed || now - lastHello >= (recent ? 5000U : 1000U)) {
        lastHello = now;
        sendHello(input, IPAddress(255, 255, 255, 255), session);
      }

      for (int bytes = input.parsePacket(); bytes > 0 && isCurrentSession(session); bytes = input.parsePacket()) {
        const IPAddress sender = input.remoteIP();
        uint8_t data[1208];
        const int length = input.read(data, min(bytes, static_cast<int>(sizeof(data))));
        if (length != bytes) {
          input.flush();
          continue;
        }
        PCMHeader packet;
        if (parsePCMPacket(data, length, packet) &&
            acceptPacket(session, sender, packet, data + 8, millis(), progress)) {
          sendHello(input, sender, session);
        }
      }
    }
    vTaskDelay(1);
  }
}
}  // namespace

bool begin(int volumePct) {
  // Check the two receiver ports before committing tasks and the audio driver.
  {
    WiFiUDP probe;
    if (!probe.begin(LanDeckNetwork::audioPort) || !probe.begin(LanDeckNetwork::controlPort)) {
      LOGE("[SLV] Could not bind receiver UDP ports\n");
      return false;
    }
  }
  if (!ring.init(RingBytes, true)) {
    LOGE("[SLV] Could not allocate receiver PSRAM buffer\n");
    return false;
  }

  TaskHandle_t receiver = nullptr;
  TaskHandle_t control = nullptr;
  // Tasks wait for ready before touching sockets or audio buffers.
  if (xTaskCreatePinnedToCore(receiveTask, "udpRx", 4096, nullptr, 3, &receiver, 1) != pdPASS ||
      xTaskCreatePinnedToCore(controlTask, "ctrlRx", 4096, nullptr, 2, &control, 0) != pdPASS ||
      !dac.begin(BckPin, WsPin, DataPin, MclkPin, DefaultSampleRate, ReceiverPort)) {
    if (receiver) vTaskDelete(receiver);
    if (control) vTaskDelete(control);
    ring.deinit();
    LOGE("[SLV] Could not start receiver audio and network tasks\n");
    return false;
  }
  setVolumePct(volumePct);
  ready.store(true);
  return true;
}

void setNetworkEnabled(bool enabled) {
  if (!ready.load()) return;
  const uint32_t previous = networkSession.load();
  if (enabled == bool(previous & 1U)) return;

  portENTER_CRITICAL(&mediaMux);
  resetStream();
  masterAddress.store(0);
  lastAudioAt.store(0);
  outputActive.store(false);
  networkSession.store(previous + 1);
  portEXIT_CRITICAL(&mediaMux);

  // The main task owns DAC writes. Drop any already queued samples immediately.
  dac.clear();
}

bool isPlaying() { return outputActive.load() && !paused.load(); }

bool idleForUpdate() {
  if (!(networkSession.load() & 1U)) return true;
  return !paused.load() && !outputActive.load() && bufferedBytes() == 0 && !pendingBytes.load() &&
         (!masterAddress.load() || millis() - lastAudioAt.load() > StreamIdleMs);
}

int volumePct() { return volume.load(); }

void setVolumePct(int value) { volume.store(constrain(value, 0, 100)); }

uint32_t sampleRate() { return currentRate.load(); }

String hostAddress() {
  const uint32_t address = masterAddress.load();
  return address ? IPAddress(address).toString() : String();
}

Stats stats() {
  Stats result;
  const uint32_t rate = currentRate.load();
  if (ready.load()) result.bufferMs = bufferedBytes() * 1000ULL / (rate * 4);
  result.under = under.load();
  result.rebufferCount = rebufferCount.load();
  result.shortWrites = shortWrites.load();
  result.zeroWrites = zeroWrites.load();
  result.outputGapMaxUs = outputGapMaxUs.load();
  result.pendingBytes = pendingBytes.load();
  result.sequenceGaps = sequenceGaps.load();
  result.offsetGaps = offsetGaps.load();
  result.outOfOrder = outOfOrder.load();
  result.ringDrops = ringDrops.load();
  return result;
}

void loop() {
  if (!ready.load()) return;
  vTaskDelay(1);
  static uint32_t bufferSince = 0;
  static uint32_t lastUnderrun = 0;
  static uint32_t lastPassUs = 0;
  static uint32_t rebufferMs = 500;
  static int32_t gainQ16 = 0;
  static int16_t samples[1024];
  static PcmWriteProgress pending;

  if (resetOutput.exchange(false)) {
    outputActive.store(false);
    bufferSince = 0;
    lastPassUs = 0;
    rebufferMs = 500;
    gainQ16 = 0;
    pending.clear();
    pendingBytes.store(0);
    dac.clear();
  }
  if (!(networkSession.load() & 1U)) return;

  const uint32_t rate = requestedRate.exchange(0);
  if (rate && rate != currentRate.load()) {
    discardAudio();
    outputActive.store(false);
    bufferSince = 0;
    lastPassUs = 0;
    pending.clear();
    pendingBytes.store(0);
    currentRate.store(rate);
    dac.setSampleRate(rate);
  }

  const uint32_t now = millis();
  const uint32_t available = bufferedBytes();
  const uint32_t age = now - lastAudioAt.load();
  if (paused.load()) {
    lastPassUs = 0;
    if (outputActive.load()) dac.writeZeros(1024, 10);
    return;
  }
  if (!outputActive.load()) {
    if (!available || age > BufferTimeoutMs) {
      if (available) discardAudio();
      bufferSince = 0;
      return;
    }
    if (!bufferSince) bufferSince = now;
    const uint32_t byteRate = currentRate.load() * 4;
    const uint32_t minDelayBytes = delayMs.load() * byteRate / 1000;
    const uint32_t targetBytes = minDelayBytes + rebufferMs * byteRate / 1000;
    if (available < targetBytes && (available < minDelayBytes + 32768 || now - bufferSince <= 3000)) return;
    outputActive.store(true);
    bufferSince = 0;
  }

  if (rebufferMs > 500 && now - lastUnderrun > 30000) {
    rebufferMs -= 100;
    lastUnderrun = now;
  }
  const uint32_t nowUs = micros();
  if (lastPassUs && nowUs - lastPassUs > outputGapMaxUs.load()) outputGapMaxUs.store(nowUs - lastPassUs);
  lastPassUs = nowUs;

  if (!pending.remaining() && available >= 4) {
    const uint32_t frames = readAudio(samples, min(available, uint32_t(sizeof(samples)))) / 4;
    pending.start(frames);
    pendingBytes.store(frames * 4);
    const int currentVolume = volume.load();
    const int32_t targetGain = currentVolume * currentVolume * 65536L / 10000;
    gainQ16 += (targetGain - gainQ16) / 16;
    for (uint32_t i = 0; i < frames * 2; ++i) {
      samples[i] = static_cast<int16_t>((int64_t(samples[i]) * gainQ16) >> 16);
    }
  }

  if (resetOutput.load() || paused.load()) return;
  const uint32_t requested = pending.remaining();
  if (requested) {
    const int16_t* pcm = samples + pending.offset() * 2;
    const uint32_t written = dac.write(pcm, requested, 20) / 4;
    if (written < requested) ++shortWrites;
    if (!written) ++zeroWrites;
    if (written) audioLevel.publishPcm(pcm, written * 2, millis());
    pending.advance(written);
    pendingBytes.store(pending.remaining() * 4);
  } else if (age > StreamIdleMs) {
    outputActive.store(false);
    lastPassUs = 0;
    rebufferMs = min(2000U, rebufferMs + 250);
    lastUnderrun = now;
    ++rebufferCount;
    LOGD("[SLV] Stream drained; waiting for audio\n");
  } else {
    ++under;
    dac.writeZeros(1024, 10);
  }
}
}  // namespace LanDeckReceiver
