#include "oled_saver.h"

#include <LittleFS.h>
#include <Preferences.h>
#include <esp_littlefs.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <mbedtls/base64.h>

#include <cstdlib>
#include <cstring>
#include <new>

#include "oled_rule.h"

namespace {
using OledRules::Text;

constexpr char kPartition[] = "spiffs";
constexpr char kMountPath[] = "/littlefs";
constexpr char kDirectory[] = "/oled-savers";
constexpr char kStagedPath[] = "/oled-savers/.incoming";
constexpr char kNvsNamespace[] = "oled_saver";
constexpr char kSelectedKey[] = "selected";
constexpr char kInitializingKey[] = "initializing";
constexpr size_t kHeaderBytes = 256;
constexpr size_t kMaxRuleBytes = 8 * 1024;
constexpr size_t kMaxFrames = 60;
constexpr size_t kEncodedFrameBytes = 1368;
constexpr size_t kMaxCells = 64 * 32;
constexpr uint32_t kMaxFrameCost = 65536;
constexpr uint32_t kSliceCost = 4096;
constexpr int64_t kSliceMicros = 1000;
constexpr uint32_t kRuleDeadlineMs = 1000;

enum class PackageType : uint8_t { Frames, Rule };
enum class FramePhase : uint8_t { Idle, Update, Draw };

struct FreeBuffer {
  void operator()(uint8_t* ptr) const { free(ptr); }
};
using Buffer = std::unique_ptr<uint8_t, FreeBuffer>;

bool fail(String& message, const char* reason) {
  message = reason;
  return false;
}

bool isImportedId(const char* id) {
  if (!id || std::strlen(id) != 8) return false;
  for (size_t index = 0; index < 8; ++index) {
    const char ch = id[index];
    if ((ch < '0' || ch > '9') && (ch < 'a' || ch > 'f')) return false;
  }
  return true;
}

void packagePath(const char* id, char (&path)[32]) {
  snprintf(path, sizeof(path), "%s/%s.oled", kDirectory, id);
}

bool packageId(const char* basename, char (&id)[9]) {
  if (!basename || std::strlen(basename) != 13 || std::strcmp(basename + 8, ".oled")) return false;
  std::memcpy(id, basename, 8);
  id[8] = '\0';
  return isImportedId(id);
}

bool saveSelection(const char* id) {
  Preferences prefs;
  return prefs.begin(kNvsNamespace, false) && prefs.putString(kSelectedKey, id) == std::strlen(id);
}

bool eraseSelection() {
  Preferences prefs;
  return prefs.begin(kNvsNamespace, false) && (!prefs.isKey(kSelectedKey) || prefs.remove(kSelectedKey));
}

bool partitionIsErased() {
  const esp_partition_t* partition =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, kPartition);
  if (!partition || partition->encrypted) return false;
  constexpr size_t kBlockBytes = 4096;
  Buffer block(static_cast<uint8_t*>(malloc(kBlockBytes)));
  if (!block) return false;

  for (size_t offset = 0; offset < partition->size; offset += kBlockBytes) {
    const size_t length = min(kBlockBytes, size_t(partition->size) - offset);
    if (esp_partition_read_raw(partition, offset, block.get(), length) != ESP_OK) return false;
    for (size_t byte = 0; byte < length; ++byte) {
      if (block.get()[byte] != 0xff) return false;
    }
    if ((offset / kBlockBytes) % 32 == 31) delay(1);
  }
  return true;
}

bool claimEmptyPartition() {
  Preferences prefs;
  if (!prefs.begin(kNvsNamespace, false)) return false;
  if (prefs.getBool(kInitializingKey, false)) return true;
  // A power loss while creating LittleFS must not prevent the next import.
  return partitionIsErased() && prefs.putBool(kInitializingKey, true) == sizeof(bool);
}

