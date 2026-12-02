// ============================================================
// distribute_udp.h — UDP 单播分发实现
// 从机发 HELLO 注册 → 主机记录 IP → sendPCM 逐个单播
// ============================================================
#pragma once
#include "distribute.h"
#include <lwip/sockets.h>
#include <atomic>

class DistributeUDP : public Distribute {
public:
  struct SlaveState {
    IPAddress ip;
    int vol = 100;           // 从机回报音量 0-100
    uint32_t delayMs = 0;    // 从机回报延迟
    bool playing = false;    // 从机是否在出声
    uint32_t ringKB = 0;     // 从机缓冲水位
  };

  DistributeUDP(uint16_t audioPort, uint16_t regPort, uint16_t ctrlPort, int maxSlaves = 15);
  bool begin() override;
  void loop() override;
  void sendPCM(const int16_t* pcm, uint16_t samples) override;
  int slaveCount() override { return m_count; }
  IPAddress slaveIP(int i) override {
    return (i >= 0 && i < m_count) ? IPAddress(m_ips[i].load()) : IPAddress();
  }
  bool sendCtrl(const IPAddress& ip, const char* msg) override;
  uint32_t sendFailures() const { return m_sendFailures.load(); }
  // 从机状态查询（control 网页用）
  const SlaveState* slaveState(int i) { return (i >= 0 && i < m_count) ? &m_states[i] : NULL; }
  bool slaveOnline(int i) override;

private:
  static constexpr int MaxSlaves = 15;
  static constexpr uint32_t ReceiverTimeoutMs = 6000;
  uint16_t m_audioPort;
  uint16_t m_regPort;
  uint16_t m_ctrlPort;
  int      m_max;
  std::atomic<uint32_t> m_ips[MaxSlaves]{};
  std::atomic<uint32_t> m_lastSeen[MaxSlaves]{};
  SlaveState m_states[MaxSlaves];
  std::atomic<int> m_count{0};
  std::atomic<uint32_t> m_sendFailures{0};
  uint32_t m_lastFailureLog = 0;
  int      m_regSock = -1;
  int      m_txSock = -1;
  int      m_ctrlSock = -1;
  uint32_t m_seq = 0;

  void addSlave(uint32_t ip);
  void handleStatus(const IPAddress& from, const char* data, int len);
  void sendChunk(const uint8_t* data, size_t len, const uint32_t* destinations, int destinationCount);
};
