#include "../lib/pcmbuf/pcm_packet.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

static std::vector<uint8_t> packet(uint16_t offset, uint16_t size) {
  std::vector<uint8_t> b(8 + size, 0);
  uint32_t seq = 42;
  memcpy(b.data(), &seq, 4); memcpy(b.data() + 4, &offset, 2);
  memcpy(b.data() + 6, &size, 2); return b;
}
int main() {
  PCMHeader h{};
  auto good = packet(0, 1200);
  assert(parsePCMPacket(good.data(), good.size(), h));
  assert(h.seq == 42 && h.size == 1200 && h.offset == 0);
  assert(!parsePCMPacket(nullptr, 1208, h));
  for (size_t n = 0; n < good.size(); ++n) assert(!parsePCMPacket(good.data(), n, h));
  for (auto bad : {packet(0, 0), packet(0, 1201), packet(1, 4), packet(0, 3), packet(8192, 4)})
    assert(!parsePCMPacket(bad.data(), bad.size(), h));
  auto tail = packet(8188, 4); assert(parsePCMPacket(tail.data(), tail.size(), h));
  std::mt19937 gen(20261108);
  std::vector<uint8_t> bytes(1600);
  for (unsigned i = 0; i < 100000; ++i) {
    for (auto& b : bytes) b = static_cast<uint8_t>(gen());
    size_t len = gen() % bytes.size();
    if (parsePCMPacket(bytes.data(), len, h)) {
      assert(len == size_t(h.size) + 8 && h.size % 4 == 0);
      assert(h.offset % 4 == 0 && uint32_t(h.offset) + h.size <= 8192);
    }
  }
  puts("PASS: valid frames, all truncations, malformed headers, 100000 random packets");
}
