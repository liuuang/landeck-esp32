#include "pcm_u8.h"
#include "http_chunk.h"
#include "wav_pcm.h"
#include "../lib/settings/tuning.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

// Compile the real decoder methods with only the network, audio driver and
// unrelated codecs replaced. wav_http_regression_test.py extracts the methods.
#define AUDIO_NO_SD_FS
#define AUDIO_INFO(...) { (void)0; }
#define log_e(...) ((void)0)
#define log_i(...) ((void)0)
constexpr int LEFTCHANNEL = 0, RIGHTCHANNEL = 1;
template<class A, class B>
auto min(A a, B b) -> std::common_type_t<A, B> {
  using T = std::common_type_t<A, B>;
  return std::min(static_cast<T>(a), static_cast<T>(b));
}

static uint32_t now = 0;
static uint32_t millis() { return now; }
using i2s_port_t = int;
static void i2s_zero_dma_buffer(int) {}
static unsigned mp3Decodes = 0, flacDecodes = 0;
static int MP3Decode(uint8_t*, int* bytesLeft, int16_t*, int) {
  ++mp3Decodes;
  --*bytesLeft;
  return 0;
}
static int AACDecode(...) { assert(false); return -1; }
static int FLACDecode(uint8_t*, int* bytesLeft, int16_t*) {
  ++flacDecodes;
  --*bytesLeft;
  return 0;
}
#define STUB_CODEC(prefix) \
  static int prefix##GetChannels() { return 2; } \
  static int prefix##GetSampRate() { return 44100; } \
  static int prefix##GetBitsPerSample() { return 16; } \
  static int prefix##GetBitrate() { return 0; } \
  static int prefix##GetOutputSamps() { return 0; }
STUB_CODEC(MP3)
STUB_CODEC(AAC)
STUB_CODEC(FLAC)
#undef STUB_CODEC
static int FLACGetBitRate() { return FLACGetBitrate(); }
static int FLACGetAudioFileDuration() { return 0; }

struct Response {
  const std::vector<uint8_t>& body;
  size_t received = 0;
  size_t delivered = 0;
  bool closed = false;
  int available() const { return received - delivered; }
  bool connected() const { return closed; }  // Plain HTTP cannot rely on the Arduino probe.
  int fd() const { return 0; }
  int read() { return available() ? body[delivered++] : -1; }
  int read(uint8_t* output, size_t bytes) {
    assert(bytes <= received - delivered);
    std::memcpy(output, body.data() + delivered, bytes);
    delivered += bytes;
    return bytes;
  }
};

constexpr int MSG_DONTWAIT = 1, MSG_PEEK = 2;
static const Response* activeResponse = nullptr;
static int lwip_recv(int fd, void*, size_t count, int flags) {
  assert(fd == 0 && count == 1 && flags == (MSG_DONTWAIT | MSG_PEEK));
  assert(activeResponse->available() == 0);
  if (activeResponse->closed) return 0;
  errno = EWOULDBLOCK;
  return -1;
}

static bool psramInit() { return false; }
static void* ps_calloc(size_t count, size_t size) { return std::calloc(count, size); }
#include "audio_buffer.inc"

constexpr uint16_t wavBlockBytes = 1024;
constexpr size_t inputBufferBytes = 4097;
static void initTestBuffer(AudioBuffer& buffer) {
  // A short, non-power-of-two ring exercises frequent wraps in every WAV fixture.
  buffer.setBufsize(1600 + inputBufferBytes, 0);
  const size_t initialized = buffer.init();
  assert(initialized == inputBufferBytes);
  buffer.changeMaxBlockSize(wavBlockBytes);
}

