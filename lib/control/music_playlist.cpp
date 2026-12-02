#include "music_playlist.h"
#include "logx.h"

#include <algorithm>
#include <cstring>
#include <esp_transport.h>
#include <esp_transport_ssl.h>
#include <esp_transport_tcp.h>
#include <http_parser.h>
#include <memory>
#include <strings.h>
#include <utility>

// Use the SDK trust store, whose header shares a name with Arduino's wrapper.
extern "C" esp_err_t esp_crt_bundle_attach(void* config);

namespace MusicPlaylist {
namespace {

struct UrlParts {
  size_t scheme = 0;
  size_t hostEnd = 0;
  size_t authorityEnd = 0;
  uint16_t port = 0;
};

bool readUrl(const char* url, UrlParts& parts) {
  if (!url) return false;
  parts.scheme = strncasecmp(url, "https://", 8) == 0 ? 8
               : strncasecmp(url, "http://", 7) == 0 ? 7 : 0;
  if (!parts.scheme) return false;

  const char* host = url + parts.scheme;
  const size_t authorityLength = strcspn(host, "/?#");
  const size_t hostLength = strcspn(host, ":/?#");
  if (!hostLength || hostLength > 253) return false;
  for (size_t i = 0; i < hostLength; ++i) {
    const char c = host[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') continue;
    return false;
  }

  uint32_t port = parts.scheme == 8 ? 443 : 80;
  if (hostLength < authorityLength) {
    port = 0;
    for (size_t i = hostLength + 1; i < authorityLength; ++i) {
      const char c = host[i];
      if (c < '0' || c > '9') return false;
      port = port * 10 + (c - '0');
      if (port > UINT16_MAX) return false;
    }
    if (!port) return false;
  }
  parts.hostEnd = parts.scheme + hostLength;
  parts.authorityEnd = parts.scheme + authorityLength;
  parts.port = port;
  return true;
}

Result normalizeUri(const String& input, String& output) {
  UrlParts parts;
  if (!readUrl(input.c_str(), parts) || strlen(input.c_str()) != input.length()) return Result::Invalid;
  const size_t end = strcspn(input.c_str(), "#");
  size_t bytes = end;
  for (size_t i = parts.authorityEnd; i < end; ++i) {
    const auto c = static_cast<unsigned char>(input[i]);
    if (c < ' ' || c == 0x7f || c == '\\') return Result::Invalid;
    if (c == ' ') bytes += 2;
  }
  if (bytes > MaxUriBytes) return Result::TooLarge;
  if (!output.reserve(bytes) || !output.concat(parts.scheme == 8 ? "https://" : "http://")) {
    return Result::TooLarge;
  }
  for (size_t i = parts.scheme; i < end; ++i) {
    if (!(input[i] == ' ' ? output.concat("%20") : output.concat(input[i]))) return Result::TooLarge;
  }
  return Result::Ok;
}

// RFC 3986 dot segments apply to the merged path. Preserve repeating slashes
// and the original query because both can be significant to signed URLs.
bool appendResolvedPath(String& output, const String& path) {
  const char* cursor = path.c_str();
  const char* end = cursor + strcspn(cursor, "?#");
  const size_t originLength = output.length();
  while (cursor < end) {
    const size_t remaining = end - cursor;
    if (remaining >= 2 && !strncmp(cursor, "/.", 2)) {
      if (remaining == 2 || cursor[2] == '/') {
        cursor += 2;
        if (cursor == end && !output.concat('/')) return false;
        continue;
      }
      if (cursor[2] == '.' && (remaining == 3 || cursor[3] == '/')) {
        const int slash = output.lastIndexOf('/');
        if (slash >= static_cast<int>(originLength)) output.remove(slash);
        cursor += 3;
        if (cursor == end && !output.concat('/')) return false;
        continue;
      }
    }
    const char* next = cursor + 1;
    while (next < end && *next != '/') ++next;
    if (!output.concat(cursor, next - cursor)) return false;
    cursor = next;
  }
  return output.concat(end);
}

Result resolveUri(const String& input, const String& base, String& output) {
  const size_t schemeEnd = strcspn(input.c_str(), ":/?#");
  if (input[schemeEnd] == ':') return normalizeUri(input, output);
  UrlParts origin;
  if (base.isEmpty() || !readUrl(base.c_str(), origin)) return Result::Invalid;

  String target;
  if (input.startsWith("//")) {
    if (!target.concat(origin.scheme == 8 ? "https:" : "http:") || !target.concat(input)) {
      return Result::TooLarge;
    }
    return normalizeUri(target, output);
  }
  if (!target.concat(base.c_str(), origin.authorityEnd)) return Result::TooLarge;

  String path;
  const char* basePath = base.c_str() + origin.authorityEnd;
  const size_t basePathLength = strcspn(basePath, "?#");
  if (input.startsWith("?")) {
    if (!path.concat(basePath, basePathLength)) return Result::TooLarge;
  } else if (!input.startsWith("/")) {
    size_t directoryLength = basePathLength;
    while (directoryLength && basePath[directoryLength - 1] != '/') --directoryLength;
    const bool ready = directoryLength ? path.concat(basePath, directoryLength) : path.concat('/');
    if (!ready) return Result::TooLarge;
  }
  if (!path.concat(input) || !appendResolvedPath(target, path)) return Result::TooLarge;
  return normalizeUri(target, output);
}

bool whitespace(char c) {
  return c == ' ' || c == '\t' || c == '\r';
}

constexpr uint32_t FetchTimeoutMs = 12000;
constexpr uint32_t IoTimeoutMs = 3500;
constexpr unsigned MaxRedirects = 4;
constexpr size_t MaxHeaderBytes = 8192;

int timeLeft(uint32_t started) {
  const uint32_t elapsed = millis() - started;
  return elapsed >= FetchTimeoutMs ? 0 : std::min(IoTimeoutMs, FetchTimeoutMs - elapsed);
}

bool isRedirect(unsigned status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

class Response {
public:
  Response(uint32_t playlistId, unsigned hop) : m_playlistId(playlistId), m_hop(hop) {}

  String body;
  String location;
  unsigned status = 0;

  void trace(const char* stage, unsigned detail = 0) const {
    LOGD("[TL] us=%u list=%u hop=%u stage=%s detail=%u\n", (unsigned)micros(),
         (unsigned)m_playlistId, m_hop, stage, detail);
  }

  Result read(esp_transport_handle_t client, uint32_t started, const std::atomic<bool>& cancelled) {
    http_parser parser;
    http_parser_init(&parser, HTTP_RESPONSE);
    parser.data = this;
    // Arduino String's length-based append reads one byte beyond the fragment.
    char bytes[1025];
    while (!m_complete && !cancelled.load(std::memory_order_relaxed)) {
      const int timeout = timeLeft(started);
      if (!timeout) return Result::Unreachable;
      const int count = esp_transport_read(client, bytes, sizeof(bytes) - 1, timeout);
      if (cancelled.load(std::memory_order_relaxed)) return Result::Unreachable;
      if (count <= 0) {
        if (count == 0 || esp_tls_get_and_clear_last_error(
              esp_transport_get_error_handle(client), nullptr, nullptr) != ESP_ERR_ESP_TLS_TCP_CLOSED_FIN) {
          return Result::Unreachable;
        }
        http_parser_execute(&parser, &Callbacks, "", 0);
        break;
      }
      bytes[count] = 0;
      http_parser_execute(&parser, &Callbacks, bytes, count);
      if (HTTP_PARSER_ERRNO(&parser) != HPE_OK && !m_complete) break;
    }
    if (m_tooLarge) return Result::TooLarge;
    return m_complete && timeLeft(started) ? Result::Ok : Result::Unreachable;
  }

private:
  uint32_t m_playlistId;
  unsigned m_hop;
  String m_header;
  String m_value;
  size_t m_headerBytes = 0;
  bool m_headerValue = false;
  bool m_identityEncoding = true;
  bool m_receivingBody = false;
  bool m_complete = false;
  bool m_tooLarge = false;
  bool m_firstBody = true;

  bool appendHeader(String& field, const char* bytes, size_t length) {
    m_headerBytes += length;
    return m_headerBytes <= MaxHeaderBytes && field.concat(bytes, length);
  }

  bool finishHeader() {
    m_value.trim();
    if (m_header.equalsIgnoreCase("Location")) {
      if (!location.isEmpty() || m_value.length() > MaxUriBytes) return false;
      location = std::move(m_value);
    } else if (m_header.equalsIgnoreCase("Content-Encoding")) {
      m_identityEncoding &= m_value.equalsIgnoreCase("identity");
    }
    m_header = String();
    m_value = String();
    m_headerValue = false;
    return true;
  }

  static const http_parser_settings Callbacks;
};

const http_parser_settings Response::Callbacks = [] {
  http_parser_settings callbacks{};
  callbacks.on_header_field = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& response = *static_cast<Response*>(parser->data);
    if (response.m_receivingBody) return 0;
    if (response.m_headerValue && !response.finishHeader()) return 1;
    return response.appendHeader(response.m_header, bytes, length) ? 0 : 1;
  };
  callbacks.on_header_value = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& response = *static_cast<Response*>(parser->data);
    if (response.m_receivingBody) return 0;
    response.m_headerValue = true;
    return response.appendHeader(response.m_value, bytes, length) ? 0 : 1;
  };
  callbacks.on_headers_complete = [](http_parser* parser) -> int {
    auto& response = *static_cast<Response*>(parser->data);
    if (!response.finishHeader() || parser->upgrade) return -1;
    response.status = parser->status_code;
    response.trace("playlist_header", response.status);
    if (response.status != 200) return 1;
    if (!response.m_identityEncoding) return -1;
    const uint64_t length = parser->flags & F_CONTENTLENGTH ? parser->content_length : 0;
    response.m_tooLarge = length > MaxBytes || (length && !response.body.reserve(length));
    response.m_receivingBody = true;
    return response.m_tooLarge ? -1 : 0;
  };
  callbacks.on_body = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& response = *static_cast<Response*>(parser->data);
    if (length && response.m_firstBody) {
      response.m_firstBody = false;
      response.trace("playlist_first_body", length);
    }
    response.m_tooLarge = length > MaxBytes - response.body.length() ||
                         !response.body.concat(bytes, length);
    return response.m_tooLarge ? 1 : 0;
  };
  callbacks.on_message_complete = [](http_parser* parser) -> int {
    static_cast<Response*>(parser->data)->m_complete = true;
    http_parser_pause(parser, 1);
    return 0;
  };
  return callbacks;
}();

Result download(const String& uri, uint32_t started, Response& response, const std::atomic<bool>& cancelled) {
  if (cancelled.load(std::memory_order_relaxed)) return Result::Unreachable;
  UrlParts parts;
  if (!readUrl(uri.c_str(), parts)) return Result::Invalid;
  const bool tls = parts.scheme == 8;
  auto* raw = tls ? esp_transport_ssl_init() : esp_transport_tcp_init();
  if (!raw) return Result::Unreachable;
  std::unique_ptr<esp_transport_item_t, decltype(&esp_transport_destroy)> client(raw, esp_transport_destroy);
  if (tls) esp_transport_ssl_crt_bundle_attach(raw, esp_crt_bundle_attach);
  const String host(uri.c_str() + parts.scheme, parts.hostEnd - parts.scheme);
  const char* target = uri.c_str() + parts.authorityEnd;
  String request;
  if (host.isEmpty() || !request.reserve(uri.length() + 100) ||
      !request.concat("GET ") || (*target != '/' && !request.concat('/')) || !request.concat(target) ||
      !request.concat(" HTTP/1.1\r\nHost: ") ||
      !request.concat(uri.c_str() + parts.scheme, parts.authorityEnd - parts.scheme) ||
      !request.concat("\r\nUser-Agent: LanDeck\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n")) {
    return Result::Unreachable;
  }
  const int timeout = timeLeft(started);
  if (!timeout || cancelled.load(std::memory_order_relaxed)) return Result::Unreachable;
  response.trace("playlist_open");
  if (esp_transport_connect(raw, host.c_str(), parts.port, timeout) != 0) {
    return Result::Unreachable;
  }
  size_t sent = 0;
  while (sent < request.length()) {
    const int left = timeLeft(started);
    if (!left || cancelled.load(std::memory_order_relaxed)) return Result::Unreachable;
    const int count = esp_transport_write(raw, request.c_str() + sent, request.length() - sent, left);
    if (count <= 0) return Result::Unreachable;
    sent += count;
  }
  response.trace("playlist_request_sent");
  return response.read(raw, started, cancelled);
}

}  // namespace

