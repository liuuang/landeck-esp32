#pragma once

#include <Arduino.h>
#include <FS.h>
#include <memory>

enum class OledSaverKind : uint8_t { Fish, Life, Imported };

struct OledSaverInfo {
  char id[9] = {};
  char name[65] = {};
};

// Accessed by the Arduino loop, including the local WebServer handlers.
class OledSaverLibrary {
public:
  static constexpr size_t kMaxBytes = 96 * 1024;
  static constexpr size_t kMaxPackages = 32;
  static constexpr size_t kFrameBytes = 1024;

  OledSaverLibrary();
  ~OledSaverLibrary();
  void begin();
  bool factoryReset();

  size_t list(OledSaverInfo* out, size_t capacity);
  const char* selectedId() const { return m_selectedId; }
  bool select(const char* id, String& error);
  bool remove(const char* id, String& error);
  bool import(const uint8_t* file, size_t length, OledSaverInfo& out, String& error);
  File openPackage(const char* id);
  bool preview(const char* id, uint8_t frame[kFrameBytes], String& error);

  OledSaverKind kind() const;
  uint32_t revision() const { return m_revision; }
  void start(uint32_t now);
  void stop();
  // Returns a complete native SSD1306 page buffer, valid until the next call.
  const uint8_t* tick(uint32_t now, uint8_t level);

private:
  struct Package;
  struct Playback;
  std::unique_ptr<Package> m_package;
  std::unique_ptr<Playback> m_playback;
  char m_selectedId[9] = "fish";
  uint32_t m_revision = 0;
  bool m_mounted = false;
  bool m_mountAttempted = false;

  bool mount(bool initialize);
  void activate(const char* id, std::unique_ptr<Package> package);
  std::unique_ptr<Package> load(const char* id, bool previewOnly, String& error);
};

extern OledSaverLibrary oledSavers;
