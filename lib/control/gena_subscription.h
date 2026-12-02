#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace Gena {

enum class Request { Subscribe, Renew, Unsubscribe, Reject };

struct Subscription {
  char sid[42] = {};
  uint32_t seq = 0;
  bool needInitial = false;

  bool ok() const { return sid[0] != '\0'; }

  Request classify(bool subscribing, const char* requestedSid, bool hasCallback) const {
    if (!requestedSid || !requestedSid[0]) {
      return subscribing && hasCallback ? Request::Subscribe : Request::Reject;
    }
    if (!ok() || std::strcmp(requestedSid, sid) != 0) return Request::Reject;
    return subscribing ? Request::Renew : Request::Unsubscribe;
  }

  void start(const uint8_t (&random)[16]) {
    std::snprintf(sid, sizeof(sid), "uuid:%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  random[0], random[1], random[2], random[3], random[4], random[5],
                  (random[6] & 0x0f) | 0x40, random[7], (random[8] & 0x3f) | 0x80, random[9],
                  random[10], random[11], random[12], random[13], random[14], random[15]);
    seq = 0;
    needInitial = true;
  }
};

}  // namespace Gena