static bool host = false;
static bool ended = false;
static size_t callbackChannels = 0;
static std::vector<int16_t> receivedPcm;
static void codex_audio_callback(int16_t* audio, uint16_t frames) {
  receivedPcm.insert(receivedPcm.end(), audio, audio + frames * callbackChannels);
}
static void processExtern(int16_t* audio, uint16_t frames, bool* continueI2S) {
  *continueI2S = host;
  if (!host) codex_audio_callback(audio, frames);
}
static constexpr auto audio_process_extern = processExtern;
static void (*audio_info)(const char*) = nullptr;
static void (*audio_eof_speech)(const char*) = nullptr;
static void (*audio_eof_stream)(const char*) = [](const char*) { ended = true; };

class Audio {
public:
  explicit Audio(Response& response, uint32_t contentLength, bool chunked = false,
                 bool live = false, uint32_t metadataInterval = 0)
      : _client(&response), m_streamKind(live ? StreamKind::Live : StreamKind::Unknown),
        m_codec(metadataInterval ? CODEC_RAW : CODEC_WAV),
        m_streamType(contentLength ? ST_WEBFILE : ST_WEBSTREAM),
        m_contentlength(contentLength), m_metaint(metadataInterval),
        m_f_chunked(chunked), m_f_metadata(metadataInterval != 0) {
    activeResponse = &response;
    initTestBuffer(InBuff);
  }

  void tick() {
    if (InBuff.isComplete() && InBuff.isEmpty()) {
      stopSong();
      return;
    }
    if (m_streamType == ST_WEBFILE) processWebFile();
    else processWebStream();
  }
  uint32_t getAudioFileDuration();
  static void testBitrateDuration();
  static void testWebFileCadenceReset();
  bool running() const { return m_f_running; }
  size_t dacFrames = 0;
  std::string metadata;

private:
  enum { CODEC_WAV, CODEC_RAW, CODEC_MP3, CODEC_AAC, CODEC_M4A, CODEC_FLAC, CODEC_OGG_FLAC };
  enum { AUDIO_DATA, ST_WEBFILE, ST_WEBSTREAM, FORMAT_M3U8 };
  enum class StreamKind { Unknown, Finite, Live };
  int getDatamode() const { return AUDIO_DATA; }
  void observeHttpBody(size_t) {}  // This fixture replaces the firmware's diagnostic sink.
  void processWebFile();
  void processWebStream();
  void readWebWavBody();
  bool webPeerClosed();
  void processWebWav();
  int read_WAV_Header(uint8_t*, size_t);
  int sendBytes(uint8_t*, size_t);
  bool playChunk();
  size_t readAudioHeader(uint32_t bytes) {
    const int consumed = read_WAV_Header(InBuff.getReadPtr(), bytes);
    return consumed > 0 ? consumed : 0;
  }
  void stopSong() { m_f_running = false; }
  void setBitsPerSample(int bits) { bitsPerSample = bits; }
  void setChannels(int count) { channels = count; }
  void setSampleRate(uint32_t) {}
  void setBitrate(uint32_t rate) { m_bitRate = rate; }
  int getChannels() const { return channels; }
  int getBitsPerSample() const { return bitsPerSample; }
  uint16_t readMetadata(uint16_t, bool = false);
  void latinToUTF8(char*, uint16_t) {}
  int indexOf(const char* text, const char* value, size_t offset) {
    const char* found = std::strstr(text + offset, value);
    return found ? static_cast<int>(found - text) : -1;
  }
  void showstreamtitle(const char* title) { metadata = title; }
  uint32_t chunkedDataTransfer(uint8_t*) { return 0; }
  bool stripCRLF() { return true; }
  bool readID3V1Tag() const { assert(false); return false; }
  void lostStreamDetection(uint32_t) {}
  void slowStreamDetection(size_t, uint32_t) {}
  void playAudioData();
  void playI2Sremains() {}
  int findNextSync(uint8_t*, size_t) { assert(m_codec == CODEC_RAW); return 0; }
  void printDecodeError(int) { assert(false); }
  void showCodecParams() {}
  void compute_audioCurrentTime(int) { m_avr_bitrate = m_bitRate; }
  bool playSample(int16_t sample[2]) {
    const size_t index = dacFrames++ * callbackChannels;
    assert(index < receivedPcm.size());
    assert(sample[0] == receivedPcm[index]);
    assert(sample[1] == receivedPcm[index + callbackChannels - 1]);
    return true;
  }