bool finishPartitionInitialization() {
  Preferences prefs;
  return prefs.begin(kNvsNamespace, false) &&
         (!prefs.isKey(kInitializingKey) || prefs.remove(kInitializingKey));
}

Text trim(Text text) {
  while (text.size && (*text.data == ' ' || *text.data == '\t')) {
    ++text.data;
    --text.size;
  }
  while (text.size && (text.data[text.size - 1] == ' ' || text.data[text.size - 1] == '\t')) --text.size;
  return text;
}

bool matches(Text text, const char* literal) {
  return text.size == std::strlen(literal) && std::memcmp(text.data, literal, text.size) == 0;
}

class Lines {
public:
  explicit Lines(Text input) : m_input(input) {}

  bool next(Text& line) {
    while (consumed < m_input.size) {
      const size_t start = consumed;
      while (consumed < m_input.size && m_input.data[consumed] != '\n') ++consumed;
      size_t length = consumed - start;
      if (length && m_input.data[start + length - 1] == '\r') --length;
      if (consumed < m_input.size) ++consumed;
      ++number;
      line = trim({m_input.data + start, length});
      if (line.size && line.data[0] != '#') return true;
    }
    return false;
  }

  size_t number = 0;
  size_t consumed = 0;

private:
  Text m_input;
};

bool assignment(Text line, Text& key, Text& value) {
  const auto* delimiter = static_cast<const char*>(std::memchr(line.data, '=', line.size));
  if (!delimiter) return false;
  const size_t offset = delimiter - line.data;
  key = trim({line.data, offset});
  value = trim({delimiter + 1, line.size - offset - 1});
  return key.size && value.size;
}

bool parseNumber(Text text, unsigned minValue, unsigned maxValue, unsigned& result) {
  if (!text.size) return false;
  unsigned value = 0;
  for (size_t index = 0; index < text.size; ++index) {
    const unsigned digit = unsigned(text.data[index] - '0');
    if (digit > 9 || value > maxValue / 10) return false;
    value = value * 10 + digit;
    if (value > maxValue) return false;
  }
  if (value < minValue) return false;
  result = value;
  return true;
}

bool validName(Text name) {
  if (!name.size || name.size >= sizeof(OledSaverInfo::name)) return false;
  // Accept canonical UTF-8, excluding control codepoints.
  const auto* data = reinterpret_cast<const uint8_t*>(name.data);
  size_t index = 0;
  while (index < name.size) {
    const uint8_t lead = data[index++];
    if (lead >= 0x20 && lead <= 0x7e) continue;
    if (lead < 0xc2 || lead > 0xf4) return false;
    const unsigned continuation = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    if (name.size - index < continuation) return false;
    uint32_t point = lead & (0x7fu >> (continuation + 1));
    for (unsigned tail = 0; tail < continuation; ++tail) {
      const uint8_t byte = data[index++];
      if ((byte & 0xc0) != 0x80) return false;
      point = (point << 6) | (byte & 0x3f);
    }
    const uint32_t minPoint = continuation == 1 ? 0xa0 : continuation == 2 ? 0x800 : 0x10000;
    if (point < minPoint || point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff)) return false;
  }
  return true;
}

bool readHeader(Lines& lines, OledSaverInfo& info, PackageType& type) {
  Text line, key, value;
  if (!lines.next(line) || !matches(line, "LD-OLED 1") || !lines.next(line) ||
      !assignment(line, key, value) || !matches(key, "name") || !validName(value)) return false;
  std::memcpy(info.name, value.data, value.size);
  info.name[value.size] = '\0';
  if (!lines.next(line) || lines.consumed >= kHeaderBytes || !assignment(line, key, value) ||
      !matches(key, "type")) return false;
  if (matches(value, "frames")) type = PackageType::Frames;
  else if (matches(value, "rule")) type = PackageType::Rule;
  else return false;
  return true;
}

