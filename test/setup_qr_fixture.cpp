#include "../lib/setup_qr/setup_qr.h"

#include <cstdio>

int main(int argc, char** argv) {
  SetupQr::Matrix matrix;
  if (argc == 2) {
    if (!SetupQr::encodeAddress(argv[1], matrix)) return 2;
  } else if (argc == 3) {
    if (!SetupQr::encodeHotspot(argv[1], argv[2], matrix)) return 2;
  } else {
    return 1;
  }

  // Match the OLED canvas and QR tile position. Keep labels out of this fixture.
  constexpr int panelWidth = 128;
  constexpr int panelHeight = 64;
  constexpr int tileTop = 14;
  const int tileSize = SetupQr::size(matrix) + 2 * SetupQr::QuietZone;
  std::printf("P2\n%d %d\n255\n", panelWidth, panelHeight);
  for (int y = 0; y < panelHeight; ++y) {
    const int tileY = y - tileTop;
    for (int x = 0; x < panelWidth; ++x) {
      const bool inTile = x < tileSize && tileY >= 0 && tileY < tileSize;
      const bool dark = SetupQr::isDark(matrix, x - SetupQr::QuietZone, tileY - SetupQr::QuietZone);
      std::printf("%d ", inTile && !dark ? 255 : 0);
    }
    std::putchar('\n');
  }
}