  Response* _client;
  AudioBuffer InBuff;
  WavPcm::Header m_wavHeader;
  HttpChunk m_httpChunk;
  enum class WavInput { Reading, Complete, Failed };
  WavInput m_wavInput = WavInput::Reading;
  StreamKind m_streamKind = StreamKind::Unknown;
  uint32_t m_codec;
  const uint32_t m_t0 = 0;
  const int m_streamType, m_playlistFormat = 0, m_i2s_num = 0;
  const size_t m_frameSizeWav = wavBlockBytes;
  uint32_t m_contentlength, m_controlCounter = 0, m_audioDataStart = 0, m_wavBytesPlayed = 0;
  uint32_t m_wavHttpBytes = 0, m_wavLastReadMs = 0;
  uint32_t m_bitRate = 0, m_avr_bitrate = 0, m_audioFileDuration = 0, m_PlayingStartTime = 0;
  uint32_t m_bytesNotDecoded = 0;
  uint32_t m_metacount = 0, m_metaint = 0, m_chunkcount = 0, m_resumeByte = 0;
  size_t m_audioDataSize = 0;
  struct { uint32_t bitrate = 0, audioBytes = 0; } m_mp3Resume;
  bool m_f_firstCall = true, m_f_running = true, m_f_playing = false, m_webFileBodyComplete = false;
  bool m_f_forceMono = false, m_f_Log = false, m_f_chunked = false, m_f_metadata = false;
  bool m_streamAutoReconnect = false, m_f_tts = false, m_resumeAccepted = false, m_f_ssl = false;
  int bitsPerSample = 16, channels = 2, m_curSample = 0;
  uint16_t m_validSamples = 0;
  int16_t m_outBuff[4096] = {};
  char m_chbuf[48] = {};
  const uint16_t m_chbufSize = sizeof(m_chbuf);
  const char* m_lastHost = "wav fixture";
};

#include "wav_methods.inc"

void Audio::testBitrateDuration() {
  const std::vector<uint8_t> body;
  Response response{body, 0};
  Audio decoder(response, 300000);
  decoder.m_audioDataSize = 300000;
  decoder.m_avr_bitrate = 160000;
  for (uint32_t codec : {CODEC_M4A, CODEC_AAC, CODEC_RAW}) {
    decoder.m_codec = codec;
    assert(decoder.getAudioFileDuration() == 15);
  }
}

void Audio::testWebFileCadenceReset() {
  const std::vector<uint8_t> body(2 * wavBlockBytes);
  // Advertise more body data so neither file takes the EOF decode path.
  const uint32_t length = static_cast<uint32_t>(body.size() + 1);
  for (unsigned previousTicks : {3u, 4u, 5u}) {
    Response mp3{body, body.size()};
    Response flac{body, body.size()};
    Audio decoder(mp3, length);
    const auto enterFileBody = [&](uint32_t codec, Response& response) {
      decoder._client = &response;
      activeResponse = &response;
      decoder.InBuff.resetBuffer();
      decoder.m_codec = codec;
      decoder.m_f_firstCall = true;
      decoder.m_f_playing = true;
      decoder.m_controlCounter = 100;
    };

    mp3Decodes = flacDecodes = 0;
    enterFileBody(CODEC_MP3, mp3);
    for (unsigned tick = 1; tick <= 6 + previousTicks; ++tick) {
      decoder.tick();
      assert(mp3Decodes == (tick >= 6 ? 1u : 0u));
    }

    enterFileBody(CODEC_FLAC, flac);
    unsigned ticksToDecode = 0;
    while (!flacDecodes && ticksToDecode < 256) {
      decoder.tick();
      ++ticksToDecode;
    }
    if (ticksToDecode != 2) {
      std::fprintf(stderr, "FLAC first decode after %u ticks following %u pending MP3 ticks\n",
                   ticksToDecode, previousTicks);
    }
    assert(ticksToDecode == 2 && flacDecodes == 1);
    decoder.tick();
    assert(flacDecodes == 1);
    decoder.tick();
    assert(flacDecodes == 2);
  }
}

