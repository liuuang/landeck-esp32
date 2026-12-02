#include "oled_life.h"

#include <string.h>

constexpr const char* OledLife::kSeeds[];
constexpr int OledLife::kInitialAges[];
constexpr int OledLife::kFadeRadii[];

int OledLife::random(int count) {
  m_random ^= m_random << 13;
  m_random ^= m_random >> 17;
  m_random ^= m_random << 5;
  return m_random % count;
}

void OledLife::start(uint32_t seed) {
  m_random = seed ? seed : 1;
  m_largeOnRight = random(2) != 0;
  for (int index = 0; index < kFlakeCount; ++index) {
    auto& flake = m_flakes[index];
    flake = Flake{};
    spawn(index);
    for (int age = 0; age < kInitialAges[index]; ++age) evolve(flake);
  }
}

void OledLife::spawn(int index) {
  auto& flake = m_flakes[index];
  const bool large = index == 0;
  const int scale = large ? 2 : 1;
  const int left = (large == m_largeOnRight) ? kWidth / 2 : 0;
  const int top = index == 2 ? kHeight / 2 : 0;
  const int height = large ? kHeight : kHeight / 2;
  const int xCount = kWidth / 2 - kSize * scale - 4 + 1;
  const int yCount = height - kSize * scale - 4 + 1;
  const int minX = left + kRadius * scale + 2;
  int x = minX + random(xCount);
  const int y = top + kRadius * scale + 2 + random(yCount);
  if (x == flake.x && y == flake.y) x = minX + (x - minX + 1) % xCount;
  flake.x = x;
  flake.y = y;

  const int lifetimeCount = kLastLifetime - kFirstLifetime + 1;
  int lifetime = kFirstLifetime + random(lifetimeCount);
  if (lifetime == flake.lifetime) {
    lifetime = kFirstLifetime + (lifetime - kFirstLifetime + 1) % lifetimeCount;
  }
  flake.lifetime = lifetime;
  flake.age = 0;
  flake.seed = flake.seed < 0 ? random(kSeedCount)
                            : (flake.seed + 1 + random(kSeedCount - 1)) % kSeedCount;
  memset(flake.rows, 0, sizeof(flake.rows));
  for (const char* pair = kSeeds[flake.seed]; *pair; pair += 2) {
    const int dx = pair[0] - '0';
    const int dy = pair[1] - '0';
    for (int sx = -1; sx <= 1; sx += 2) {
      for (int sy = -1; sy <= 1; sy += 2) {
        flake.rows[kRadius + sy * dy] |= 1U << (kRadius + sx * dx);
        flake.rows[kRadius + sy * dx] |= 1U << (kRadius + sx * dy);
      }
    }
  }
}

void OledLife::evolve(Flake& flake) {
  uint32_t next[kSize];
  for (int y = 0; y < kSize; ++y) {
    const uint32_t above = y > 0 ? flake.rows[y - 1] : 0;
    const uint32_t current = flake.rows[y];
    const uint32_t below = y + 1 < kSize ? flake.rows[y + 1] : 0;
    // Count the eight neighbors for every column in parallel. Preserve
    // the carry out of the low two bits so a count of six or seven can't wrap.
    uint32_t ones = 0;
    uint32_t twos = 0;
    uint32_t fourOrMore = 0;
    const uint32_t neighbors[] = {above << 1, above, above >> 1, current << 1,
                                  current >> 1, below << 1, below, below >> 1};
    for (uint32_t neighbor : neighbors) {
      fourOrMore |= ones & twos & neighbor;
      twos ^= ones & neighbor;
      ones ^= neighbor;
    }
    next[y] = twos & ~fourOrMore & (ones | current) & ((1U << kSize) - 1);
  }
  memcpy(flake.rows, next, sizeof(next));
  ++flake.age;
}

void OledLife::advance() {
  // Only one flake can fade at a time, including when lifetimes happen to align.
  bool fading = false;
  for (const auto& flake : m_flakes) fading |= flake.fading();
  for (int index = 0; index < kFlakeCount; ++index) {
    auto& flake = m_flakes[index];
    if (flake.age < flake.lifetime) {
      evolve(flake);
    } else if (flake.age == flake.lifetime && !fading) {
      ++flake.age;
      fading = true;
    } else if (flake.fading() && ++flake.age > flake.lifetime + kFadeFrames) {
      spawn(index);
      fading = false;
    }
  }
}

void OledLife::draw(uint8_t* pixels) const {
  memset(pixels, 0, kWidth * kHeight / 8);
  for (int index = 0; index < kFlakeCount; ++index) {
    const auto& flake = m_flakes[index];
    const int radius = flake.fading() ? kFadeRadii[flake.age - flake.lifetime - 1] : kRadius;
    const int scale = index == 0 ? 2 : 1;
    for (int dy = -radius; dy <= radius; ++dy) {
      const uint32_t row = flake.rows[kRadius + dy];
      if (!row) continue;
      const int y = flake.y + dy * scale;
      for (int dx = -radius; dx <= radius; ++dx) {
        if (!(row & (1U << (kRadius + dx)))) continue;
        const int x = flake.x + dx * scale;
        for (int py = y; py < y + scale; ++py) {
          uint8_t* const block = pixels + (py / 8) * kWidth + x;
          for (int offset = 0; offset < scale; ++offset) block[offset] |= 1U << (py % 8);
        }
      }
    }
  }
}
