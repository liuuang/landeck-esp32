// ============================================================
// distribute_udp.cpp — UDP 单播分发实现
// 双声道 PCM 输入 → 拆 1200B 包 → 逐个单播注册从机
// ============================================================
#include "distribute_udp.h"
#include "logx.h"      // 串口日志分级（LOGE/LOGW/LOGI/LOGD/LOGV）
#include <Arduino.h>   // Serial（发送失败诊断打印）
#include <errno.h>     // errno（ENOMEM 归因）
#include <string.h>

#define PCM_CHUNK 1200   // 每包最大 PCM 字节（UDP 载荷 < 1472 安全）

DistributeUDP::DistributeUDP(uint16_t audioPort, uint16_t regPort, uint16_t ctrlPort, int maxSlaves)
  : m_audioPort(audioPort), m_regPort(regPort), m_ctrlPort(ctrlPort), m_max(constrain(maxSlaves, 1, MaxSlaves)) {}

bool DistributeUDP::begin() {
  // 注册监听 socket（非阻塞）
  m_regSock = socket(AF_INET, SOCK_DGRAM, 0);
  if (m_regSock < 0) return false;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(m_regPort);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(m_regSock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    close(m_regSock); m_regSock = -1; return false;
  }
  int fl = fcntl(m_regSock, F_GETFL, 0);
  fcntl(m_regSock, F_SETFL, fl | O_NONBLOCK);

  // 发送 socket（持久复用，避免回调里频繁建/拆）
  m_txSock = socket(AF_INET, SOCK_DGRAM, 0);
  if (m_txSock < 0) return false;
  int opt = 1;
  setsockopt(m_txSock, SOL_SOCKET, SO_BROADCAST, &opt, sizeof(opt));

  // 控制通道发送 socket（复用，发给从机 CTRL_PORT）
  m_ctrlSock = socket(AF_INET, SOCK_DGRAM, 0);
  if (m_ctrlSock < 0) return false;
  setsockopt(m_ctrlSock, SOL_SOCKET, SO_BROADCAST, &opt, sizeof(opt));
  return true;
}

void DistributeUDP::addSlave(uint32_t ip) {
  const uint32_t now = millis();
  const int count = m_count.load();
  int slot = count;
  uint32_t oldest = ReceiverTimeoutMs;
  for (int i = 0; i < count; ++i) {
    if (m_ips[i].load() == ip) {
      m_lastSeen[i].store(now);
      return;
    }
    // A receiver that came back with a new lease can reuse an expired slot.
    const uint32_t age = now - m_lastSeen[i].load();
    if (count >= m_max && age >= oldest) {
      oldest = age;
      slot = i;
    }
  }
  if (slot >= m_max) return;
  m_states[slot] = SlaveState{};
  m_states[slot].ip = IPAddress(ip);
  m_ips[slot].store(ip);
  m_lastSeen[slot].store(now);
  if (slot == count) m_count.store(count + 1);
  LOGD("[HOST] Receiver #%d: %s\n", slot + 1, m_states[slot].ip.toString().c_str());
}

// 解析从机心跳: "ST <ip>:<vol>:<dly>:<playing>:<ringKB>"
void DistributeUDP::handleStatus(const IPAddress& from, const char* data, int len) {
  // 找到对应从机
  int idx = -1;
  for (int i = 0; i < m_count; i++)
    if (m_ips[i].load() == static_cast<uint32_t>(from)) { idx = i; break; }
  if (idx < 0) return;   // 未注册，忽略（注册走 HELLO）
  // 跳过 "ST "
  const char* p = data + 3;
  // ip:vol:dly:playing:ringKB
  // 第一个冒号前是 ip（跳过，用 from 即可）
  int vol = m_states[idx].vol;
  uint32_t dly = m_states[idx].delayMs;
  int playing = m_states[idx].playing ? 1 : 0;
  uint32_t ring = m_states[idx].ringKB;
  if (sscanf(p, "%*[^:]:%d:%u:%d:%u", &vol, &dly, &playing, &ring) >= 3) {
    m_states[idx].vol = constrain(vol, 0, 100);
    m_states[idx].delayMs = dly;
    m_states[idx].playing = (playing != 0);
    m_states[idx].ringKB = ring;
  }
  m_lastSeen[idx].store(millis());
}