bool parseFrame(Text value, unsigned& duration, uint8_t* pixels) {
  const auto* comma = static_cast<const char*>(std::memchr(value.data, ',', value.size));
  if (!comma) return false;
  const size_t offset = comma - value.data;
  const Text encoded = trim({comma + 1, value.size - offset - 1});
  if (!parseNumber(trim({value.data, offset}), 84, 5000, duration) ||
      encoded.size != kEncodedFrameBytes ||
      encoded.data[encoded.size - 1] != '=' || encoded.data[encoded.size - 2] != '=') return false;

  for (size_t index = 0; index < encoded.size - 2; ++index) {
    const char ch = encoded.data[index];
    if ((ch < 'A' || ch > 'Z') && (ch < 'a' || ch > 'z') &&
        (ch < '0' || ch > '9') && ch != '+' && ch != '/') return false;
  }
  size_t decoded = 0;
  return mbedtls_base64_decode(pixels, OledSaverLibrary::kFrameBytes, &decoded,
                              reinterpret_cast<const unsigned char*>(encoded.data), encoded.size) == 0 &&
         decoded == OledSaverLibrary::kFrameBytes;
}

bool due(uint32_t now, uint32_t deadline) {
  return static_cast<int32_t>(now - deadline) >= 0;
}
}  // namespace

struct OledSaverLibrary::Package {
  OledSaverInfo info;
  PackageType type = PackageType::Frames;
  Buffer bitmaps;
  uint16_t durations[kMaxFrames] = {};
  size_t frames = 0;

  OledRules::Expression init, next, draw;
  uint8_t width = 0;
  uint8_t height = 0;
  bool wrap = false;
  uint32_t seed = 0;
  uint16_t periodMs = 0;

  bool parseFrames(Lines& lines, size_t size, size_t keepFrames, String& error) {
    const size_t retained = min(keepFrames, min(kMaxFrames, size / kEncodedFrameBytes));
    if (retained) {
      bitmaps.reset(static_cast<uint8_t*>(ps_malloc(retained * kFrameBytes)));
      if (!bitmaps) return fail(error, "屏保内存不足。");
    }
    uint8_t discard[kFrameBytes];
    Text line, key, value;
    while (lines.next(line)) {
      if (frames == kMaxFrames) return fail(error, "逐帧动画最多 60 帧。");
      uint8_t* pixels = frames < retained ? bitmaps.get() + frames * kFrameBytes : discard;
      unsigned duration;
      if (!assignment(line, key, value) || !matches(key, "frame") || !parseFrame(value, duration, pixels)) {
        error = "逐帧数据无效，行号 " + String(lines.number) + "。";
        return false;
      }
      durations[frames++] = static_cast<uint16_t>(duration);
    }
    if (frames == 0) return fail(error, "逐帧动画至少需要一帧。");
    return true;
  }