static void write(std::vector<uint8_t>& out, uint32_t n, size_t width) {
  for (size_t i = 0; i < width; ++i) out.push_back(n >> (i * 8));
}

static void tag(std::vector<uint8_t>& out, const char (&name)[5]) {
  out.insert(out.end(), name, name + 4);
}

constexpr uint32_t rate = 44100;

struct Wave {
  std::vector<uint8_t> body;
  std::vector<int16_t> samples;
  size_t headerBytes;
};

static Wave makeWav(size_t channels, size_t bits, size_t frames) {
  const uint32_t byteRate = rate * channels * bits / 8;
  const uint32_t dataBytes = frames * channels * bits / 8;
  Wave wave;
  auto& body = wave.body;
  tag(body, "RIFF");
  write(body, 36 + 12 + dataBytes + (dataBytes & 1) + 10, 4);
  tag(body, "WAVE");
  // Padded unknown chunk before the format and a trailing chunk after the PCM.
  tag(body, "JUNK");
  write(body, 3, 4);
  body.insert(body.end(), {1, 2, 3, 0});
  tag(body, "fmt ");
  write(body, 16, 4);
  write(body, 1, 2);
  write(body, channels, 2);
  write(body, rate, 4);
  write(body, byteRate, 4);
  write(body, channels * bits / 8, 2);
  write(body, bits, 2);
  tag(body, "data");
  write(body, dataBytes, 4);
  wave.headerBytes = body.size();

  for (size_t i = 0; i < frames * channels; ++i) {
    const int16_t value = i % 3 == 0 ? 0 : i % 3 == 1 ? -32768 : 32512;
    wave.samples.push_back(value);
    if (bits == 8) write(body, int(value) / 256 + 128, 1);
    else write(body, static_cast<uint16_t>(value), 2);
  }
  if (dataBytes & 1) body.push_back(0);
  tag(body, "LIST");
  write(body, 2, 4);
  body.insert(body.end(), {1, 2});
  return wave;
}

static void startCapture(size_t channels, bool paceOnI2s) {
  callbackChannels = channels;
  receivedPcm.clear();
  ended = false;
  host = paceOnI2s;
}

static void testWav(size_t channels, size_t bits, size_t frames, bool knownLength, bool paceOnI2s) {
  const Wave wave = makeWav(channels, bits, frames);
  Response response{wave.body};
  Audio decoder(response, knownLength ? wave.body.size() : 0);
  startCapture(channels, paceOnI2s);
  const uint32_t byteRate = rate * channels * bits / 8;
  // Feed an initial TCP burst, then real-time data. Fail if one 1 ms decoder
  // service period per tick cannot consume the PCM within its duration + 20 ms.
  const uint32_t budgetMs = frames * 1000 / rate + 20;
  for (now = 1; now <= budgetMs && decoder.running(); ++now) {
    const size_t arriving = now < 8 ? 7 * now : 2048 + uint64_t(byteRate) * now / 1000;
    response.received = min(wave.body.size(), arriving);
    response.closed = response.received == wave.body.size();
    decoder.tick();
  }

  assert(ended);
  assert(decoder.getAudioFileDuration() == frames / rate);
  assert(receivedPcm == wave.samples);
  assert(decoder.dacFrames == (host ? frames : 0));
}

static void appendText(std::vector<uint8_t>& wire, const char* text) {
  wire.insert(wire.end(), text, text + std::strlen(text));
}

