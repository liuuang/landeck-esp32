#include "role_runtime.h"

#include <atomic>
#include "audio_level.h"
#include "distribute_udp.h"
#include "logx.h"
#include "source_url.h"
#include "tuning.h"

namespace LanDeckHost {
namespace {
SourceURL* decoder = nullptr;
DistributeUDP distributionUdp(LanDeckNetwork::audioPort, LanDeckNetwork::registrationPort,
                              LanDeckNetwork::controlPort, LanDeckNetwork::maxReceivers);
std::atomic<bool> networkEnabled{false};
std::atomic<int> volumePct{DefaultVolumePct};
std::atomic<uint32_t> trackEnded{0};
bool ready = false;
uint32_t lastSampleRateUpdate = 0;

void onSourcePCM(const int16_t* pcm, uint16_t frames) {
  if (!networkEnabled.load() || !decoder->acceptsDecoderPCM() || decoder->userPaused()) return;

  // Keep the existing dual-channel UDP format even when the input is mono.
  static int16_t stereo[4096];
  const bool stereoInput = decoder->channels() == 2;
  const uint16_t count = min(frames, uint16_t(2048));
  // The decoder's I2S gain is applied after this callback.
  const int gain = volumePct.load();
  for (uint16_t i = 0; i < count; ++i) {
    const int16_t mixed = stereoInput
        ? static_cast<int16_t>((int32_t(pcm[2 * i]) + pcm[2 * i + 1]) >> 2)
        : pcm[i];
    const int16_t sample = static_cast<int16_t>(int32_t(mixed) * gain / 100);
    stereo[2 * i] = sample;
    stereo[2 * i + 1] = sample;
  }
  if (!networkEnabled.load() || !decoder->acceptsDecoderPCM() || decoder->userPaused()) return;
  distributionUdp.sendPCM(stereo, count);
#if LOG_LEVEL >= 2
  static uint32_t lastSubmittedGeneration = 0;
  const uint32_t generation = decoder->decoderGeneration();
  if (count && decoder->acceptsDecoderPCM() && lastSubmittedGeneration != generation) {
    lastSubmittedGeneration = generation;
    LOGD("[TL] us=%u gen=%u stage=host_first_udp_submit frames=%u\n", (unsigned)micros(),
         (unsigned)generation, (unsigned)count);
  }
#endif
  if (count) audioLevel.publishPcm(stereo, count * 2, millis());
}

void decode(void*) {
  for (;;) {
    decoder->service(networkEnabled.load());
    vTaskDelay(1);
  }
}
}

bool begin(SourceURL& source) {
  if (!distributionUdp.begin()) {
    LOGE("[HOST] Could not open UDP distribution sockets\n");
    return false;
  }
  decoder = &source;
  decoder->setCallback(onSourcePCM);
  decoder->setEofCallback([]() { trackEnded.store(decoder->decoderGeneration()); });
  ready = xTaskCreatePinnedToCore(decode, "decoder", 8192, nullptr, 2, nullptr, 1) == pdPASS;
  if (!ready) LOGE("[HOST] Could not start decoder task\n");
  return ready;
}

Distribute* distribution() { return ready ? &distributionUdp : nullptr; }
uint32_t sendFailures() { return distributionUdp.sendFailures(); }

void setNetworkEnabled(bool enabled) { networkEnabled.store(enabled && ready); }
void setVolumePct(int value) { volumePct.store(constrain(value, 0, 100)); }

bool takeTrackEnded() {
  const uint32_t generation = trackEnded.exchange(0);
  return generation && decoder->completedFor(generation);
}

void loop() {
  if (!networkEnabled.load()) return;
  distributionUdp.loop();

  const uint32_t now = millis();
  if (now - lastSampleRateUpdate < 1000) return;
  lastSampleRateUpdate = now;
  if (!decoder->isRunning()) return;

  // Resend the current rate periodically so receivers joining late converge.
  const uint32_t sampleRate = decoder->sampleRate();
  if (!sampleRate) return;
  char message[16];
  snprintf(message, sizeof(message), "SR %u", static_cast<unsigned>(sampleRate));
  for (int i = 0; i < distributionUdp.slaveCount(); ++i) {
    distributionUdp.sendCtrl(distributionUdp.slaveIP(i), message);
  }
}
}
