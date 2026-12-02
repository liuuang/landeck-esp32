#include "../lib/ESP32-audioI2S/src/mp3_http_range.h"
#include "../lib/ESP32-audioI2S/src/pcm_u8.h"
#include "../lib/i2s_dac/pcm_write_progress.h"
#include "../lib/settings/settings.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>

static void testHttpRange() {
  Mp3HttpRange::ContentRange range;
  assert(Mp3HttpRange::parseContentRange(" \tBYTES 100-999/1000 \t", range));
  assert(range.start == 100 && range.end == 999 && range.total == 1000);
  assert(Mp3HttpRange::matchesResume(range, 206, 100, 1000, 900));
  assert(Mp3HttpRange::matchesResume(range, 206, 100, 0, 0));
  assert(!Mp3HttpRange::matchesResume(range, 200, 100, 1000, 900));
  assert(!Mp3HttpRange::matchesResume(range, 416, 100, 1000, 900));
  assert(!Mp3HttpRange::matchesResume(range, 206, 101, 1000, 900));
  assert(!Mp3HttpRange::matchesResume(range, 206, 100, 1001, 900));
  assert(!Mp3HttpRange::matchesResume(range, 206, 100, 1000, 899));
  assert(Mp3HttpRange::parseContentRange("bytes 100-500/1000", range));
  assert(!Mp3HttpRange::matchesResume(range, 206, 100, 1000, 401));

  for (const char* invalid : {"", "byte", "items 0-9/10", "bytes */1000",
                              "bytes 100-999/*", "bytes 5-4/10", "bytes 1-10/10",
                              "bytes 0-1/2 extra", "bytes 0-4294967295/4294967296"}) {
    assert(!Mp3HttpRange::parseContentRange(invalid, range));
  }
  assert(Mp3HttpRange::parseContentRange("bytes 4294967294-4294967294/4294967295", range));
  assert(Mp3HttpRange::matchesResume(range, 206, 4294967294u, 4294967295u, 1));
}

static void testI2sWriteProgress() {
  PcmWriteProgress write;
  assert(write.offset() == 0 && write.remaining() == 0);
  write.start(512);
  write.advance(128);
  assert(write.offset() == 128 && write.remaining() == 384);
  write.advance(0);
  assert(write.offset() == 128 && write.remaining() == 384);
  write.advance(256);
  assert(write.offset() == 384 && write.remaining() == 128);
  write.advance(128);
  assert(write.offset() == 512 && write.remaining() == 0);

  write.start(128);
  write.advance(64);
  write.clear();
  assert(write.offset() == 0 && write.remaining() == 0);
  write.start(64);
  assert(write.offset() == 0 && write.remaining() == 64);
  write.advance(128);
  assert(write.offset() == 64 && write.remaining() == 0);
}

static void testUnsignedWavPcm() {
  const uint8_t mono[] = {128, 0, 255};
  int16_t pcm[4] = {1, 1, 1, 1};
  assert(PcmU8::decode(mono, sizeof(mono), 1, pcm, 4) == 3);
  assert(pcm[0] == 0 && pcm[1] == -32768 && pcm[2] == 32512 && pcm[3] == 1);

  const uint8_t stereo[] = {0, 255, 129, 127, 128};
  assert(PcmU8::decode(stereo, sizeof(stereo), 2, pcm, 3) == 1);
  assert(pcm[0] == -32768 && pcm[1] == 32512 && pcm[2] == 32512);
  assert(PcmU8::decode(stereo, sizeof(stereo), 2, pcm, 4) == 2);
  assert(pcm[0] == -32768 && pcm[1] == 32512 && pcm[2] == 256 && pcm[3] == -256);
}

static_assert(Settings::validBufferWatermarks(1100, 1000), "minimum headroom is accepted");
static_assert(Settings::validBufferWatermarks(PlaybackBuffer::DefaultTargetMs, PlaybackBuffer::DefaultStartMs),
              "default watermarks are accepted");
static_assert(!Settings::validBufferWatermarks(1099, 1000), "headroom below minimum is rejected");
static_assert(!Settings::validBufferWatermarks(300, 1000), "start cannot exceed target");
static_assert(!Settings::validBufferWatermarks(65535, 65535), "invalid watermarks cannot wrap");

int main() {
  testHttpRange();
  testI2sWriteProgress();
  testUnsignedWavPcm();
  std::puts("PASS: MP3 HTTP Range, I2S short writes, unsigned WAV PCM and buffer watermarks");
}