static void appendChunk(std::vector<uint8_t>& wire, const uint8_t* payload,
                        size_t bytes, size_t declared) {
  char sizeLine[64];
  std::snprintf(sizeLine, sizeof(sizeLine), "%zX \t; note=\"9f;split\"\r\n", declared);
  appendText(wire, sizeLine);
  wire.insert(wire.end(), payload, payload + bytes);
  if (bytes == declared) appendText(wire, "\r\n");
}

static void testLiveMetadata(bool chunked, bool complete) {
  constexpr size_t metadataInterval = 1300;
  std::vector<int16_t> samples;
  std::vector<uint8_t> wire;
  auto addPayload = [&](const std::vector<uint8_t>& data) {
    if (chunked) appendChunk(wire, data.data(), data.size(), data.size());
    else wire.insert(wire.end(), data.begin(), data.end());
  };
  auto pcmInterval = [&] {
    std::vector<uint8_t> data;
    for (size_t i = 0; i < metadataInterval / 2; ++i) {
      const int16_t sample = static_cast<int>(samples.size() % 100) - 50;
      samples.push_back(sample);
      write(data, static_cast<uint16_t>(sample), 2);
    }
    return data;
  };

  auto first = pcmInterval();
  first.push_back(2);  // The ICY length byte is the last byte of a chunk.
  addPayload(first);
  const size_t firstArrival = wire.size();
  const char title[] = "StreamTitle='LanDeck Radio';";
  std::vector<uint8_t> metadata(title, title + sizeof(title));
  metadata.resize(32);
  addPayload(std::vector<uint8_t>(metadata.begin(), metadata.begin() + 7));
  addPayload(std::vector<uint8_t>(metadata.begin() + 7, metadata.end()));

  auto second = pcmInterval();
  second.push_back(5);  // Longer than the fixture's 48-byte metadata scratch buffer.
  second.insert(second.end(), 80, 0x58);
  addPayload(second);
  addPayload(pcmInterval());
  if (chunked && complete) appendText(wire, "0;end\r\nX-Trailer: test\r\n\r\n");

  Response response{wire, firstArrival};
  Audio decoder(response, 0, chunked, true, metadataInterval);
  startCapture(2, false);
  for (now = 0; now < 20; ++now) decoder.tick();
  assert(decoder.running() && response.delivered == firstArrival);
  assert(receivedPcm.size() == wavBlockBytes / 2);

  while (response.received != wire.size()) {
    ++response.received;
    for (int tick = 0; tick < 2; ++tick) {
      ++now;
      decoder.tick();
    }
    assert(decoder.running());
  }
  response.closed = !chunked || !complete;
  for (int tick = 0; tick < 20 && decoder.running(); ++tick) decoder.tick();
  assert(!decoder.running() && !ended && response.delivered == wire.size());
  assert(receivedPcm == samples);
  assert(decoder.metadata == title);
}

static void testChunkedGaps() {
  const Wave wave = makeWav(2, 8, 300);
  std::vector<uint8_t> wire;
  appendChunk(wire, wave.body.data(), 11, 11);
  appendChunk(wire, wave.body.data() + 11, wave.body.size() - 11, wave.body.size() - 11);
  appendText(wire, "0; done\r\nX-Checksum: 9f\r\n\r\n");

  Response response{wire};
  Audio decoder(response, 0, true);
  startCapture(2, true);
  for (now = 0; response.received < wire.size() - 1; ++now) {
    // One-byte arrivals and empty ticks split every size, CRLF and trailer.
    if (now % 3 == 0) ++response.received;
    decoder.tick();
    assert(decoder.running() && !ended);
  }
  assert(receivedPcm == wave.samples);  // full audio already available before HTTP ends
  ++response.received;
  decoder.tick();
  assert(ended && !decoder.running());
  assert(decoder.dacFrames == wave.samples.size() / 2);
}

