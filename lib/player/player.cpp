// ============================================================
// player.cpp — 单机播放引擎实现（从 src/mono.cpp 抽出来的实盘逻辑）
// 逻辑与抽取前逐行一致，只把全局变量收进 Player 的成员，便于多实例/调试。
// ============================================================
#include "player.h"
#include "audio_level.h"
#include "logx.h"
#include "pcm_write_progress.h"

Player::Stats Player::stats() const {
  Stats s;
  s.ringBytes    = m_ready ? bufferedBytes() : 0;
  s.sampleRate   = m_sr.load();
  s.ringMs       = (uint32_t)((uint64_t)s.ringBytes * 1000 / (s.sampleRate * 4));
  s.targetMs     = m_targetMs;
  s.dspMaxUs     = m_dspMaxUs;
  s.outputGapMaxUs = m_outputGapMaxUs;
  s.pendingBytes = m_pendingBytes;
  s.volume       = m_volPct;   // 0..100 百分比（与 DLNA/网页/GetVolume 三处一致）
  s.playing      = m_playing;
  s.under        = m_under;
  s.rebufferCount = m_rebufferCount;
  s.shortWrites  = m_shortWrites;
  s.zeroWrites   = m_zeroWrites;
  s.drop         = m_drop;
  s.backpressure = m_bp;
  s.fillBlocks   = m_fill;
  s.limitBlocks  = m_limit;
  return s;
}

bool Player::takeTrackEnded() {
  const uint32_t finished = m_trackEnded.exchange(0);
  return finished && m_src && m_src->completedFor(finished);
}

uint32_t Player::bufferedBytes() const {
  portENTER_CRITICAL(&m_ringMux);
  const uint32_t bytes = m_ring.length();
  portEXIT_CRITICAL(&m_ringMux);
  return bytes;
}

// 清空环形缓冲 + 增益归零（淡入）+ 积压清零。换歌/Seek/停止/自愈都走这里。
void Player::flushRing(uint32_t generation, const char* why) {
  portENTER_CRITICAL(&m_ringMux);
  m_ring.reset();
  m_ringGeneration.store(generation);
  portEXIT_CRITICAL(&m_ringMux);
  m_playing = false;
  m_gain = 0;
  m_limiterGain = 1.0f;
  m_targetMs = m_cfg.targetMs;
  m_stableSince = millis();
  m_lastUnderMs = 0;
  m_starve = 0;
  m_dac.clear();
  m_src->reportOutput(generation, 0, 0);
  LOGD("[TL] us=%u gen=%u stage=pcm_cleared reason=%s\n", (unsigned)micros(), (unsigned)generation, why);
}

