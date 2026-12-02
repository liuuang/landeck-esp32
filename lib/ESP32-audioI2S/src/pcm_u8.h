#pragma once

#include <stddef.h>
#include <stdint.h>

namespace PcmU8 {
inline size_t decode(const uint8_t* input, size_t bytes, size_t channels,
                     int16_t* output, size_t capacity) {
    const size_t frames = (bytes < capacity ? bytes : capacity) / channels;
    for (size_t i = 0; i < frames * channels; ++i) {
        output[i] = (int(input[i]) - 128) * 256;
    }
    return frames;
}
}
