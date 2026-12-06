#include "player.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <functional>
#include <vector>

namespace {
struct EndPump {};
enum class EndCondition { LiveClose, ManagedEof, FiniteEof, Offline };
uint32_t clockMs = 0;
TaskFunction_t pump = nullptr;
void* pumpContext = nullptr;
std::function<void()> afterYield;
const uint8_t* firstBlock = nullptr;
size_t writes = 0;
size_t eofCallbacks = 0;
bool injectDmaFault = true;
constexpr std::array<size_t, 5> acceptedBytes{0, 0, 8, 0, 24};

void testDeferredOpenAndLiveHandoff() {
  clockMs = 100;
  SourceURL source(1, 2, -1, true);
  source.setOpenDeferred(true);
  assert(source.play("http://fixture.test/live"));
  const uint32_t live = source.generation();
  assert(source.connectionPending() && source.positionSec() == 0);
  source.service(true);
  assert(!Audio::current->running && source.connectionPending());
  source.setOpenDeferred(false);
  source.service(true);
  assert(Audio::current->running && Audio::current->autoReconnect);

  source.manageCurrentLive(live - 1);
  source.service(true);
  assert(Audio::current->running && Audio::current->autoReconnect);
  source.manageCurrentLive(live);
  source.service(true);
  assert(Audio::current->running && !Audio::current->autoReconnect && source.generation() == live);

  source.setOpenDeferred(true);
  assert(source.play("http://fixture.test/next.mp3"));
  source.stop();
  source.service(true);
  assert(!Audio::current->running && !source.isRunning());
  source.setOpenDeferred(false);
  source.service(true);
  assert(!Audio::current->running);

  Audio::current->kind = Audio::StreamKind::Finite;
  assert(source.play("http://fixture.test/new.mp3"));
  source.service(true);
  assert(Audio::current->running && Audio::current->autoReconnect && source.generation() != live);
}

void testRadioOutput(EndCondition end) {
  clockMs = 100;
  writes = eofCallbacks = 0;
  firstBlock = nullptr;

  SourceURL source(1, 2, -1, true);
  Player player;
  assert(player.begin(Player::Config{}, &source));
  assert(pump);
  const bool finite = end == EndCondition::FiniteEof;
  source.setLiveRecoveryManaged(!finite);
  source.setEofCallback([] { ++eofCallbacks; });
  Audio::current->kind = finite ? Audio::StreamKind::Finite : Audio::StreamKind::Live;
  assert(source.play("http://fixture.test/audio"));
  source.service(true);
  assert(Audio::current->autoReconnect == finite);

  const uint32_t generation = source.generation();
  uint32_t lastSuccessfulWrite = 0;
  int passes = 0;
  afterYield = [&] {
    const auto output = player.stats();
    switch (++passes) {
      case 1: {
        // The output task has processed the generation change. Inject one
        // decoded block far below the production 350 ms start watermark.
        assert(!output.playing && !writes);
        int16_t samples[16];
        std::fill_n(samples, 16, int16_t(16000));
        bool continueI2S = true;
        player.onExternalPCM(samples, 8, &continueI2S);
        assert(!continueI2S && player.stats().ringBytes == 32);
        assert(!source.lastOutputPcmMs() && source.lastDecodedPcmMs());
        if (end == EndCondition::Offline) {
          source.suspendNetwork();
        } else {
          Audio::current->finished = true;
          Audio::current->eof = finite || end == EndCondition::ManagedEof;
        }
        source.service(true);
        assert(source.completed() == finite && eofCallbacks == size_t(finite));
        assert(source.connectionFailed() == (!finite && end != EndCondition::Offline));
        break;
      }
      case 2:
      case 3:
        // The production pump enters terminal drain without the normal start
        // watermark, pops the ring and keeps the same block through zero writes.
        assert(output.playing && output.ringBytes == 0 && output.pendingBytes == 32);
        assert(source.outputBacklogBytes() == 32 && source.lastOutputPcmMs() == 0);
        assert(output.zeroWrites == size_t(passes - 1));
        assert(!player.takeTrackEnded());
        if (passes == 2) clockMs += 3500;
        break;
      case 4:
        lastSuccessfulWrite = source.lastOutputPcmMs();
        assert(lastSuccessfulWrite && output.pendingBytes == 24 && source.outputBacklogBytes() == 24);
        assert(output.shortWrites == 3 && output.zeroWrites == 2);
        break;
      case 5:
        assert(source.lastOutputPcmMs() == lastSuccessfulWrite && output.pendingBytes == 24);
        assert(output.zeroWrites == 3);
        break;
      case 6:
        lastSuccessfulWrite = source.lastOutputPcmMs();
        assert(output.pendingBytes == 0 && source.outputBacklogBytes() == 4);
        assert(!player.takeTrackEnded());
        clockMs = lastSuccessfulWrite + I2SDAC::drainTimeMs(player.sampleRate()) - 1;
        break;
      case 7:
        assert(source.outputBacklogBytes() == 4 && !player.takeTrackEnded());
        break;
      case 8:
        assert(output.shortWrites == 4 && output.zeroWrites == 3);
        assert(source.outputBacklogBytes() == 0 && !output.playing);
        assert(player.takeTrackEnded() == finite && !player.takeTrackEnded());
        throw EndPump{};
      default:
        assert(false);
    }
  };
  try {
    pump(pumpContext);
    assert(false);
  } catch (const EndPump&) {
  }
  afterYield = nullptr;

  // An in-flight report from the old I2S task cannot claim output in a new session.
  assert(source.play("http://fixture.test/replacement"));
  assert(source.generation() != generation && !source.lastOutputPcmMs());
  source.reportOutput(generation, 8, 32);
  assert(source.outputBacklogBytes() == 0 && !source.lastOutputPcmMs());
}

void testShortUnderrun() {
  clockMs = 100;
  injectDmaFault = false;
  SourceURL source(1, 2, -1, true);
  Player player;
  const Player::Config config;
  assert(player.begin(config, &source));
  source.setLiveRecoveryManaged(true);
  assert(source.play("http://fixture.test/radio"));
  source.service(true);
  const auto generation = source.generation();

  auto pushFrames = [&](uint16_t frames) {
    std::vector<int16_t> samples(frames * 2, 16000);
    player.onExternalPCM(samples.data(), frames, nullptr);
  };
  int passes = 0;
  bool refilled = false;
  uint32_t beforeRefill = 0;
  afterYield = [&] {
    assert(++passes < 100 && source.generation() == generation);
    const auto output = player.stats();
    if (passes == 1) pushFrames(uint16_t((config.startMs * output.sampleRate + 999) / 1000));
    if (output.rebufferCount == 1 && !refilled) {
      assert(!output.playing && output.under == 40);
      assert(source.isRunning() && !source.connectionFailed());
      beforeRefill = source.lastOutputPcmMs();
      assert(beforeRefill);
      const auto halfRefill = uint16_t((config.targetMs * output.sampleRate + 1999) / 2000);
      pushFrames(halfRefill);
      pushFrames(halfRefill);
      refilled = true;
    } else if (refilled) {
      assert(output.playing && output.rebufferCount == 1 && !output.zeroWrites && !output.shortWrites);
      assert(source.lastOutputPcmMs() > beforeRefill);
      throw EndPump{};
    }
  };
  try {
    pump(pumpContext);
    assert(false);
  } catch (const EndPump&) {
  }
  afterYield = nullptr;
}
}