static void expectFailedTail(const std::vector<uint8_t>& wire, uint32_t contentLength, bool chunked,
                             bool close, const Wave& wave, size_t receivedFrames) {
  Response response{wire, wire.size(), 0, close};
  Audio decoder(response, contentLength, chunked);
  startCapture(2, true);
  const uint32_t tickLimit = close ? 800 : 6800;
  uint32_t lastRead = 0;
  for (now = 0; now < tickLimit && decoder.running(); ++now) {
    const size_t delivered = response.delivered;
    decoder.tick();
    if (response.delivered != delivered) lastRead = now;
  }
  assert(!decoder.running() && !ended);
  if (!close && !chunked && contentLength > wire.size()) {
    assert(now - lastRead >= 6000 && now - lastRead <= 6020);
  }
  assert(decoder.getAudioFileDuration() == 4);
  assert(receivedPcm.size() == receivedFrames * 2 && decoder.dacFrames == receivedFrames);
  assert(std::equal(receivedPcm.begin(), receivedPcm.end(), wave.samples.begin()));
}

static void testTruncatedTransports() {
  const Wave wave = makeWav(2, 16, 4 * rate);
  constexpr size_t receivedFrames = 9 * rate / 4;
  // The final three bytes comprise an incomplete stereo16 frame.
  const size_t bodyCut = wave.headerBytes + receivedFrames * 4 + 3;
  const std::vector<uint8_t> partial(wave.body.begin(), wave.body.begin() + bodyCut);
  expectFailedTail(partial, wave.body.size(), false, true, wave, receivedFrames);
  expectFailedTail(partial, partial.size(), false, true, wave, receivedFrames);
  expectFailedTail(partial, 0, false, true, wave, receivedFrames);
  expectFailedTail(partial, wave.body.size(), false, false, wave, receivedFrames);

  std::vector<uint8_t> wire;
  appendChunk(wire, partial.data(), partial.size(), wave.body.size());
  expectFailedTail(wire, 0, true, true, wave, receivedFrames);
  wire.clear();
  appendChunk(wire, partial.data(), partial.size(), partial.size());
  appendText(wire, "0\r\n\r\n");
  expectFailedTail(wire, 0, true, false, wave, receivedFrames);

  wire.clear();
  appendChunk(wire, wave.body.data(), wave.body.size(), wave.body.size());
  appendText(wire, "0\r\n\r");  // all PCM delivered, but the final CRLF was cut
  expectFailedTail(wire, 0, true, true, wave, 4 * rate);
}

static void testOpenEndedWav(bool markedLive, bool chunked) {
  Wave wave = makeWav(2, 16, 300);
  std::fill_n(wave.body.begin() + 4, 4, 0xff);  // RIFF length is unknown.
  std::fill_n(wave.body.begin() + wave.headerBytes - 4, 4, 0xff);  // PCM length is unknown.
  wave.body.resize(wave.headerBytes + wave.samples.size() * sizeof(int16_t));

  std::vector<uint8_t> wire;
  if (chunked) {
    appendChunk(wire, wave.body.data(), wave.body.size(), wave.body.size());
    appendText(wire, "0\r\n\r\n");
  } else {
    wire = wave.body;
  }
  Response response{wire, wire.size(), 0, !chunked};
  Audio decoder(response, 0, chunked, markedLive);
  startCapture(2, true);

  for (now = 0; now < 20 && decoder.running(); ++now) decoder.tick();
  assert(!decoder.running());
  // Only explicit HTTP termination or a WAV without live metadata can end naturally.
  assert(ended == (chunked || !markedLive));
  assert(decoder.getAudioFileDuration() == 0);
  assert(receivedPcm == wave.samples && decoder.dacFrames == 300);
}