  bool parseRule(Lines& lines, String& error) {
    constexpr unsigned kSize = 1u << 0, kFps = 1u << 1, kEdge = 1u << 2, kSeed = 1u << 3;
    constexpr unsigned kInit = 1u << 4, kNext = 1u << 5, kDraw = 1u << 6;
    constexpr unsigned kRequired = kSize | kFps | kEdge | kSeed | kInit | kNext | kDraw;
    const char* keys[] = {"size", "fps", "edge", "seed", "init", "next", "draw"};
    unsigned fields = 0;
    Text line, key, value;
    while (lines.next(line)) {
      if (!assignment(line, key, value)) {
        error = "规则字段无效，行号 " + String(lines.number) + "。";
        return false;
      }
      unsigned field = 0;
      for (unsigned index = 0; index < sizeof(keys) / sizeof(keys[0]); ++index) {
        if (matches(key, keys[index])) {
          field = 1u << index;
          break;
        }
      }
      if (!field || (fields & field)) {
        error = "未知或重复的规则字段，行号 " + String(lines.number) + "。";
        return false;
      }
      fields |= field;
      unsigned number = 0;
      bool good = false;
      switch (field) {
        case kSize:
          if (matches(value, "32x16")) { width = 32; height = 16; }
          if (matches(value, "64x32")) { width = 64; height = 32; }
          good = width != 0;
          break;
        case kFps:
          good = parseNumber(value, 1, 10, number);
          if (good) periodMs = static_cast<uint16_t>((1000 + number - 1) / number);
          break;
        case kEdge:
          wrap = matches(value, "wrap");
          good = wrap || matches(value, "dead");
          break;
        case kSeed:
          good = parseNumber(value, 0, 32767, number);
          if (good) seed = number;
          break;
        case kInit:
        case kNext:
        case kDraw: {
          auto& program = field == kInit ? init : field == kNext ? next : draw;
          size_t errorOffset = 0;
          good = program.compile(value, errorOffset);
          if (!good) {
            const size_t column = (value.data - line.data) + errorOffset + 1;
            error = "规则表达式无效或过于复杂，行号 " + String(lines.number) +
                    "，字段内第 " + String(column) + " 列。";
            return false;
          }
          break;
        }
      }
      if (!good) {
        error = "规则字段值无效，行号 " + String(lines.number) + "。";
        return false;
      }
    }
    if (fields != kRequired) return fail(error, "规则缺少必要字段。");
    const uint32_t cost = uint32_t(width) * height * (max(init.cost(), next.cost()) + draw.cost());
    return cost <= kMaxFrameCost || fail(error, "规则超过每帧计算预算，请简化表达式或选择 32x16。");
  }

  bool parse(const uint8_t* data, size_t length, size_t keepFrames, String& error) {
    if (!data || !length || length > kMaxBytes) return fail(error, "屏保文件超过 96 KiB 或为空。");
    for (size_t index = 0; index < length; ++index) {
      const uint8_t byte = data[index];
      if (byte < 0x20 && byte != '\n' && byte != '\r' && byte != '\t')
        return fail(error, "屏保文件应使用 UTF-8 文本格式。");
    }
    Lines lines({reinterpret_cast<const char*>(data), length});
    if (!readHeader(lines, info, type)) return fail(error, "无效的屏保文件头、名称或类型。");
    if (type == PackageType::Frames) return parseFrames(lines, length, keepFrames, error);
    if (length > kMaxRuleBytes) return fail(error, "规则文件最多 8 KiB。");
    return parseRule(lines, error);
  }
};

struct OledSaverLibrary::Playback {
  uint8_t cells[2][kMaxCells] = {};
  uint8_t pixels[kFrameBytes] = {};
  FramePhase phase = FramePhase::Idle;
  size_t cursor = 0;
  size_t frameIndex = 0;
  uint8_t front = 0;
  uint8_t level = 0;
  uint16_t frameNumber = 0;
  uint32_t dueAt = 0;
  uint32_t frameStartedAt = 0;
  bool first = true;

  enum class Result { Pending, Ready, Failed };

