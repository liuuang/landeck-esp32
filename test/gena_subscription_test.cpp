#include "../lib/control/gena_subscription.h"

#include <cassert>
#include <cstdio>
#include <string>

int main() {
  using Gena::Request;
  Gena::Subscription transport;
  const uint8_t firstRandom[16] = {};
  const uint8_t secondRandom[16] = {1};
  const uint8_t otherServiceRandom[16] = {2};
  const uint8_t reconnectRandom[16] = {3};

  assert(!transport.ok());
  assert(transport.classify(true, "", false) == Request::Reject);
  assert(transport.classify(true, "", true) == Request::Subscribe);
  transport.start(firstRandom);
  const std::string first = transport.sid;
  assert(first == "uuid:00000000-0000-4000-8000-000000000000");
  assert(transport.needInitial && transport.seq == 0);

  transport.seq = 6;
  transport.needInitial = false;
  assert(transport.classify(true, first.c_str(), false) == Request::Renew);
  assert(transport.classify(true, first.c_str(), true) == Request::Renew);
  assert(transport.sid == first && !transport.needInitial && transport.seq == 6);

  assert(transport.classify(true, "", true) == Request::Subscribe);
  transport.start(secondRandom);
  const std::string replacement = transport.sid;
  assert(replacement != first && transport.needInitial && transport.seq == 0);
  assert(transport.classify(true, first.c_str(), false) == Request::Reject);
  assert(transport.classify(true, first.c_str(), true) == Request::Reject);
  assert(transport.classify(false, first.c_str(), false) == Request::Reject);
  assert(transport.classify(true, replacement.c_str(), false) == Request::Renew);

  Gena::Subscription rendering;
  rendering.start(otherServiceRandom);
  assert(rendering.classify(true, replacement.c_str(), false) == Request::Reject);
  assert(transport.classify(false, rendering.sid, false) == Request::Reject);

  transport = {};
  assert(transport.classify(true, replacement.c_str(), false) == Request::Reject);
  assert(transport.classify(false, replacement.c_str(), false) == Request::Reject);
  assert(transport.classify(true, "", true) == Request::Subscribe);
  transport.start(reconnectRandom);
  assert(transport.sid != replacement && transport.needInitial && transport.seq == 0);
  assert(transport.classify(true, replacement.c_str(), false) == Request::Reject);
  assert(transport.classify(true, transport.sid, false) == Request::Renew);
  assert(transport.classify(false, transport.sid, false) == Request::Unsubscribe);
  transport = {};
  assert(!transport.ok() && !transport.needInitial && transport.seq == 0);

  std::puts("PASS: GENA SID format, renewal, replacement, reconnect and unsubscribe");
}
