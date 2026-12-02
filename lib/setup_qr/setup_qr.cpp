#include "setup_qr.h"

#include <cstdio>
#include <cstring>

// qrcodegen.c and qrcodegen.h are from Project Nayuki's v1.8.0, under MIT.
// https://github.com/nayuki/QR-Code-generator/tree/v1.8.0/c
namespace SetupQr {
bool encodeHotspot(const char* ssid, const char* password, Matrix& matrix) {
  matrix[0] = 0;
  if (!ssid || !*ssid || !password || !*password) return false;

  // A version 4-Q symbol holds 46 bytes in byte mode.
  char payload[47] = {};
  char* cursor = payload;
  const char* const end = payload + sizeof(payload) - 1;
  const auto append = [&](const char* text, bool escape) {
    for (; *text; ++text) {
      const bool special = escape && std::strchr("\\;,\":", *text);
      if (end - cursor < (special ? 2 : 1)) return false;
      if (special) *cursor++ = '\\';
      *cursor++ = *text;
    }
    return true;
  };
  if (!append("WIFI:T:WPA;S:", false) || !append(ssid, true) ||
      !append(";P:", false) || !append(password, true) || !append(";;", false)) return false;

  Matrix scratch;
  return qrcodegen_encodeText(payload, scratch, matrix, qrcodegen_Ecc_QUARTILE,
                              HotspotVersion, HotspotVersion, qrcodegen_Mask_AUTO, false);
}

bool encodeAddress(const char* address, Matrix& matrix) {
  matrix[0] = 0;
  if (!address || !*address) return false;

  char url[sizeof("http://255.255.255.255/")];
  const int length = std::snprintf(url, sizeof(url), "http://%s/", address);
  if (length < 0 || static_cast<size_t>(length) >= sizeof(url)) return false;

  // Version 2 fits every IPv4 URL at M and can use stronger correction for shorter URLs.
  constexpr int version = 2;
  uint8_t scratch[qrcodegen_BUFFER_LEN_FOR_VERSION(version)];
  return qrcodegen_encodeText(url, scratch, matrix, qrcodegen_Ecc_MEDIUM,
                              version, version, qrcodegen_Mask_AUTO, true);
}

int size(const Matrix& matrix) {
  return matrix[0] ? qrcodegen_getSize(matrix) : 0;
}

bool isDark(const Matrix& matrix, int x, int y) {
  return matrix[0] && qrcodegen_getModule(matrix, x, y);
}
}
