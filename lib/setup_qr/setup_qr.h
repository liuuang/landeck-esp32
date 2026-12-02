#pragma once

#include <stdint.h>
#include "qrcodegen.h"

namespace SetupQr {
constexpr int HotspotVersion = 4;
constexpr int QuietZone = 4;
using Matrix = uint8_t[qrcodegen_BUFFER_LEN_FOR_VERSION(HotspotVersion)];

// Encodes the local setup hotspot credentials. A longer payload falls back to text.
bool encodeHotspot(const char* ssid, const char* password, Matrix& matrix);
// Encodes the setup page's HTTP URL from the hotspot's IPv4 address.
bool encodeAddress(const char* address, Matrix& matrix);
int size(const Matrix& matrix);
bool isDark(const Matrix& matrix, int x, int y);
}