// 仅重算参数或采样率改变的 RBJ 滤波器。
void Player::updateEq(const TuningParameters& tuning, const TuningParameters& previous,
                      float fs, bool rateChanged) {
  const float pi = 3.14159265358979f;
  // 低音架 @120Hz
  if (rateChanged || tuning.bassDb != previous.bassDb) {
    const float gainDb = tuning.bassDb;
    if (gainDb == 0) {
      m_eqLow.active = false;
      m_eqLow.b0 = 1; m_eqLow.b1 = m_eqLow.b2 = m_eqLow.a1 = m_eqLow.a2 = 0;
      m_eqLow.reset();
    } else {
      const float A = powf(10.0f, gainDb / 40.0f);
      const float w0 = 2 * pi * TuningLimits::BassHz / fs;
      const float cosw = cosf(w0);
      const float alpha = sinf(w0) / 1.41421356f;   // S = 1
      const float sqA = sqrtf(A);
      const float b0 =  A * ((A + 1) - (A - 1) * cosw + 2 * sqA * alpha);
      const float b1 = 2 * A * ((A - 1) - (A + 1) * cosw);
      const float b2 =  A * ((A + 1) - (A - 1) * cosw - 2 * sqA * alpha);
      const float a0 =      (A + 1) + (A - 1) * cosw + 2 * sqA * alpha;
      const float a1 = -2 * ((A - 1) + (A + 1) * cosw);
      const float a2 =      (A + 1) + (A - 1) * cosw - 2 * sqA * alpha;
      m_eqLow.b0 = b0 / a0; m_eqLow.b1 = b1 / a0; m_eqLow.b2 = b2 / a0;
      m_eqLow.a1 = a1 / a0; m_eqLow.a2 = a2 / a0;
      m_eqLow.active = true;
    }
  }
  // 高音架 @5kHz
  if (rateChanged || tuning.trebleDb != previous.trebleDb) {
    const float gainDb = tuning.trebleDb;
    if (gainDb == 0) {
      m_eqHigh.active = false;
      m_eqHigh.b0 = 1; m_eqHigh.b1 = m_eqHigh.b2 = m_eqHigh.a1 = m_eqHigh.a2 = 0;
      m_eqHigh.reset();
    } else {
      const float A = powf(10.0f, gainDb / 40.0f);
      // 低采样率音源需要将截止频率留在 Nyquist 以下。
      const float hz = TuningLimits::TrebleHz < fs / 2 ? TuningLimits::TrebleHz
                                                       : fs * TuningLimits::NyquistRatio;
      const float w0 = 2 * pi * hz / fs;
      const float cosw = cosf(w0);
      const float alpha = sinf(w0) / 1.41421356f;
      const float sqA = sqrtf(A);
      const float b0 =  A * ((A + 1) + (A - 1) * cosw + 2 * sqA * alpha);
      const float b1 = -2 * A * ((A - 1) + (A + 1) * cosw);
      const float b2 =  A * ((A + 1) + (A - 1) * cosw - 2 * sqA * alpha);
      const float a0 =      (A + 1) - (A - 1) * cosw + 2 * sqA * alpha;
      const float a1 =  2 * ((A - 1) - (A + 1) * cosw);
      const float a2 =      (A + 1) - (A - 1) * cosw - 2 * sqA * alpha;
      m_eqHigh.b0 = b0 / a0; m_eqHigh.b1 = b1 / a0; m_eqHigh.b2 = b2 / a0;
      m_eqHigh.a1 = a1 / a0; m_eqHigh.a2 = a2 / a0;
      m_eqHigh.active = true;
    }
  }
  // 参数均衡：中心频率/增益/Q 可调。RBJ peaking EQ，0dB 时完全旁通。
  if (rateChanged || tuning.peakDb != previous.peakDb || tuning.peakHz != previous.peakHz ||
      tuning.peakQ100 != previous.peakQ100) {
    const float hz = fminf(tuning.peakHz, fs * TuningLimits::NyquistRatio);
    const float A = powf(10.0f, tuning.peakDb / 40.0f);
    const float w = 2 * pi * hz / fs;
    const float alpha = sinf(w) / (2 * (tuning.peakQ100 / 100.0f));
    const float a0 = 1 + alpha / A;
    m_eqPeak.b0 = (1 + alpha * A) / a0;
    m_eqPeak.b1 = -2 * cosf(w) / a0;
    m_eqPeak.b2 = (1 - alpha * A) / a0;
    m_eqPeak.a1 = m_eqPeak.b1;
    m_eqPeak.a2 = (1 - alpha / A) / a0;
    m_eqPeak.active = tuning.peakDb != 0;
    m_eqPeak.reset();
  }
}

void Player::setTuning(const TuningParameters& parameters) {
  using namespace TuningLimits;
  DspTuning next;
  TuningParameters& tuning = next.parameters;
  tuning.bassDb = constrain(parameters.bassDb, EqMinDb, EqMaxDb);
  tuning.trebleDb = constrain(parameters.trebleDb, EqMinDb, EqMaxDb);
  tuning.peakHz = constrain(parameters.peakHz, PeakMinHz, PeakMaxHz);
  tuning.peakDb = constrain(parameters.peakDb, EqMinDb, EqMaxDb);
  tuning.peakQ100 = constrain(parameters.peakQ100, PeakMinQ100, PeakMaxQ100);
  tuning.gainCeilDb = constrain(parameters.gainCeilDb, GainMinDb, GainMaxDb);
  tuning.limitThPct = constrain(parameters.limitThPct, LimitMinPct, LimitMaxPct);
  next.gainCeilQ16 = static_cast<int32_t>(65536.0 * pow(10.0, tuning.gainCeilDb / 20.0));
  next.limitTh = 32767 * tuning.limitThPct / 100;
  if (next.limitTh < 16384) next.limitTh = 16384;  // 保留 50%FS 的最小限幅门限。

  portENTER_CRITICAL(&m_tuneMux);
  m_tuning = next;
  portEXIT_CRITICAL(&m_tuneMux);
  LOGD("[PLAY] 调音（tuning）: 低音=%ddB 高音=%ddB 增益上限=%ddB 限幅门限=%u%%\n",
        (int)tuning.bassDb, (int)tuning.trebleDb, (int)tuning.gainCeilDb, (unsigned)tuning.limitThPct);
}