bool DistributeUDP::slaveOnline(int i) {
  if (i < 0 || i >= m_count.load()) return false;
  const uint32_t lastSeen = m_lastSeen[i].load();
  return millis() - lastSeen < ReceiverTimeoutMs;
}

void DistributeUDP::loop() {
  if (m_regSock < 0) return;
  struct sockaddr_in from;
  socklen_t flen = sizeof(from);
  uint8_t buf[65];
  int n = recvfrom(m_regSock, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&from, &flen);
  if (n <= 0) return;
  buf[n] = 0; // sscanf 必须读终止字符串，不能越过网络报文。
  IPAddress src(from.sin_addr.s_addr);
  // HELLO → 注册；ST → 状态更新
  if (n >= 5 && memcmp(buf, "HELLO", 5) == 0) {
    addSlave(from.sin_addr.s_addr);
  } else if (n >= 3 && memcmp(buf, "ST ", 3) == 0) {
    handleStatus(src, (const char*)buf, n);
  }
}

void DistributeUDP::sendChunk(const uint8_t* data, size_t len, const uint32_t* destinations, int destinationCount) {
  if (m_txSock < 0) return;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(m_audioPort);

  for (int i = 0; i < destinationCount; ++i) {
    addr.sin_addr.s_addr = destinations[i];
    if (sendto(m_txSock, data, len, MSG_DONTWAIT, (struct sockaddr*)&addr, sizeof(addr)) >= 0) continue;
    const int error = errno;
    const uint32_t failures = m_sendFailures.fetch_add(1) + 1;
    const uint32_t now = millis();
    if (failures == 1 || now - m_lastFailureLog >= 5000) {
      m_lastFailureLog = now;
      LOGW("[TX] UDP send errors=%u (errno=%d)\n", (unsigned)failures, error);
    }
  }
}

void DistributeUDP::sendPCM(const int16_t* pcm, uint16_t frames) {
  static uint8_t pkt[PCM_CHUNK + DIST_HEADER_LEN];
  m_seq++;
  // Keep the recipient list stable across the fragments of this PCM buffer.
  uint32_t destinations[MaxSlaves];
  int destinationCount = 0;
  const int count = m_count.load();
  for (int i = 0; i < count; ++i) {
    if (slaveOnline(i)) destinations[destinationCount++] = m_ips[i].load();
  }
  // The initial broadcast supports discovery before the first registration.
  if (!count) destinations[destinationCount++] = htonl(INADDR_BROADCAST);
  if (!destinationCount) return;

  // 输入为双声道 int16 PCM（每帧 L/R 两样本）；数据字节数 = frames * 4
  uint32_t remain = (uint32_t)frames * 4;
  uint32_t offset = 0;
  const uint8_t* bytes = (const uint8_t*)pcm;
  while (remain > 0) {
    uint32_t chunk = (remain > PCM_CHUNK) ? PCM_CHUNK : remain;
    memset(pkt, 0, DIST_HEADER_LEN);
    memcpy(pkt, &m_seq, 4);
    memcpy(pkt + 4, &offset, 2);
    memcpy(pkt + 6, &chunk, 2);
    memcpy(pkt + DIST_HEADER_LEN, bytes + offset, chunk);
    sendChunk(pkt, chunk + DIST_HEADER_LEN, destinations, destinationCount);
    offset += chunk;
    remain -= chunk;
  }
}

bool DistributeUDP::sendCtrl(const IPAddress& ip, const char* msg) {
  if (m_ctrlSock < 0) return false;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(m_ctrlPort);
  addr.sin_addr.s_addr = (uint32_t)ip;
  int n = sendto(m_ctrlSock, msg, strlen(msg), MSG_DONTWAIT, (struct sockaddr*)&addr, sizeof(addr));
  return n > 0;
}