bool isM3uUri(const String& uri) {
  UrlParts parts;
  if (!readUrl(uri.c_str(), parts)) return false;
  const char* path = uri.c_str() + parts.authorityEnd;
  const size_t length = strcspn(path, "?#");
  return length >= 4 && !strncasecmp(path + length - 4, ".m3u", 4);
}

Result parse(const String& text, const String& baseUri, Tracks& out) {
  if (text.isEmpty()) return Result::Empty;
  if (text.length() > MaxBytes) return Result::TooLarge;
  const char* cursor = text.c_str();
  const char* end = cursor + text.length();
  if (memchr(cursor, '\0', text.length())) return Result::Invalid;
  if (text.length() >= 3 && !memcmp(cursor, "\xef\xbb\xbf", 3)) cursor += 3;

  String base;
  if (!baseUri.isEmpty()) {
    const Result result = normalizeUri(baseUri, base);
    if (result != Result::Ok) return result;
  }

  Tracks parsed;
  parsed.reserve(MaxTracks);
  Result result = Result::Ok;
  String title;
  size_t resolvedBytes = 0;
  while (cursor < end) {
    auto* newline = static_cast<const char*>(memchr(cursor, '\n', end - cursor));
    const char* line = cursor;
    const char* lineEnd = newline ? newline : end;
    cursor = newline ? newline + 1 : end;
    while (line < lineEnd && whitespace(*line)) ++line;
    while (line < lineEnd && whitespace(lineEnd[-1])) --lineEnd;
    if (line == lineEnd) continue;
    const size_t length = lineEnd - line;

    if (*line == '#') {
      if (length >= 7 && !strncasecmp(line, "#EXT-X-", 7)) return Result::Hls;
      if (result == Result::Ok && length >= 8 && !strncasecmp(line, "#EXTINF:", 8)) {
        title = String();
        const auto* comma = static_cast<const char*>(memchr(line + 8, ',', length - 8));
        if (comma) {
          const char* label = comma + 1;
          while (label < lineEnd && whitespace(*label)) ++label;
          if (!title.concat(label, lineEnd - label)) result = Result::TooLarge;
        }
      }
      continue;
    }
    if (result != Result::Ok) continue;
    if (parsed.size() == MaxTracks || length > MaxUriBytes) {
      result = Result::TooLarge;
      continue;
    }
    const String uri(line, length);
    Track track;
    result = uri.length() == length ? resolveUri(uri, base, track.uri) : Result::TooLarge;
    if (result != Result::Ok) continue;
    resolvedBytes += track.uri.length() + title.length();
    if (resolvedBytes > MaxBytes) {
      result = Result::TooLarge;
      continue;
    }
    if (!title.isEmpty()) track.title = std::move(title);
    parsed.push_back(std::move(track));
  }

  if (result != Result::Ok) return result;
  if (parsed.empty()) return Result::Empty;
  out.swap(parsed);
  return Result::Ok;
}

Result fetch(const String& uri, Tracks& out, uint32_t playlistId, const std::atomic<bool>& cancelled) {
  if (cancelled.load(std::memory_order_relaxed)) return Result::Unreachable;
  const uint32_t started = millis();
  String url;
  Result result = normalizeUri(uri, url);
  if (result != Result::Ok) return result;

  for (unsigned hop = 0; hop <= MaxRedirects; ++hop) {
    Response response(playlistId, hop);
    result = download(url, started, response, cancelled);
    if (result != Result::Ok) return result;
    if (cancelled.load(std::memory_order_relaxed)) return Result::Unreachable;
    if (response.status == 200) {
      response.trace("playlist_parse", response.body.length());
      result = parse(response.body, url, out);
      response.trace("playlist_parsed", static_cast<unsigned>(result));
      return result;
    }
    if (!isRedirect(response.status) || response.location.isEmpty()) break;

    String next;
    result = resolveUri(response.location, url, next);
    if (result != Result::Ok || (url.startsWith("https://") && !next.startsWith("https://"))) break;
    url = std::move(next);
  }
  return Result::Unreachable;
}

}  // namespace MusicPlaylist