uint32_t millis() { return clockMs; }
uint32_t micros() { return clockMs * 1000; }
void vTaskDelay(uint32_t ms) {
  clockMs += ms;
  if (afterYield) afterYield();
}
int xTaskCreatePinnedToCore(TaskFunction_t task, const char* name, uint32_t, void* context,
                            int, TaskHandle_t*, int) {
  if (std::strcmp(name, "i2s1") == 0) {
    pump = task;
    pumpContext = context;
  }
  return pdPASS;
}
int i2s_write(i2s_port_t port, const void* source, size_t size, size_t* written, uint32_t ticks) {
  assert(port == I2S_NUM_1);
  if (ticks == 10 || !injectDmaFault) {
    assert(ticks == 10 ? size == 1024 : ticks == 20 && size % 4 == 0);
    *written = size;
    return ESP_OK;
  }
  assert(ticks == 20 && writes < acceptedBytes.size());
  const auto* bytes = static_cast<const uint8_t*>(source);
  if (!firstBlock) firstBlock = bytes;
  if (writes < 3) assert(bytes == firstBlock && size == 32);
  else assert(bytes == firstBlock + 8 && size == 24);
  *written = acceptedBytes[writes++];
  return ESP_OK;
}

int main() {
  testDeferredOpenAndLiveHandoff();
  for (const auto end : {EndCondition::LiveClose, EndCondition::ManagedEof,
                         EndCondition::FiniteEof, EndCondition::Offline}) testRadioOutput(end);
  testShortUnderrun();
  std::puts("PASS: production output drains below watermark; zero/short write ownership; DMA tail; managed live, finite EOF, stale writes and underrun refill");
}
