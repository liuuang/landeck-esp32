#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

// File-backed stand-in for Arduino Preferences. Each device has its own
// working directory, and different firmware builds read the same saved keys.
class Preferences {
public:
  static inline bool rejectRoleWrite = false;
  static inline bool rejectCastRadioDelayWrite = false;

  bool begin(const char* name, bool) { return std::strcmp(name, "app") == 0 || std::strcmp(name, "fw_ota") == 0; }
  void end() {}
  bool remove(const char* key) { return std::remove(key) == 0; }
  bool clear() {
    const char* keys[] = {"cfg", "role", "display", "eqHz", "eqQ", "eqDb", "castRadioDelay"};
    for (const char* key : keys) std::remove(key);
    return true;
  }

  bool isKey(const char* key) { return getBytesLength(key) != 0; }
  size_t getBytesLength(const char* key) {
    std::FILE* file = std::fopen(key, "rb");
    if (!file) return 0;
    const long size = std::fseek(file, 0, SEEK_END) == 0 ? std::ftell(file) : 0;
    std::fclose(file);
    return size > 0 ? size : 0;
  }
  size_t getBytes(const char* key, void* data, size_t size) {
    std::FILE* file = std::fopen(key, "rb");
    if (!file) return 0;
    const size_t read = std::fread(data, 1, size, file);
    std::fclose(file);
    return read;
  }
  size_t putBytes(const char* key, const void* data, size_t size) {
    std::FILE* file = std::fopen(key, "wb");
    if (!file) return 0;
    const size_t written = std::fwrite(data, 1, size, file);
    return std::fclose(file) == 0 ? written : 0;
  }

  uint8_t getUChar(const char* key, uint8_t fallback) { return getValue(key, fallback); }
  uint16_t getUShort(const char* key, uint16_t fallback) { return getValue(key, fallback); }
  int8_t getChar(const char* key, int8_t fallback) { return getValue(key, fallback); }
  size_t putUChar(const char* key, uint8_t value) {
    if (rejectRoleWrite && std::strcmp(key, "role") == 0) return 0;
    return putBytes(key, &value, sizeof(value));
  }
  size_t putUShort(const char* key, uint16_t value) {
    if (rejectCastRadioDelayWrite && std::strcmp(key, "castRadioDelay") == 0) return 0;
    return putBytes(key, &value, sizeof(value));
  }
  size_t putChar(const char* key, int8_t value) { return putBytes(key, &value, sizeof(value)); }

private:
  template<class T>
  T getValue(const char* key, T fallback) {
    T value;
    return getBytes(key, &value, sizeof(value)) == sizeof(value) ? value : fallback;
  }
};
