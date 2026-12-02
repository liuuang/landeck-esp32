#pragma once

class Source {
public:
  enum class StreamKind { Live };
  int positionSec() const { return 0; }
  int durationSec() const { return 0; }
  StreamKind streamKind() const { return StreamKind::Live; }
};