  Result rule(const Package& package, uint32_t now, uint8_t audioLevel, bool preview) {
    if (phase == FramePhase::Idle) {
      if (!due(now, dueAt)) return Result::Pending;
      frameStartedAt = now;
      level = audioLevel;
      cursor = 0;
      phase = FramePhase::Update;
    }
    // A stale partial image is never exposed to the OLED.
    if (!preview && now - frameStartedAt > kRuleDeadlineMs) return Result::Failed;

    const size_t cellCount = size_t(package.width) * package.height;
    const uint8_t scale = 128 / package.width;
    const int64_t yieldAt = preview ? 0 : esp_timer_get_time() + kSliceMicros;
    uint32_t cost = 0;
    while (preview || cost < kSliceCost) {
      const bool hasTime = preview || (cursor & 15u) || esp_timer_get_time() < yieldAt;
      if (!hasTime) return Result::Pending;
      const OledRules::Grid grid = {cells[front], package.width, package.height, package.wrap};
      const auto& expression = phase == FramePhase::Draw ? package.draw : first ? package.init : package.next;
      if (!preview && cost + expression.cost() > kSliceCost) return Result::Pending;
      const uint8_t x = static_cast<uint8_t>(cursor % package.width);
      const uint8_t y = static_cast<uint8_t>(cursor / package.width);
      const OledRules::Context ctx = {&grid, x, y, level, frameNumber, package.seed};
      int16_t result = 0;
      if (!expression.evaluate(ctx, result)) return Result::Failed;
      cost += expression.cost();

      if (phase == FramePhase::Update) {
        cells[1 - front][cursor] = static_cast<uint8_t>(constrain(result, 0, 3));
      } else if (result != 0) {
        const uint8_t px = x * scale;
        const uint8_t py = y * scale;
        const uint8_t mask = ((1u << scale) - 1u) << (py & 7);
        const size_t offset = px + (py >> 3) * 128;
        for (uint8_t column = 0; column < scale; ++column) pixels[offset + column] |= mask;
      }

      if (++cursor < cellCount) continue;
      cursor = 0;
      if (phase == FramePhase::Update) {
        front = 1 - front;
        std::memset(pixels, 0, sizeof(pixels));
        phase = FramePhase::Draw;
        continue;
      }
      first = false;
      frameNumber = (frameNumber + 1) & 0x7fffu;
      dueAt = due(now, frameStartedAt + package.periodMs) ? now : frameStartedAt + package.periodMs;
      phase = FramePhase::Idle;
      return Result::Ready;
    }
    return Result::Pending;
  }
};

OledSaverLibrary oledSavers;
OledSaverLibrary::OledSaverLibrary() = default;
OledSaverLibrary::~OledSaverLibrary() = default;

bool OledSaverLibrary::mount(bool initialize) {
  if (!m_mounted) {
    if (m_mountAttempted && !initialize) return false;
    m_mountAttempted = true;
    m_mounted = LittleFS.begin(false, kMountPath, 4, kPartition);
    if (!m_mounted && initialize && claimEmptyPartition() && esp_littlefs_format(kPartition) == ESP_OK)
      m_mounted = LittleFS.begin(false, kMountPath, 4, kPartition);
  }
  return m_mounted && (!initialize || finishPartitionInitialization());
}

void OledSaverLibrary::begin() {
  Preferences prefs;
  char id[sizeof(m_selectedId)] = {};
  if (prefs.begin(kNvsNamespace, true) && prefs.isKey(kSelectedKey)) prefs.getString(kSelectedKey, id, sizeof(id));
  if (std::strcmp(id, "life") == 0) {
    activate("life", nullptr);
  } else if (isImportedId(id)) {
    String error;
    auto loaded = load(id, false, error);
    if (loaded) activate(id, std::move(loaded));
    else log_w("Could not load OLED saver %s: %s", id, error.c_str());
  }
}

bool OledSaverLibrary::factoryReset() {
  if (mount(false)) {
    File directory = LittleFS.open(kDirectory, FILE_READ);
    if (directory && directory.isDirectory()) {
      // Deleting can invalidate a LittleFS directory iterator. Restart it after each unlink.
      for (;;) {
        char id[9] = {};
        for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
          if (!entry.isDirectory() && packageId(entry.name(), id)) break;
          id[0] = '\0';
        }
        if (!id[0]) break;
        char path[32];
        packagePath(id, path);
        if (!LittleFS.remove(path)) return false;
        directory.rewindDirectory();
        delay(1);
      }
    }
    if (LittleFS.exists(kStagedPath) && !LittleFS.remove(kStagedPath)) return false;
  }
  if (!eraseSelection()) return false;
  activate("fish", nullptr);
  return true;
}

