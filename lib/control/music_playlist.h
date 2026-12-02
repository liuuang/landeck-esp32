#pragma once

#include <Arduino.h>
#include <atomic>
#include <vector>

namespace MusicPlaylist {

struct Track {
  String uri;
  String title;
};

using Tracks = std::vector<Track>;

constexpr size_t MaxBytes = 32 * 1024;
constexpr size_t MaxTracks = 128;
constexpr size_t MaxUriBytes = 1013;  // SourceURL command buffer, excluding the terminator.

enum class Result { Ok, Empty, Invalid, TooLarge, Hls, Unreachable };

Result parse(const String& text, const String& baseUri, Tracks& out);
Result fetch(const String& uri, Tracks& out, uint32_t playlistId, const std::atomic<bool>& cancelled);
bool isM3uUri(const String& uri);

}  // namespace MusicPlaylist
