#include "radio.h"

#include <nvs.h>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

constexpr size_t RadioCatalog::MaxCustom;
constexpr size_t RadioCatalog::MaxStations;
constexpr size_t RadioCatalog::MaxNameBytes;
constexpr size_t RadioCatalog::MaxUrlBytes;

namespace {
constexpr char SettingsNamespace[] = "app";
constexpr char CatalogKey[] = "radio";
constexpr uint8_t Version = 2;
constexpr uint8_t OverrideVersion = 3;
constexpr uint8_t LegacyVersion = 1;
constexpr size_t LegacyHeaderBytes = 12;
constexpr uint32_t FirstCustomId = 1001;
constexpr size_t CountOffset = 2;
constexpr size_t NextIdOffset = 4;
constexpr size_t SelectedOffset = 8;
constexpr size_t SuppressedOffset = 12;
constexpr size_t RecordHeaderBytes = 7;

struct Preset {
  uint32_t id;
  const char* name;
  const char* url;
  const char* group;
};

constexpr char National[] = "国家级";
constexpr char Guangdong[] = "广东省";
constexpr char Shenzhen[] = "深圳市";

// Presets selected from radio-playlists, supplemented by CNR and local streams.
// https://github.com/AlonDrilich/radio-playlists/blob/main/countries/cn.m3u
// Keep assigned IDs stable across firmware releases.
constexpr Preset Presets[] = {
    {1, "中国之声", "https://lhttp.qtfm.cn/live/15318317/64k.mp3", National},
    {2, "音乐之声", "https://ngcdn001.cnr.cn/live/yyzs/index.m3u8", National},
    {3, "经济之声", "https://ngcdn002.cnr.cn/live/jjzs/index.m3u8", National},
    {4, "中国交通广播", "https://ngcdn002.cnr.cn/live/gsgljtgb/index.m3u8", National},
    {5, "广东音乐之声", "https://lhttp.qtfm.cn/live/1260/64k.mp3", Guangdong},
    {6, "广东交通之声", "https://lhttp.qtfm.cn/live/1262/64k.mp3", Guangdong},
    {7, "南方生活广播", "https://lhttp.qtfm.cn/live/468/64k.mp3", Guangdong},
    {8, "广东新闻广播", "https://lhttp.qtfm.cn/live/1254/64k.mp3", Guangdong},
    {9, "深圳新闻广播", "https://lhttp.qingting.fm/live/1270/64k.mp3", Shenzhen},
    {10, "深圳音乐广播", "https://lhttp.qingting.fm/live/1271/64k.mp3", Shenzhen},
    {11, "深圳交通广播", "https://lhttp.qingting.fm/live/1272/64k.mp3", Shenzhen},
    {12, "深圳生活广播", "https://lhttp.qingting.fm/live/1273/64k.mp3", Shenzhen},
};
constexpr size_t PresetCount = sizeof(Presets) / sizeof(Presets[0]);
static_assert(PresetCount + RadioCatalog::MaxCustom == RadioCatalog::MaxStations,
              "Update the catalog capacity when changing the preset count");
static_assert(Presets[PresetCount - 1].id <= 16, "Preset IDs must fit in the mask");

struct Record {
  uint32_t id;
  size_t nameLength;
  size_t urlLength;
  const char* name;
  const char* url;
  size_t next;
};

struct Text {
  const char* bytes;
  size_t size;
};

bool asciiSpace(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

Text trimmed(const String& value) {
  size_t start = 0;
  size_t end = value.length();
  while (start < end && asciiSpace(value[start])) ++start;
  while (end > start && asciiSpace(value[end - 1])) --end;
  return {start ? value.c_str() + start : value.c_str(), end - start};
}

uint32_t readId(const uint8_t* bytes) {
  return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 |
         uint32_t(bytes[3]) << 24;
}

void writeId(uint8_t* bytes, uint32_t id) {
  for (unsigned i = 0; i < 4; ++i) bytes[i] = uint8_t(id >> (8 * i));
}

void writeSelection(uint8_t* data, bool enabled, uint32_t id) {
  data[1] = enabled;
  data[3] = 1;
  writeId(data + SelectedOffset, id);
}

bool parseId(const String& text, uint32_t& id) {
  if (text.isEmpty() || text.length() > 10 || text[0] == '0') return false;
  id = 0;
  for (unsigned i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    const uint32_t digit = c - '0';
    if (id > (UINT32_MAX - digit) / 10) return false;
    id = id * 10 + digit;
  }
  return true;
}

bool readRecord(const uint8_t* data, size_t size, size_t offset, Record& row) {
  if (offset > size || size - offset < RecordHeaderBytes) return false;
  const uint8_t* field = data + offset;
  row.id = readId(field);
  row.nameLength = field[4];
  row.urlLength = size_t(field[5]) | size_t(field[6]) << 8;
  if (!row.nameLength || row.nameLength > RadioCatalog::MaxNameBytes ||
      !row.urlLength || row.urlLength > RadioCatalog::MaxUrlBytes ||
      row.nameLength + row.urlLength > size - offset - RecordHeaderBytes) return false;
  row.name = reinterpret_cast<const char*>(field + RecordHeaderBytes);
  row.url = row.name + row.nameLength;
  row.next = offset + RecordHeaderBytes + row.nameLength + row.urlLength;
  return true;
}

void writeRecord(uint8_t* field, uint32_t id, Text name, Text url) {
  writeId(field, id);
  field[4] = uint8_t(name.size);
  field[5] = uint8_t(url.size);
  field[6] = uint8_t(url.size >> 8);
  std::memcpy(field + RecordHeaderBytes, name.bytes, name.size);
  std::memcpy(field + RecordHeaderBytes + name.size, url.bytes, url.size);
}

bool matches(Text text, const char* bytes, size_t size) {
  return text.size == size && std::memcmp(text.bytes, bytes, size) == 0;
}

bool validName(const char* bytes, size_t size) {
  if (!size || size > RadioCatalog::MaxNameBytes || bytes[0] == ' ' || bytes[size - 1] == ' ') {
    return false;
  }
  for (size_t i = 0; i < size;) {
    const uint8_t lead = bytes[i++];
    if (lead < 0x80) {
      if (lead < 0x20 || lead == 0x7f) return false;
      continue;
    }
    if (lead < 0xc2 || lead > 0xf4) return false;
    const size_t trailing = lead < 0xe0 ? 1 : (lead < 0xf0 ? 2 : 3);
    if (size - i < trailing) return false;
    const uint8_t first = bytes[i];
    if ((lead == 0xe0 && first < 0xa0) || (lead == 0xed && first >= 0xa0) ||
        (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first >= 0x90)) return false;
    for (size_t j = 0; j < trailing; ++j) {
      if ((uint8_t(bytes[i++]) & 0xc0) != 0x80) return false;
    }
  }
  return true;
}

bool validUrlBytes(const char* bytes, size_t size) {
  if (size < 8 || size > RadioCatalog::MaxUrlBytes) return false;
  size_t authority;
  if (std::memcmp(bytes, "http://", 7) == 0) authority = 7;
  else if (std::memcmp(bytes, "https://", 8) == 0) authority = 8;
  else return false;

  size_t path = authority;
  while (path < size && bytes[path] != '/') {
    // The decoder needs a slash to separate the host from a stream query.
    if (bytes[path] == '?') return false;
    ++path;
  }
  size_t hostEnd = authority;
  while (hostEnd < path && bytes[hostEnd] != ':') ++hostEnd;
  if (hostEnd == authority || bytes[authority] == '.' || bytes[authority] == '-' ||
      bytes[hostEnd - 1] == '-') return false;
  for (size_t i = authority; i < hostEnd; ++i) {
    const char c = bytes[i];
    const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    if (c == '.' && (bytes[i - 1] == '.' || bytes[i - 1] == '-' ||
                     (i + 1 < hostEnd && bytes[i + 1] == '-'))) return false;
    if (!letter && !(c >= '0' && c <= '9') && c != '-' && c != '.') return false;
  }
  if (hostEnd < path) {
    const size_t digits = path - hostEnd - 1;
    if (!digits || digits > 5) return false;
    unsigned port = 0;
    for (size_t i = hostEnd + 1; i < path; ++i) {
      if (bytes[i] < '0' || bytes[i] > '9') return false;
      port = port * 10 + (bytes[i] - '0');
    }
    if (!port || port > 65535) return false;
  }
  for (size_t i = path; i < size; ++i) {
    const uint8_t c = bytes[i];
    if (c < 0x21 || c > 0x7e || c == '#' || c == '\\' || c == '"' || c == '<' || c == '>') {
      return false;
    }
  }
  return true;
}

// A mask bit follows the assigned preset ID even if the display order changes.
uint16_t presetBit(const Preset& preset) { return uint16_t(1U << (preset.id - 1)); }

uint16_t suppressedMask(const uint8_t* data) {
  return uint16_t(data[SuppressedOffset]) | uint16_t(data[SuppressedOffset + 1]) << 8;
}

void writeSuppressedMask(uint8_t* data, uint16_t mask) {
  data[SuppressedOffset] = uint8_t(mask);
  data[SuppressedOffset + 1] = uint8_t(mask >> 8);
}

size_t presetCount(uint16_t suppressed) {
  size_t visible = 0;
  for (const Preset& preset : Presets) {
    if (!(suppressed & presetBit(preset))) ++visible;
  }
  return visible;
}

const Preset* presetAt(uint16_t suppressed, size_t index) {
  for (const Preset& preset : Presets) {
    if (suppressed & presetBit(preset)) continue;
    if (!index) return &preset;
    --index;
  }
  return nullptr;
}

const Preset* presetById(uint32_t id) {
  if (id >= FirstCustomId) return nullptr;
  for (const Preset& preset : Presets) {
    if (preset.id == id) return &preset;
  }
  return nullptr;
}

size_t findRecord(const uint8_t* data, size_t size, size_t offset, uint32_t id, Record& row) {
  while (readRecord(data, size, offset, row)) {
    if (row.id == id) return offset;
    offset = row.next;
  }
  return size;
}

uint32_t listedStationId(const uint8_t* data, size_t size, size_t offset, Text url, uint32_t exceptId = 0) {
  // The stored override replaces the preset URL, even if this is the row being edited.
  uint16_t hidden = suppressedMask(data);
  Record row{};
  while (readRecord(data, size, offset, row)) {
    if (row.id != exceptId && matches(url, row.url, row.urlLength)) return row.id;
    if (const Preset* preset = presetById(row.id)) hidden |= presetBit(*preset);
    offset = row.next;
  }
  for (const Preset& preset : Presets) {
    if (preset.id != exceptId && !(hidden & presetBit(preset)) &&
        matches(url, preset.url, std::strlen(preset.url))) return preset.id;
  }
  return 0;
}

bool recordMatches(const uint8_t* data, size_t size, size_t offset, uint32_t id,
                   const char* url, size_t urlLength) {
  Record row{};
  while (readRecord(data, size, offset, row)) {
    if (row.id == id ||
        (row.urlLength == urlLength && std::memcmp(row.url, url, urlLength) == 0)) return true;
    offset = row.next;
  }
  return false;
}
}  // namespace

bool RadioCatalog::begin() {
  setDefaults();
  nvs_handle_t nvs;
  const esp_err_t opened = nvs_open(SettingsNamespace, NVS_READONLY, &nvs);
  if (opened == ESP_ERR_NVS_NOT_FOUND) {
    m_storageHealthy = true;
    return true;
  }
  if (opened != ESP_OK) return false;
  size_t size = sizeof(m_blob);
  const esp_err_t read = nvs_get_blob(nvs, CatalogKey, m_blob, &size);
  nvs_close(nvs);
  if (read == ESP_ERR_NVS_NOT_FOUND) {
    m_storageHealthy = true;
    return true;
  }
  m_size = size;
  if (read == ESP_OK && m_blob[0] == LegacyVersion && size >= LegacyHeaderBytes &&
      size <= MaxBlobBytes - (HeaderBytes - LegacyHeaderBytes)) {
    // Work with the current layout in RAM. Flash is only updated on a successful mutation.
    std::memmove(m_blob + HeaderBytes, m_blob + LegacyHeaderBytes, size - LegacyHeaderBytes);
    m_blob[0] = Version;
    writeSuppressedMask(m_blob, 0);
    m_size += HeaderBytes - LegacyHeaderBytes;
  }
  if (read != ESP_OK || !validateStored()) {
    setDefaults();
    return false;
  }
  m_storageHealthy = true;
  refreshSelection();
  return true;
}

void RadioCatalog::setDefaults() {
  std::memset(m_blob, 0, HeaderBytes);
  m_blob[0] = Version;
  writeId(m_blob + NextIdOffset, FirstCustomId);
  writeId(m_blob + SelectedOffset, Presets[0].id);
  m_size = HeaderBytes;
  m_storageHealthy = false;
  refreshSelection();
}

void RadioCatalog::refreshSelection() {
  uint32_t selected = readId(m_blob + SelectedOffset);
  if (!selected || indexOf(String(selected)) < 0) selected = stationId(0);
  writeId(m_blob + SelectedOffset, selected);
  m_selectedId = selected ? String(selected) : String();
}

bool RadioCatalog::validateStored() const {
  if (m_size < HeaderBytes || m_size > sizeof(m_blob) ||
      (m_blob[0] != Version && m_blob[0] != OverrideVersion) ||
      m_blob[1] > 1 || m_blob[CountOffset] > MaxCustom || m_blob[3] > 1) return false;
  const uint32_t nextId = readId(m_blob + NextIdOffset);
  if (nextId < FirstCustomId) return false;
  size_t offset = HeaderBytes;
  Record row{};
  for (size_t i = 0; i < m_blob[CountOffset]; ++i) {
    if (!readRecord(m_blob, m_size, offset, row) || row.id < FirstCustomId || row.id >= nextId ||
        !validName(row.name, row.nameLength) || !validUrlBytes(row.url, row.urlLength) ||
        recordMatches(m_blob, offset, HeaderBytes, row.id, row.url, row.urlLength)) return false;
    offset = row.next;
  }
  if (m_blob[0] == Version) return offset == m_size;
  const uint16_t suppressed = suppressedMask(m_blob);
  while (offset < m_size) {
    if (!readRecord(m_blob, m_size, offset, row)) return false;
    const Preset* preset = presetById(row.id);
    if (!preset || (suppressed & presetBit(*preset)) ||
        !validName(row.name, row.nameLength) || !validUrlBytes(row.url, row.urlLength) ||
        recordMatches(m_blob, offset, HeaderBytes, row.id, row.url, row.urlLength)) return false;
    offset = row.next;
  }
  return true;
}

bool RadioCatalog::commit(const uint8_t* data, size_t size) {
  nvs_handle_t nvs;
  if (!m_storageHealthy || nvs_open(SettingsNamespace, NVS_READWRITE, &nvs) != ESP_OK) {
    return false;
  }
  const bool success = nvs_set_blob(nvs, CatalogKey, data, size) == ESP_OK && nvs_commit(nvs) == ESP_OK;
  nvs_close(nvs);
  if (!success) return false;
  std::memcpy(m_blob, data, size);
  m_size = size;
  refreshSelection();
  return true;
}

size_t RadioCatalog::count() const { return presetCount(suppressedMask(m_blob)) + m_blob[CountOffset]; }

size_t RadioCatalog::customRecordsEnd() const {
  // Version 3 keeps its overrides after the existing custom records.
  if (m_blob[0] == Version) return m_size;
  size_t offset = HeaderBytes;
  Record row{};
  for (size_t i = 0; i < m_blob[CountOffset] && readRecord(m_blob, m_size, offset, row); ++i) {
    offset = row.next;
  }
  return offset;
}

bool RadioCatalog::station(size_t index, Station& out) const {
  if (index >= count()) return false;
  Station result;
  const uint16_t suppressed = suppressedMask(m_blob);
  if (const Preset* preset = presetAt(suppressed, index)) {
    result.id = String(preset->id);
    Record override{};
    if (findRecord(m_blob, m_size, customRecordsEnd(), preset->id, override) != m_size) {
      result.name = String(override.name, static_cast<unsigned>(override.nameLength));
      result.url = String(override.url, static_cast<unsigned>(override.urlLength));
    } else {
      result.name = preset->name;
      result.url = preset->url;
    }
    result.group = preset->group;
    result.builtIn = true;
  } else {
    size_t offset = HeaderBytes;
    Record row{};
    for (size_t i = presetCount(suppressed); i <= index; ++i) {
      if (!readRecord(m_blob, m_size, offset, row)) return false;
      offset = row.next;
    }
    result.id = String(row.id);
    result.name = String(row.name, static_cast<unsigned>(row.nameLength));
    result.url = String(row.url, static_cast<unsigned>(row.urlLength));
  }
  if (result.id.isEmpty() || result.name.isEmpty() || result.url.isEmpty()) return false;
  out = std::move(result);
  return true;
}

int RadioCatalog::indexOf(const String& id) const {
  uint32_t numericId;
  if (!parseId(id, numericId)) return -1;
  const uint16_t suppressed = suppressedMask(m_blob);
  size_t index = 0;
  for (const Preset& preset : Presets) {
    if (suppressed & presetBit(preset)) continue;
    if (preset.id == numericId) return static_cast<int>(index);
    ++index;
  }
  size_t offset = HeaderBytes;
  Record row{};
  for (size_t i = 0; i < m_blob[CountOffset] && readRecord(m_blob, m_size, offset, row); ++i) {
    if (row.id == numericId) return static_cast<int>(index);
    offset = row.next;
    ++index;
  }
  return -1;
}

uint32_t RadioCatalog::stationId(size_t index) const {
  if (index >= count()) return 0;
  const uint16_t suppressed = suppressedMask(m_blob);
  if (const Preset* preset = presetAt(suppressed, index)) return preset->id;
  size_t offset = HeaderBytes;
  Record row{};
  for (size_t i = presetCount(suppressed); i <= index; ++i) {
    if (!readRecord(m_blob, m_size, offset, row)) return 0;
    offset = row.next;
  }
  return row.id;
}

bool RadioCatalog::setSelection(bool enabled, const String& id) {
  const String& requested = id.isEmpty() ? m_selectedId : id;
  uint32_t selection = 0;
  if (!requested.isEmpty() && (!parseId(requested, selection) || indexOf(requested) < 0)) {
    return false;
  }
  return saveSelection(enabled, selection);
}

bool RadioCatalog::saveSelection(bool enabled, uint32_t selection) {
  if (hasSavedMode() && radioMode() == enabled && readId(m_blob + SelectedOffset) == selection) {
    return true;
  }
  std::unique_ptr<uint8_t[]> draft(new (std::nothrow) uint8_t[m_size]);
  if (!draft) return false;
  std::memcpy(draft.get(), m_blob, m_size);
  writeSelection(draft.get(), enabled, selection);
  return commit(draft.get(), m_size);
}

RadioCatalog::Result RadioCatalog::selectOrAdd(const Station& station) {
  const uint32_t existing = listedStationId(m_blob, m_size, HeaderBytes, trimmed(station.url));
  if (existing) return saveSelection(true, existing) ? Result::Ok : Result::StorageError;
  return addStations(&station, 1, true);
}

RadioCatalog::Result RadioCatalog::add(const Station* stations, size_t count) {
  return addStations(stations, count, false);
}

RadioCatalog::Result RadioCatalog::addStations(const Station* stations, size_t count, bool selectFirst) {
  if (!stations || !count) return Result::Invalid;
  if (count > MaxCustom - m_blob[CountOffset]) return Result::Full;
  if (!m_storageHealthy) return Result::StorageError;
  std::unique_ptr<uint8_t[]> draft(new (std::nothrow) uint8_t[MaxBlobBytes]);
  if (!draft) return Result::StorageError;
  const size_t customEnd = customRecordsEnd();
  const size_t overrideBytes = m_size - customEnd;
  std::memcpy(draft.get(), m_blob, customEnd);
  size_t size = customEnd;
  uint32_t nextId = readId(m_blob + NextIdOffset);
  const uint32_t firstAdded = nextId;
  if (count > UINT32_MAX - nextId) return Result::Full;
  for (size_t i = 0; i < count; ++i) {
    const Text name = trimmed(stations[i].name);
    const Text url = trimmed(stations[i].url);
    if (!validName(name.bytes, name.size) || !validUrlBytes(url.bytes, url.size)) return Result::Invalid;
    if (listedStationId(m_blob, m_size, HeaderBytes, url) ||
        recordMatches(draft.get(), size, customEnd, nextId, url.bytes, url.size)) {
      return Result::Duplicate;
    }
    const size_t recordSize = RecordHeaderBytes + name.size + url.size;
    if (recordSize > MaxBlobBytes - overrideBytes - size) return Result::Full;
    writeRecord(draft.get() + size, nextId++, name, url);
    size += recordSize;
  }
  std::memcpy(draft.get() + size, m_blob + customEnd, overrideBytes);
  draft[CountOffset] = uint8_t(draft[CountOffset] + count);
  writeId(draft.get() + NextIdOffset, nextId);
  if (selectFirst) writeSelection(draft.get(), true, firstAdded);
  else if (m_selectedId.isEmpty()) writeId(draft.get() + SelectedOffset, firstAdded);
  return commit(draft.get(), size + overrideBytes) ? Result::Ok : Result::StorageError;
}

RadioCatalog::Result RadioCatalog::edit(const String& id, const Station& replacement) {
  uint32_t numericId;
  if (!parseId(id, numericId)) return Result::Invalid;
  const Text name = trimmed(replacement.name);
  const Text url = trimmed(replacement.url);
  if (!validName(name.bytes, name.size) || !validUrlBytes(url.bytes, url.size)) return Result::Invalid;
  const Preset* preset = presetById(numericId);
  if (preset && (suppressedMask(m_blob) & presetBit(*preset))) return Result::Missing;

  const size_t customEnd = customRecordsEnd();
  const size_t searchEnd = preset ? m_size : customEnd;
  Record old{};
  const size_t offset = findRecord(m_blob, searchEnd, preset ? customEnd : HeaderBytes, numericId, old);
  const bool stored = offset < searchEnd;
  if (!preset && !stored) return Result::Missing;
  const bool defaults = preset && matches(name, preset->name, std::strlen(preset->name)) &&
                        matches(url, preset->url, std::strlen(preset->url));
  if ((!stored && defaults) || (stored && !defaults && matches(name, old.name, old.nameLength) &&
                                matches(url, old.url, old.urlLength))) return Result::Ok;
  if (listedStationId(m_blob, m_size, HeaderBytes, url, numericId)) return Result::Duplicate;
  if (!m_storageHealthy) return Result::StorageError;

  const size_t suffix = stored ? old.next : offset;
  const size_t recordSize = defaults ? 0 : RecordHeaderBytes + name.size + url.size;
  const size_t size = offset + recordSize + (m_size - suffix);
  if (size > MaxBlobBytes) return Result::Full;
  std::unique_ptr<uint8_t[]> draft(new (std::nothrow) uint8_t[size]);
  if (!draft) return Result::StorageError;
  std::memcpy(draft.get(), m_blob, offset);
  if (recordSize) writeRecord(draft.get() + offset, numericId, name, url);
  std::memcpy(draft.get() + offset + recordSize, m_blob + suffix, m_size - suffix);
  const bool hasOverrides = preset ? size > customEnd : customEnd < m_size;
  draft[0] = hasOverrides ? OverrideVersion : Version;
  return commit(draft.get(), size) ? Result::Ok : Result::StorageError;
}

bool RadioCatalog::containsUrl(const String& url) const {
  const Text address = trimmed(url);
  return address.size && listedStationId(m_blob, m_size, HeaderBytes, address);
}

RadioCatalog::Result RadioCatalog::remove(const String& id) {
  return removeMany(&id, 1);
}

RadioCatalog::Result RadioCatalog::removeMany(const String* ids, size_t amount) {
  if (!ids || !amount || amount > MaxStations) return Result::Invalid;
  bool removed[MaxStations] = {};
  for (size_t i = 0; i < amount; ++i) {
    uint32_t id;
    if (!parseId(ids[i], id)) return Result::Invalid;
    const int index = indexOf(ids[i]);
    if (index < 0) return Result::Missing;
    if (removed[index]) return Result::Invalid;
    removed[index] = true;
  }
  if (!m_storageHealthy) return Result::StorageError;

  std::unique_ptr<uint8_t[]> draft(new (std::nothrow) uint8_t[m_size]);
  if (!draft) return Result::StorageError;
  std::memcpy(draft.get(), m_blob, HeaderBytes);
  const size_t total = count();
  const uint16_t suppressed = suppressedMask(m_blob);
  uint16_t keepSuppressed = suppressed;
  size_t index = 0;
  for (const Preset& preset : Presets) {
    const uint16_t bit = presetBit(preset);
    if (suppressed & bit) continue;
    if (removed[index++]) keepSuppressed |= bit;
  }
  writeSuppressedMask(draft.get(), keepSuppressed);

  uint8_t retained = 0;
  size_t offset = HeaderBytes;
  size_t size = HeaderBytes;
  Record row{};
  for (; index < total; ++index) {
    if (!readRecord(m_blob, m_size, offset, row)) return Result::StorageError;
    if (!removed[index]) {
      const size_t recordSize = row.next - offset;
      std::memcpy(draft.get() + size, m_blob + offset, recordSize);
      size += recordSize;
      ++retained;
    }
    offset = row.next;
  }
  draft[CountOffset] = retained;
  const size_t retainedCustomEnd = size;
  while (offset < m_size) {
    if (!readRecord(m_blob, m_size, offset, row)) return Result::StorageError;
    const Preset* preset = presetById(row.id);
    if (!preset) return Result::StorageError;
    if (!(keepSuppressed & presetBit(*preset))) {
      const size_t recordSize = row.next - offset;
      std::memcpy(draft.get() + size, m_blob + offset, recordSize);
      size += recordSize;
    }
    offset = row.next;
  }
  draft[0] = size == retainedCustomEnd ? Version : OverrideVersion;

  const int selected = indexOf(m_selectedId);
  if (selected >= 0 && removed[selected]) {
    uint32_t replacement = 0;
    for (size_t displacement = 1; displacement < total; ++displacement) {
      const size_t next = (static_cast<size_t>(selected) + displacement) % total;
      if (!removed[next]) {
        replacement = stationId(next);
        break;
      }
    }
    writeId(draft.get() + SelectedOffset, replacement);
  }
  return commit(draft.get(), size) ? Result::Ok : Result::StorageError;
}

RadioCatalog::Result RadioCatalog::restorePresets() {
  const uint16_t suppressed = suppressedMask(m_blob);
  uint16_t keepSuppressed = suppressed;
  for (const Preset& preset : Presets) {
    const uint16_t bit = presetBit(preset);
    if ((suppressed & bit) &&
        !listedStationId(m_blob, m_size, HeaderBytes, {preset.url, std::strlen(preset.url)})) {
      keepSuppressed &= uint16_t(~bit);
    }
  }
  if (keepSuppressed == suppressed) return Result::Ok;
  if (!m_storageHealthy) return Result::StorageError;

  std::unique_ptr<uint8_t[]> draft(new (std::nothrow) uint8_t[m_size]);
  if (!draft) return Result::StorageError;
  std::memcpy(draft.get(), m_blob, m_size);
  writeSuppressedMask(draft.get(), keepSuppressed);
  if (m_selectedId.isEmpty()) {
    if (const Preset* first = presetAt(keepSuppressed, 0)) {
      writeId(draft.get() + SelectedOffset, first->id);
    }
  }
  return commit(draft.get(), m_size) ? Result::Ok : Result::StorageError;
}

bool RadioCatalog::validUrl(const String& url) { return validUrlBytes(url.c_str(), url.length()); }
