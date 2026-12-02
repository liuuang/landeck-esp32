#pragma once

#include <stdint.h>

class OledLife {
public:
  static constexpr uint16_t kFrameMs = 240;
  static constexpr int kWidth = 128;
  static constexpr int kHeight = 64;
  static constexpr int kRadius = 12;
  static constexpr int kFirstLifetime = 24;
  static constexpr int kLastLifetime = 34;
  static constexpr int kInitialAges[] = {0, 8, 16};
  static constexpr int kFadeRadii[] = {9, 5, 2};
  // Each pair is mirrored about both axes and diagonals. These seeds stay
  // inside the grid and remain active through their first 34 generations.
  static constexpr const char* kSeeds[] = {
    "2031334041", "2022314243", "21303242", "1031324043"
  };

  void start(uint32_t seed);
  void advance();
  void draw(uint8_t* pixels) const;

private:
  static constexpr int kSize = 2 * kRadius + 1;
  static constexpr int kSeedCount = sizeof(kSeeds) / sizeof(kSeeds[0]);
  static constexpr int kFlakeCount = sizeof(kInitialAges) / sizeof(kInitialAges[0]);
  static constexpr int kFadeFrames = sizeof(kFadeRadii) / sizeof(kFadeRadii[0]);

  struct Flake {
    uint32_t rows[kSize]{};
    int x = 0;
    int y = 0;
    int age = 0;
    int lifetime = 0;
    int seed = -1;

    bool fading() const { return age > lifetime; }
  };

  Flake m_flakes[kFlakeCount];
  uint32_t m_random = 1;
  bool m_largeOnRight = false;

  int random(int count);
  void spawn(int index);
  static void evolve(Flake& flake);
};