bool Player::begin(const Config& cfg, SourceURL* src) {
  m_cfg = cfg;
  m_cfg.targetMs = constrain(cfg.targetMs, cfg.startMs + 100, 4000u);
  m_targetMs = m_cfg.targetMs;
  m_stableSince = millis();
  m_src = src;

  if (!src) { LOGE("[PLAY] No source\n"); return false; }

  // ---- 1) 抖动缓冲（PSRAM）----
  if (!m_ring.init(cfg.ringBytes, true)) {
    LOGE("[PLAY] PSRAM buffer allocation failed\n");
    return false;
  }
  LOGD("[PLAY] PSRAM buffer=%uKB target=%ums\n",
       (unsigned)(cfg.ringBytes / 1024), (unsigned)cfg.targetMs);

  // ---- 2) 真 DAC（I2S_NUM_1；NUM_0 留给解码库占位）----
  if (!m_dac.begin(cfg.bck, cfg.ws, cfg.data, cfg.mck, 44100, cfg.i2sPort)) {
    LOGE("[PLAY] I2S init failed\n");
    return false;
  }
  LOGD("[PLAY] I2S port=%d MCLK=GPIO%d\n",
       (int)cfg.i2sPort, cfg.mck);

  // 音源让出 PSRAM 给抖动缓冲；出声泵在缓冲放完后发布 EOF。
  src->setInputBufferPSRAM(cfg.inputPsram);

  m_tuning.gainCeilQ16 = cfg.gainCeilQ16;
  m_tuning.limitTh = cfg.limitTh;

  // ---- 3) 两条任务：core0 解码（网络就近），core1 出声（高优先级）----
  TaskHandle_t decoder = nullptr;
  if (xTaskCreatePinnedToCore(decodeTrampoline, "dec0", cfg.decodeStack, this,
                              cfg.decodePrio, &decoder, cfg.decodeCore) != pdPASS) return false;
  if (xTaskCreatePinnedToCore(outTrampoline, "i2s1", cfg.outStack, this,
                              cfg.outPrio, nullptr, cfg.outCore) != pdPASS) {
    vTaskDelete(decoder);
    return false;
  }
  LOGD("[PLAY] Decode core=%d priority=%d, output core=%d priority=%d\n",
       cfg.decodeCore, cfg.decodePrio, cfg.outCore, cfg.outPrio);

  m_ready = true;
  return true;
}

void Player::decodeTrampoline(void* arg) { ((Player*)arg)->decodeTaskFn(); }
void Player::outTrampoline(void* arg)    { ((Player*)arg)->outTaskFn(); }

// ============ 解码泵（core0）：只为填缓冲 ============
void Player::decodeTaskFn() {
  for (;;) {
    // 缓冲充足时停解码，仍处理停止、换歌和其他控制请求。
    uint32_t target = (uint32_t)((uint64_t)m_sr * 4 * m_targetMs / 1000);
    m_src->service(m_src->userPaused() || bufferedBytes() <= target);
    vTaskDelay(1);
  }
}

