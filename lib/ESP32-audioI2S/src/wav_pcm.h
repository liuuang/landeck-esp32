#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace WavPcm {
inline uint16_t read16(const uint8_t* data) {
    return uint16_t(data[0]) | uint16_t(data[1]) << 8;
}

inline uint32_t read32(const uint8_t* data) {
    return uint32_t(read16(data)) | uint32_t(read16(data + 2)) << 16;
}

inline constexpr uint32_t durationSeconds(uint32_t dataBytes, uint32_t bitRate) {
    return bitRate && dataBytes != UINT32_MAX ? uint64_t(dataBytes) * 8 / bitRate : 0;
}

struct Header {
    enum class State : uint8_t { Riff, Chunk, Format, Skip, Ready, Invalid };

    State state = State::Riff;
    uint32_t sampleRate = 0;
    uint32_t dataBytes = 0;
    uint32_t headerBytes = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;

    size_t read(const uint8_t* input, size_t size) {
        size_t consumed = 0;
        while (consumed < size && state != State::Ready && state != State::Invalid) {
            const uint8_t* data = input + consumed;
            const size_t left = size - consumed;
            switch (state) {
                case State::Riff:
                    if (left < 12) break;
                    if (memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4)) {
                        state = State::Invalid;
                        break;
                    }
                    consumed += 12;
                    state = State::Chunk;
                    continue;
                case State::Chunk: {
                    if (left < 8) break;
                    consumed += 8;
                    const uint32_t length = read32(data + 4);
                    if (!memcmp(data, "data", 4)) {
                        dataBytes = length;
                        state = sampleRate ? State::Ready : State::Invalid;
                    } else if (length == UINT32_MAX) {
                        state = State::Invalid;  // The padding byte cannot fit in a RIFF chunk.
                    } else if (!memcmp(data, "fmt ", 4)) {
                        if (length < 16) { state = State::Invalid; break; }
                        skipBytes = length - 16 + (length & 1);
                        state = State::Format;
                    } else {
                        skipBytes = length + (length & 1);
                        state = skipBytes ? State::Skip : State::Chunk;
                    }
                    continue;
                }
                case State::Format:
                    if (left < 16) break;
                    channels = read16(data + 2);
                    sampleRate = read32(data + 4);
                    bits = read16(data + 14);
                    if (read16(data) != 1 || (channels != 1 && channels != 2) ||
                        (bits != 8 && bits != 16) || !sampleRate || sampleRate > INT32_MAX / 32) {
                        state = State::Invalid;
                        break;
                    }
                    consumed += 16;
                    state = skipBytes ? State::Skip : State::Chunk;
                    continue;
                case State::Skip: {
                    const size_t skip = left < skipBytes ? left : skipBytes;
                    consumed += skip;
                    skipBytes -= skip;
                    if (!skipBytes) state = State::Chunk;
                    continue;
                }
                case State::Ready:
                case State::Invalid:
                    break;
            }
            break;
        }
        if (consumed > UINT32_MAX - headerBytes) state = State::Invalid;
        else headerBytes += consumed;
        return consumed;
    }

private:
    uint32_t skipBytes = 0;
};
}
