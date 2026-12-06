// ============================================================
// source.h — 音源层统一接口（主机侧）
// 职责：把"任意来源的音频"变成 PCM 流，经回调交给分发层
// 实现：SourceURL（现在）/ SourceBT（蓝牙，预留）
// ============================================================
#pragma once
#include <Arduino.h>

// PCM 输出回调：帧数语义（每帧 = 一个 44.1kHz 采样周期，具体每帧样本数见 channels()）
// ⚠️ 主机 onSourcePCM 负责把输入统一扩成 L/R 双声道再分发（对齐从机 I2S 消费速率）
// pcm: 交错立体声 int16（或单声道取决于实现），frames: 帧数
typedef void (*SourcePCMCallback)(const int16_t* pcm, uint16_t frames);
// 曲目播完(EOF)回调：audioI2S 播完瞬间调用（在解码泵上下文）——用于即时告知
// 控制点 TransportState=STOPPED（自动切下一首的关键信号，不依赖轮询边沿）
typedef void (*SourceEofCallback)();

class Source {
public:
  enum class StreamKind : uint8_t { Unknown, Finite, Live };
  virtual ~Source() {}
  // 设置 PCM 回调（由主机分发层消费）
  virtual void setCallback(SourcePCMCallback cb) = 0;
  // 播放 URL / 停止
  virtual bool canPlay(const char* url) const { return url && *url; }
  virtual bool play(const char* url) = 0;
  virtual void stop() = 0;
  // 暂停/恢复（保留播放位置；停止态调用无副作用）
  virtual void pause() {}
  virtual void resume() {}
  // Queued PCM can drain without changing the current decoder generation.
  virtual void suspendNetwork() {}
  // A resume attempt releases the suspension even if the source cannot be resumed.
  virtual bool resumeNetwork(const char*, bool) { return false; }
  virtual void clearNetworkSuspension() {}
  virtual bool networkSuspended() const { return false; }
  // 停滞自愈看门狗（主循环每秒调；默认无动作，SourceURL 实现）
  virtual bool checkStallAndRecover() { return false; }
  // 注册曲目播完(EOF)回调（默认无动作，SourceURL 实现）
  virtual void setEofCallback(SourceEofCallback cb) {}
  virtual bool completed() const { return false; }
  virtual bool hasDecodedAudio() const { return false; }
  virtual uint32_t lastDecodedPcmMs() const { return 0; }
  // Successful downstream PCM writes in the current playback generation.
  virtual uint32_t lastOutputPcmMs() const { return 0; }
  virtual uint32_t generation() const { return 0; }
  virtual uint32_t outputBacklogBytes() const { return 0; }
  virtual bool connectionPending() const { return false; }
  virtual bool connectionFailed() const { return false; }
  virtual StreamKind streamKind() const { return StreamKind::Unknown; }
  virtual String streamStationName() const { return {}; }
  virtual void setLiveRecoveryManaged(bool enabled) {}
  virtual void manageCurrentLive(uint32_t generation) {}
  virtual void setOpenDeferred(bool defer) {}
  // 每周期调用（解码泵）
  virtual void loop() = 0;
  // 状态
  virtual bool isRunning() = 0;
  // 音量 0-21
  virtual void setVolume(int v) = 0;
  // 声道数（1=单声道 2=立体声）
  virtual int channels() = 0;
  // 当前曲目采样率（Hz；解码器解析出文件头前返回 44100 默认值）
  virtual uint32_t sampleRate() { return 44100; }
  // 播放进度（秒），用于 DLNA GetPositionInfo 位置同步；未知返回 0
  virtual uint32_t positionSec() { return 0; }
  // 当前曲目总时长（秒），未知（直播流/未解析）返回 0
  virtual uint32_t durationSec() { return 0; }
  // 跳转到指定秒数；返回 false 表示当前音源不支持（如直播流 durationSec()==0 / 格式不可续传）
  virtual bool seek(uint32_t targetSec) { return false; }
  // 诊断：解码器内部已缓冲的压缩字节数（判断解码是否被网络断供）
  virtual uint32_t bufferedBytes() { return 0; }
};