size_t OledSaverLibrary::list(OledSaverInfo* out, size_t capacity) {
  if (!out || !capacity || !mount(false)) return 0;
  File directory = LittleFS.open(kDirectory, FILE_READ);
  if (!directory || !directory.isDirectory()) return 0;
  size_t count = 0;
  while (count < capacity) {
    File entry = directory.openNextFile();
    if (!entry) break;
    auto& info = out[count];
    if (entry.isDirectory() || !packageId(entry.name(), info.id)) continue;
    char header[kHeaderBytes];
    const size_t read = entry.read(reinterpret_cast<uint8_t*>(header), sizeof(header));
    Lines lines({header, read});
    PackageType type;
    if (!readHeader(lines, info, type)) std::memcpy(info.name, info.id, sizeof(info.id));
    ++count;
  }
  return count;
}

File OledSaverLibrary::openPackage(const char* id) {
  if (!isImportedId(id) || !mount(false)) return {};
  char path[32];
  packagePath(id, path);
  File file = LittleFS.open(path, FILE_READ);
  if (!file || file.isDirectory() || file.size() == 0 || file.size() > kMaxBytes) return {};
  return file;
}

std::unique_ptr<OledSaverLibrary::Package> OledSaverLibrary::load(const char* id, bool previewOnly, String& error) {
  File file = openPackage(id);
  if (!file) {
    fail(error, "无法读取该屏保文件。");
    return nullptr;
  }
  const size_t length = file.size();
  Buffer data(static_cast<uint8_t*>(ps_malloc(length)));
  auto package = std::unique_ptr<Package>(new (std::nothrow) Package);
  if (!data || !package) {
    fail(error, "屏保内存不足。");
    return nullptr;
  }
  const size_t bytes = file.read(data.get(), length);
  file.close();
  if (bytes != length) {
    fail(error, "屏保文件读取不完整。");
    return nullptr;
  }
  if (!package->parse(data.get(), length, previewOnly ? 1 : kMaxFrames, error)) return nullptr;
  std::memcpy(package->info.id, id, sizeof(package->info.id));
  return package;
}

bool OledSaverLibrary::import(const uint8_t* data, size_t length, OledSaverInfo& out, String& error) {
  auto package = std::unique_ptr<Package>(new (std::nothrow) Package);
  if (!package) return fail(error, "屏保内存不足。");
  if (!package->parse(data, length, 0, error)) return false;
  if (!mount(true)) return fail(error, "屏保存储不可用。");
  if (!LittleFS.exists(kDirectory) && !LittleFS.mkdir(kDirectory))
    return fail(error, "无法创建屏保目录。");

  File directory = LittleFS.open(kDirectory, FILE_READ);
  if (!directory || !directory.isDirectory()) return fail(error, "无法打开屏保目录。");
  size_t count = 0;
  for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
    char id[9];
    if (!entry.isDirectory() && packageId(entry.name(), id) && ++count >= kMaxPackages)
      return fail(error, "已保存 32 个屏保，请先删除一个。");
  }
  directory.close();

  char path[32];
  bool freeSlot = false;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    snprintf(package->info.id, sizeof(package->info.id), "%08lx", static_cast<unsigned long>(esp_random()));
    packagePath(package->info.id, path);
    if (!LittleFS.exists(path)) {
      freeSlot = true;
      break;
    }
  }
  if (!freeSlot) return fail(error, "无法分配新的屏保编号。");

  File staged = LittleFS.open(kStagedPath, FILE_WRITE);
  if (!staged) return fail(error, "无法创建屏保文件。");
  const size_t written = staged.write(data, length);
  staged.flush();
  staged.close();
  // Re-open the committed staging file before renaming to catch write/flush failures.
  File check = LittleFS.open(kStagedPath, FILE_READ);
  bool complete = check && written == length && check.size() == length;
  uint8_t block[256];
  for (size_t offset = 0; complete && offset < length; offset += sizeof(block)) {
    const size_t size = min(sizeof(block), length - offset);
    complete = check.read(block, size) == size && std::memcmp(block, data + offset, size) == 0;
  }
  check.close();
  if (!complete || !LittleFS.rename(kStagedPath, path)) {
    LittleFS.remove(kStagedPath);
    return fail(error, "保存屏保失败。");
  }
  out = package->info;
  return true;
}

