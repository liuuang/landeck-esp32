#pragma once

#include <Arduino.h>

class RadioCatalog {
public:
  static constexpr size_t MaxCustom = 32;
  static constexpr size_t MaxStations = MaxCustom + 12;
  static constexpr size_t MaxNameBytes = 64;
  static constexpr size_t MaxUrlBytes = 384;

  struct Station {
    String id;
    String name;
    String url;
    const char* group = nullptr;
    bool builtIn = false;
  };

  enum class Result { Ok, Invalid, Duplicate, Full, StorageError, Missing };

  bool begin();
  size_t count() const;
  bool station(size_t index, Station& out) const;
  int indexOf(const String& id) const;
  bool containsUrl(const String& url) const;
  const String& selectedId() const { return m_selectedId; }
  bool radioMode() const { return m_blob[1] == 1; }
  bool hasSavedMode() const { return m_blob[3] == 1; }
  bool setSelection(bool radioMode, const String& id);
  Result selectOrAdd(const Station& station);
  Result add(const Station* stations, size_t count);
  Result edit(const String& id, const Station& replacement);
  Result remove(const String& id);
  Result removeMany(const String* ids, size_t count);
  Result restorePresets();
  static bool validUrl(const String& url);

private:
  static constexpr size_t MaxBlobBytes = 3842;
  static constexpr size_t HeaderBytes = 14;

  bool commit(const uint8_t* data, size_t size);
  bool saveSelection(bool enabled, uint32_t selection);
  Result addStations(const Station* stations, size_t count, bool selectFirst);
  bool validateStored() const;
  void setDefaults();
  void refreshSelection();
  uint32_t stationId(size_t index) const;
  size_t customRecordsEnd() const;

  uint8_t m_blob[MaxBlobBytes] = {};
  size_t m_size = HeaderBytes;
  String m_selectedId;
  bool m_storageHealthy = false;
};
