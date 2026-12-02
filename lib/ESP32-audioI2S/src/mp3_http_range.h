#pragma once

#include <stdint.h>

namespace Mp3HttpRange {
struct ContentRange {
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t total = 0;
};

inline bool readDecimal(const char*& input, uint32_t& value) {
    if(*input < '0' || *input > '9') return false;
    value = 0;
    do {
        const uint32_t digit = *input++ - '0';
        if(value > (UINT32_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    } while(*input >= '0' && *input <= '9');
    return true;
}

inline bool parseContentRange(const char* input, ContentRange& range) {
    if(!input) return false;
    while(*input == ' ' || *input == '\t') ++input;
    for(const char* unit = "bytes"; *unit; ++unit) {
        if(*input != *unit && *input != *unit - ('a' - 'A')) return false;
        ++input;
    }
    if(*input != ' ' && *input != '\t') return false;
    while(*input == ' ' || *input == '\t') ++input;

    ContentRange parsed;
    if(!readDecimal(input, parsed.start) || *input++ != '-' ||
       !readDecimal(input, parsed.end) || *input++ != '/' ||
       !readDecimal(input, parsed.total)) return false;
    while(*input == ' ' || *input == '\t') ++input;
    if(*input || parsed.start > parsed.end || parsed.end >= parsed.total) return false;
    range = parsed;
    return true;
}

inline bool matchesResume(const ContentRange& range, int status, uint32_t requestedStart,
                          uint32_t expectedTotal, uint32_t contentLength) {
    return status == 206 && range.start == requestedStart && range.start <= range.end &&
           range.end < range.total && range.end + 1 == range.total &&
           (!expectedTotal || range.total == expectedTotal) &&
           (!contentLength || contentLength == range.total - range.start);
}
}
