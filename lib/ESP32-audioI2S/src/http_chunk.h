#pragma once

#include <stdint.h>

class HttpChunk {
public:
    bool complete() const { return state == State::Complete; }
    bool failed() const { return state == State::Failed; }
    uint32_t availablePayload() const { return state == State::Payload ? size : 0; }

    void consumePayload(uint32_t bytes) {
        size -= bytes;
        if (!size) state = State::PayloadCR;
    }

    void consumeFramingByte(uint8_t byte) {
        constexpr uint32_t maxFramingLine = 1024;
        if (++lineBytes > maxFramingLine) {
            state = State::Failed;
            return;
        }
        switch (state) {
            case State::Size: {
                const int digit = hexDigit(byte);
                if (digit >= 0 && size <= (UINT32_MAX - digit) / 16) {
                    size = size * 16 + digit;
                    sizeSeen = true;
                } else if (sizeSeen && (byte == ';' || byte == ' ' || byte == '\t')) {
                    state = byte == ';' ? State::Extension : State::SizeSpace;
                } else {
                    state = sizeSeen && byte == '\r' ? State::SizeLF : State::Failed;
                }
                break;
            }
            case State::SizeSpace:
                if (byte == ';') state = State::Extension;
                else if (byte != ' ' && byte != '\t') state = State::Failed;
                break;
            case State::Extension:
                if (byte == '\r') state = State::SizeLF;
                else if (byte == '\n') state = State::Failed;
                break;
            case State::SizeLF:
                state = byte != '\n' ? State::Failed : size ? State::Payload : State::Trailer;
                lineBytes = 0;
                break;
            case State::PayloadCR:
                state = byte == '\r' ? State::PayloadLF : State::Failed;
                break;
            case State::PayloadLF:
                state = byte == '\n' ? State::Size : State::Failed;
                sizeSeen = false;
                lineBytes = 0;
                break;
            case State::Trailer:
                if (byte == '\r') state = State::TrailerLF;
                else if (byte == '\n') state = State::Failed;
                break;
            case State::TrailerLF:
                state = byte != '\n' ? State::Failed : lineBytes == 2 ? State::Complete : State::Trailer;
                lineBytes = 0;
                break;
            case State::Payload:
            case State::Complete:
            case State::Failed:
                break;
        }
    }

private:
    enum class State : uint8_t {
        Size, SizeSpace, Extension, SizeLF, Payload, PayloadCR, PayloadLF, Trailer, TrailerLF, Complete, Failed
    };

    static int hexDigit(uint8_t byte) {
        if (byte >= '0' && byte <= '9') return byte - '0';
        if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
        if (byte >= 'A' && byte <= 'F') return byte - 'A' + 10;
        return -1;
    }

    State state = State::Size;
    uint32_t size = 0;
    uint16_t lineBytes = 0;
    bool sizeSeen = false;
};