static void testAudioBufferWrap() {
  AudioBuffer buffer;
  initTestBuffer(buffer);
  assert(buffer.freeSpace() == inputBufferBytes - 1);
  assert(buffer.writeSpace() == inputBufferBytes - 1);

  buffer.bytesWritten(inputBufferBytes - 2);
  buffer.bytesWasRead(inputBufferBytes - 2);
  assert(buffer.bufferFilled() == 0);
  assert(buffer.writeSpace() == 2);
  assert(buffer.freeSpace() == inputBufferBytes - 1);

  const uint8_t expected[] = {1, 2, 3, 4};
  std::memcpy(buffer.getWritePtr(), expected, 2);
  buffer.bytesWritten(2);
  assert(buffer.getWritePos() == 0);
  assert(buffer.writeSpace() == inputBufferBytes - 3);
  std::memcpy(buffer.getWritePtr(), expected + 2, 2);
  buffer.bytesWritten(2);
  assert(buffer.bufferFilled() == 4);
  assert(std::memcmp(buffer.getReadPtr(), expected, sizeof(expected)) == 0);

  buffer.bytesWasRead(2);  // Exact end-to-start read advancement.
  assert(buffer.getReadPos() == 0);
  buffer.bytesWasRead(2);
  assert(buffer.bufferFilled() == 0);
  assert(buffer.freeSpace() == inputBufferBytes - 1);
  assert(buffer.writeSpace() == inputBufferBytes - 2);
}

static void measureWavPrefix(const char* path, uint32_t contentLength, int samples) {
  std::ifstream input(path, std::ios::binary);
  assert(input && samples > 0);
  const std::vector<uint8_t> body((std::istreambuf_iterator<char>(input)), {});
  const size_t waterSamples = (rate * PlaybackBuffer::DefaultStartMs / 1000) * 2;
  using Clock = std::chrono::steady_clock;
  auto micros = [](Clock::duration elapsed) {
    return std::chrono::duration<double, std::micro>(elapsed).count();
  };

  for (int sample = 0; sample < samples; ++sample) {
    Response response{body};
    Audio decoder(response, contentLength, false, contentLength == 0);
    startCapture(2, false);
    auto firstPcm = Clock::time_point{};
    const auto started = Clock::now();
    for (now = 0; now < 200 && receivedPcm.size() < waterSamples; ++now) {
      response.received = min(body.size(), response.received + 4096);
      decoder.tick();
      if (firstPcm == Clock::time_point{} && !receivedPcm.empty()) firstPcm = Clock::now();
    }
    const auto water = Clock::now();
    assert(receivedPcm.size() >= waterSamples && firstPcm != Clock::time_point{});
    std::printf("%.3f %.3f\n", micros(firstPcm - started), micros(water - started));
  }
}

int main(int argc, char* argv[]) {
  if (argc == 5 && std::strcmp(argv[1], "--measure-prefix") == 0) {
    measureWavPrefix(argv[2], std::strtoul(argv[3], nullptr, 10), std::atoi(argv[4]));
    return 0;
  }
  assert(argc == 1);
  Audio::testBitrateDuration();
  Audio::testWebFileCadenceReset();
  testAudioBufferWrap();
  for (bool contentLength : {false, true}) {
    for (bool paceOnI2s : {false, true}) {
      testWav(1, 8, 44101, contentLength, paceOnI2s);
      testWav(2, 8, 88200, contentLength, paceOnI2s);
      testWav(2, 16, 176400, contentLength, paceOnI2s);
      testWav(1, 8, 1, contentLength, paceOnI2s);
    }
  }
  testChunkedGaps();
  testLiveMetadata(true, true);
  testLiveMetadata(true, false);
  testLiveMetadata(false, true);
  testTruncatedTransports();
  testOpenEndedWav(true, false);
  testOpenEndedWav(false, false);
  testOpenEndedWav(true, true);
  assert(WavPcm::durationSeconds(UINT32_MAX, 1411200) == 0);
  std::puts("PASS: HTTP WAV, live HTTP framing and ICY metadata, buffer wrap, truncated tails and compressed file cadence");
}