bool OledSaverLibrary::select(const char* id, String& error) {
  if (!id || !*id) return fail(error, "没有选择屏保。");
  if (std::strcmp(id, m_selectedId) == 0) return true;
  std::unique_ptr<Package> package;
  if (std::strcmp(id, "fish") && std::strcmp(id, "life")) {
    if (!isImportedId(id)) return fail(error, "未知的屏保编号。");
    package = load(id, false, error);
    if (!package) return false;
  }
  if (!saveSelection(id)) return fail(error, "无法保存当前屏保。");
  activate(id, std::move(package));
  return true;
}

bool OledSaverLibrary::remove(const char* id, String& error) {
  if (!isImportedId(id) || !mount(false)) return fail(error, "无法删除该屏保。");
  char path[32];
  packagePath(id, path);
  if (!LittleFS.remove(path)) return fail(error, "删除屏保失败。");
  if (std::strcmp(id, m_selectedId) == 0) {
    activate("fish", nullptr);
    // Missing imported IDs already fall back to Fish after a restart.
    if (!saveSelection("fish")) log_w("Could not clear selection of removed OLED saver");
  }
  return true;
}

bool OledSaverLibrary::preview(const char* id, uint8_t frame[kFrameBytes], String& error) {
  auto package = load(id, true, error);
  if (!package) return false;
  if (package->type == PackageType::Frames) {
    std::memcpy(frame, package->bitmaps.get(), kFrameBytes);
    return true;
  }
  auto playback = std::unique_ptr<Playback>(new (std::nothrow) Playback);
  if (!playback) return fail(error, "屏保内存不足。");
  if (playback->rule(*package, 0, 0, true) != Playback::Result::Ready)
    return fail(error, "此屏保的规则无法运行。");
  std::memcpy(frame, playback->pixels, kFrameBytes);
  return true;
}

OledSaverKind OledSaverLibrary::kind() const {
  if (m_package) return OledSaverKind::Imported;
  return std::strcmp(m_selectedId, "life") == 0 ? OledSaverKind::Life : OledSaverKind::Fish;
}

void OledSaverLibrary::activate(const char* id, std::unique_ptr<Package> package) {
  stop();
  std::memmove(m_selectedId, id, std::strlen(id) + 1);
  m_package = std::move(package);
  ++m_revision;
}

void OledSaverLibrary::start(uint32_t now) {
  if (!m_package) return;
  m_playback.reset(new (std::nothrow) Playback);
  if (!m_playback) {
    log_w("Could not allocate OLED saver playback");
    activate("fish", nullptr);
    return;
  }
  m_playback->dueAt = now;
}

void OledSaverLibrary::stop() {
  m_playback.reset();
}

const uint8_t* OledSaverLibrary::tick(uint32_t now, uint8_t level) {
  if (!m_package || !m_playback) return nullptr;
  auto& playback = *m_playback;
  if (m_package->type == PackageType::Frames) {
    if (!due(now, playback.dueAt)) return nullptr;
    const size_t index = playback.frameIndex;
    playback.dueAt = now + m_package->durations[index];
    playback.frameIndex = (index + 1) % m_package->frames;
    return m_package->bitmaps.get() + index * kFrameBytes;
  }
  switch (playback.rule(*m_package, now, level, false)) {
    case Playback::Result::Ready: return playback.pixels;
    case Playback::Result::Failed:
      log_w("OLED saver %s exceeded its runtime budget", m_selectedId);
      activate("fish", nullptr);
      break;
    case Playback::Result::Pending: break;
  }
  return nullptr;
}
