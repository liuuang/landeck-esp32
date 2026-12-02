#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// 现有 8 字节协议不变；拒绝截断、超长和非完整立体声帧，避免网络长度越界。
struct PCMHeader { uint32_t seq; uint16_t offset, size; };
inline bool parsePCMPacket(const uint8_t* data, size_t bytes, PCMHeader& h) {
  if (!data || bytes < 8 || bytes > 1208) return false;
  memcpy(&h.seq, data, 4);
  memcpy(&h.offset, data + 4, 2);
  memcpy(&h.size, data + 6, 2);
  return h.size > 0 && h.size <= 1200 && bytes == (size_t)h.size + 8 &&
         h.size % 4 == 0 && h.offset % 4 == 0 &&
         (uint32_t)h.offset + h.size <= 8192;
}