// ============ 解码库钩子转发入口（每个解码块一次，core0）============
// continueI2S=false → 库不再走 playSample/playChunk（那里每 4 字节一次 i2s_write），
// 输出完全交给本库的出声泵，解码可以提前跑、把抖动缓冲填满。
void Player::onExternalPCM(int16_t* buff, uint16_t frames, bool* continueI2S) {
  if (continueI2S) *continueI2S = false;
  if (!m_src || !buff || frames == 0) return;

  const uint32_t generation = m_src->decoderGeneration();
  if (!m_src->onPCM(buff, frames)) return;

  const int ch = m_src->channels();
  const uint32_t sr = m_src->sampleRate();
  if (sr != m_sr.load()) {
    portENTER_CRITICAL(&m_ringMux);
    if (m_src->generation() == generation) {
      m_pendingRate = sr;
      m_rateGeneration = generation;
    }
    portEXIT_CRITICAL(&m_ringMux);
  }

  // Give the output task time to flush the old session and configure the clock
  // before the new session puts PCM into the ring.
  const uint32_t waitStarted = millis();
  while (m_ringGeneration.load() != generation || m_sr.load() != sr) {
    if (m_src->generation() != generation || millis() - waitStarted >= 40) return;
    vTaskDelay(1);
  }

  static int16_t stage[512 * 2];               // 推送暂存（本任务独占）
  const uint32_t blk = min(m_cfg.blockFrames ? m_cfg.blockFrames : 512u, 512u);
  uint32_t target = (uint32_t)((uint64_t)m_sr * 4 * m_targetMs / 1000);
  uint32_t left = frames, off = 0;
  while (left) {
    uint32_t n = left > blk ? blk : left;
    if (ch == 2) {
      memcpy(stage, buff + 2 * off, n * 4);    // 已是交错 16bit 立体声
    } else {
      for (uint32_t i = 0; i < n; i++) {       // 单声道复制到左右
        int16_t m = buff[off + i];
        stage[2 * i] = m; stage[2 * i + 1] = m;
      }
    }
    // 背压上限 300ms。停止、切台和暂停都可立即终止旧块的等待。
    uint32_t waitedMs = 0;
    bool dropped = false;
    while (bufferedBytes() > target) {
      if (m_src->generation() != generation) return;
      if (m_src->userPaused()) { dropped = true; break; }
      if (waitedMs >= 300) { dropped = true; break; }
      vTaskDelay(pdMS_TO_TICKS(5));
      waitedMs += 5;
    }
    if (waitedMs) m_bp++;
    if (dropped) {
      m_drop += n;                              // 出声端长时间不动（暂停/异常）→ 丢
    } else {
      portENTER_CRITICAL(&m_ringMux);
      const bool current = m_ringGeneration.load() == generation && m_src->generation() == generation;
      const uint32_t w = current ? m_ring.push(reinterpret_cast<const uint8_t*>(stage), n * 4) : 0;
      portEXIT_CRITICAL(&m_ringMux);
      if (!current) return;
      if (w == n * 4) m_fill++; else m_drop += n;
    }
    off += n; left -= n;
  }
}

