// ============================================================
// i2s_dac.h — I2S DAC 输出封装（S3 → PCM5102）
// 封装 i2s 驱动：init / 写立体声 / 写静音补零
// ============================================================
#pragma once
#include <Arduino.h>
#include <driver/i2s.h>

class I2SDAC {
public:
  // 初始化 I2S TX（16bit 立体声）。mck=-1 表示不输出 MCLK
  // num: I2S 端口号——单机合并版里 audioI2S 解码库占位 I2S 用 NUM_0 空跑，
  //      真 DAC 必须用 NUM_1 避开冲突（S3 有两个 I2S）
  bool begin(int bck, int ws, int data, int mck, uint32_t sampleRate = 44100,
             i2s_port_t num = I2S_NUM_0);
  // 播放中切换采样率（跟随音源：44.1k/48k 歌混排时必须，否则音调/速率错）
  void setSampleRate(uint32_t sampleRate);
  void clear() { if (m_ok) i2s_zero_dma_buffer(m_num); }
  static uint32_t drainTimeMs(uint32_t sampleRate) {
    return (kDmaFrames * 1000u + sampleRate - 1) / sampleRate;
  }
  // 写一段交错立体声 int16（frames = 帧数），返回实际写入字节数
  size_t write(const int16_t* stereo, uint32_t frames, uint32_t timeoutMs = 20);
  // 写静音补零（欠载时维持 DMA 连续）
  size_t writeZeros(uint32_t bytes, uint32_t timeoutMs = 10);

private:
  static constexpr uint32_t kDmaBufferCount = 8, kDmaBufferFrames = 600;
  static constexpr uint32_t kDmaFrames = kDmaBufferCount * kDmaBufferFrames;
  bool m_ok = false;
  i2s_port_t m_num = I2S_NUM_0;
};