// ============ 出声泵（core1）：按真实时钟从缓冲取 → 音量/限幅 → I2S ============
void Player::outTaskFn() {
  static int16_t blk[512 * 2];
  static float processed[512 * 2];
  const uint32_t cap = min(m_cfg.blockFrames ? m_cfg.blockFrames : 512u, 512u);
  uint32_t deliveredEof = 0;
  uint32_t lastPcmWriteMs = 0;
#if LOG_LEVEL >= 2
  uint32_t firstWriteGeneration = 0;
#endif
  bool pcmInDma = false;
  uint32_t lastPassUs = 0;
  uint32_t blockPeak = 0;
  PcmWriteProgress pending;
  TuningParameters previousTuning;

  for (;;) {
    const uint32_t generation = m_src->generation();
    if (generation != m_ringGeneration.load()) {
      pending.clear();
      m_pendingBytes.store(0);
      pcmInDma = false;
      lastPassUs = 0;
      flushRing(generation, "source change");
    }

    // ---- 采样率切换：先清缓冲再改时钟，避免旧速率残帧 ----
    portENTER_CRITICAL(&m_ringMux);
    const uint32_t currentGeneration = m_src->generation();
    const uint32_t pendingRate = m_rateGeneration == generation && currentGeneration == generation ? m_pendingRate : 0;
    if (m_rateGeneration != currentGeneration || pendingRate) m_pendingRate = 0;
    portEXIT_CRITICAL(&m_ringMux);
    if (currentGeneration != generation) continue;
    const bool rateChanged = pendingRate && pendingRate != m_sr.load();
    if (rateChanged) {
      pending.clear();
      m_pendingBytes.store(0);
      pcmInDma = false;
      lastPassUs = 0;
      flushRing(generation, "sample rate");
      m_dac.setSampleRate(pendingRate);
      m_sr.store(pendingRate);
      LOGD("[PLAY] I2S 采样率（sample rate）-> %u Hz（清缓冲）\n", (unsigned)pendingRate);
    }

    portENTER_CRITICAL(&m_tuneMux);
    const DspTuning tuning = m_tuning;
    portEXIT_CRITICAL(&m_tuneMux);
    updateEq(tuning.parameters, previousTuning, m_sr.load(), rateChanged);
    previousTuning = tuning.parameters;

    // ---- 暂停：冻结消费、输出静音；缓冲原位保留 → 恢复无缝续播 ----
    if (m_src && m_src->userPaused()) {
      lastPassUs = 0;
      m_dac.writeZeros(1024, 10);
      m_src->reportOutput(generation, 0, bufferedBytes() + pending.remaining() * 4);
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }

    const bool eof = m_src->completedFor(generation);
    const bool offline = m_src->networkSuspended();
    const bool failed = m_src->connectionFailed();
    const uint32_t avail = bufferedBytes();
    if ((eof || offline || failed) && !avail && !pending.remaining()) {
      // Keep PCM already queued in DMA audible before EOF or a reconnect may flush it.
      if (pcmInDma && millis() - lastPcmWriteMs >= m_dac.drainTimeMs(m_sr.load())) pcmInDma = false;
      m_src->reportOutput(generation, 0, pcmInDma ? 4 : 0);
      if (!pcmInDma) {
        m_playing.store(false);
        if (eof && deliveredEof != generation) {
          deliveredEof = generation;
          m_trackEnded.store(generation);
          LOGD("[PLAY] 缓冲已放完（drain done）→ 交给主循环通知播完\n");
        }
      }
      lastPassUs = 0;
      m_dac.writeZeros(1024, 10);
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }

    const uint32_t maxMs = min(4000u, (uint32_t)((uint64_t)(m_cfg.ringBytes - 8192) * 1000 / (m_sr * 4)));
    uint32_t targetMs = m_targetMs.load();
    if (targetMs > maxMs) m_targetMs.store(targetMs = maxMs);
    uint32_t refillMs = m_lastUnderMs ? min(targetMs, 1500u) : m_cfg.startMs;
    uint32_t startBytes = (uint32_t)((uint64_t)m_sr * 4 * refillMs / 1000);
    // 连续稳定 30s 后缓慢降低目标，弱网欠载则上调，最多 4s。
    if (m_playing && millis() - m_stableSince >= 30000) {
      if (targetMs > m_cfg.targetMs) m_targetMs = max(m_cfg.targetMs, targetMs - 250);
      m_stableSince = millis();
    }

    if (!m_playing) {
      const uint32_t lastPcm = m_src->lastDecodedPcmMs();
      const bool stalled = lastPcm && int32_t(millis() - lastPcm) >= 6000;
      if (avail >= startBytes || (avail && (eof || offline || stalled || failed))) {
        m_playing = true;
        m_starve = 0;
        LOGD("[TL] us=%u gen=%u stage=output_ready bytes=%u rate=%u water_ms=%u drain=%u\n",
             (unsigned)micros(), (unsigned)generation, (unsigned)avail, (unsigned)m_sr.load(),
             (unsigned)refillMs, (unsigned)(avail < startBytes));
      } else {
        m_src->reportOutput(generation, 0, avail);
        m_dac.writeZeros(1024, 10);          // 维持 DMA 连续
        vTaskDelay(pdMS_TO_TICKS(2));
        continue;
      }
    }

    // ---- 目标增益：音量 0..100 → Q16，每块逼近 1/32（约 0.4s 走完全程）----
    // 平方曲线：50% ≈ -12dB、100% = 增益上限。线性百分比直接当增益会让中低音量
    // 挤在一起（人耳是对数响应），平方后滑动条手感才跟手；静音按 0 走同一渐变。
    const uint32_t nowUs = micros();
    if (lastPassUs && nowUs - lastPassUs > m_outputGapMaxUs.load()) m_outputGapMaxUs.store(nowUs - lastPassUs);
    lastPassUs = nowUs;

    const int pct = m_mute.load() ? 0 : m_volPct.load();
    if (!pending.remaining() && !avail) {
      // 欠载：补零维持 DMA；连续 40 块(~0.5s) 退回避缓冲状态
      m_under++;
      m_stableSince = millis();
      if (!m_lastUnderMs || millis() - m_lastUnderMs >= 5000) {
        m_targetMs = min(maxMs, targetMs + 500);
        m_lastUnderMs = millis();
      }
      m_dac.writeZeros(1024, 10);
      m_src->reportOutput(generation, 0, bufferedBytes());
      if (++m_starve >= 40) {
        m_playing = false;
        m_starve = 0;
        lastPassUs = 0;
        m_rebufferCount++;
      }
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    m_starve = 0;

    if (!pending.remaining()) {
      const int32_t targetGain = (int32_t)((int64_t)pct * pct * tuning.gainCeilQ16 / 10000);
      if (m_gain != targetGain) {
        const int32_t diff = targetGain - m_gain;
        m_gain += (diff > 0) ? (diff / 32 + 1) : (diff / 32 - 1);
      }

      portENTER_CRITICAL(&m_ringMux);
      const uint32_t frames = m_ring.read(blk, min(avail, cap * 4)) / 4;
      portEXIT_CRITICAL(&m_ringMux);
      pending.start(frames);
      m_pendingBytes.store(frames * 4);

      // 处理链：三段 EQ → 音量 → 双声道联动峰值限幅。
      const uint32_t dspStart = micros();
      float peak = 0;
      for (uint32_t i = 0; i < frames * 2; ++i) {
        float x = blk[i]; int ch = i & 1;
        if (m_eqLow.active) x = m_eqLow.process(x, ch);
        if (m_eqPeak.active) x = m_eqPeak.process(x, ch);
        if (m_eqHigh.active) x = m_eqHigh.process(x, ch);
        processed[i] = x * (m_gain / 65536.0f);
        peak = fmaxf(peak, fabsf(processed[i]));
      }
      const float desired = peak > tuning.limitTh ? tuning.limitTh / peak : 1.0f;
      // 块内即时压制峰值，约 150ms 释放；左右声道用同一增益，保持声像。
      const float release = expf(-(float)frames / (m_sr * 0.15f));
      m_limiterGain = fminf(desired, 1 - (1 - m_limiterGain) * release);
      for (uint32_t i = 0; i < frames * 2; ++i) {
        const float y = processed[i] * m_limiterGain;
        blk[i] = (int16_t)fmaxf(-32768, fminf(32767, y));
      }
      blockPeak = static_cast<uint32_t>(peak * m_limiterGain);
      if (desired < 1.0f) m_limit++;
      const uint32_t dspUs = micros() - dspStart;
      if (dspUs > m_dspMaxUs.load()) m_dspMaxUs.store(dspUs);
    }

    if (m_src->generation() != generation || m_src->userPaused()) continue;
    const uint32_t requested = pending.remaining();
    const uint32_t offset = pending.offset();
    const int16_t* samples = blk + offset * 2;
    const uint32_t written = m_dac.write(samples, requested, 20) / 4;
#if LOG_LEVEL >= 2
    const bool firstWrite = written && generation != firstWriteGeneration && generation == m_src->generation();
    const uint32_t firstWriteUs = firstWrite ? micros() : 0;
#endif
    if (written < requested) m_shortWrites++;
    if (!written) m_zeroWrites++;
    if (written) {
      lastPcmWriteMs = millis();
      pcmInDma = true;
      if (!offset && written == requested) audioLevel.publishPeak(blockPeak, lastPcmWriteMs);
      else audioLevel.publishPcm(samples, written * 2, lastPcmWriteMs);
    }
    pending.advance(written);
    m_pendingBytes.store(pending.remaining() * 4);
    const uint32_t backlog = bufferedBytes() + pending.remaining() * 4;
    m_src->reportOutput(generation, written, backlog ? backlog : uint32_t(pcmInDma) * 4);

#if LOG_LEVEL >= 2
    if (firstWrite) {
      firstWriteGeneration = generation;
      LOGD("[TL] us=%u gen=%u stage=first_i2s_write frames=%u\n", (unsigned)firstWriteUs,
           (unsigned)generation, (unsigned)written);
    }
    if (millis() - m_statMs >= 1000) {
      m_statMs = millis();
      uint32_t u = m_under - m_s0;  m_s0 = m_under;
      uint32_t d = m_drop  - m_d0;  m_d0 = m_drop;
      uint32_t b = m_bp    - m_b0;  m_b0 = m_bp;
      uint32_t f = m_fill  - m_f0;  m_f0 = m_fill;
      uint32_t l = m_limit - m_l0;  m_l0 = m_limit;
      const uint32_t buffered = bufferedBytes();
      LOGD("[PLAY] buf=%uKB/%.0fms under=%u/s drop=%u/s bp=%u/s in=%u/s limit=%u/s vol=%d%%\n",
           (unsigned)(buffered / 1024),
           (double)(buffered / (double)(m_sr * 4) * 1000.0),
           (unsigned)u, (unsigned)d, (unsigned)b, (unsigned)f, (unsigned)l, pct);
    }
#endif
    vTaskDelay(1);                           // 让出 core1 给 loopTask(Web/DLNA)
  }
}

// 应用主循环调用：当前只保留扩展点（统计在出声泵里按秒打印，避免两处都刷）
void Player::loop() { }
