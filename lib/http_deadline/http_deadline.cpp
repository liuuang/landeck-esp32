#include "http_deadline.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>
#include <esp_heap_caps.h>
#include <lwip/sockets.h>

// Use lwIP's explicit socket names without shadowing WebServer methods.
#undef close
#undef send

namespace {
constexpr uint32_t kRequestTimeoutMs = 15000;
constexpr uint32_t kLargeUploadTimeoutMs = 120000;
constexpr uint32_t kRejectedUploadCloseMs = 250;
constexpr uint32_t kClientYieldIdleMs = 750;
constexpr uint32_t kRawYieldIdleMs = 3000;
constexpr size_t kHeaderLimit = 12 * 1024;
constexpr size_t kTargetLimit = 4096;
// A 12 KiB station list can expand to 36 KiB when its form is URL-encoded.
constexpr size_t kFormLimit = 40 * 1024;
constexpr size_t kRawLimit = 96 * 1024;
// The existing QR decoder and its HTTP headers together use about 236 KiB.
constexpr size_t kReplyLimit = 384 * 1024;
constexpr size_t kWriteSlice = 4096;
constexpr unsigned kArgumentLimit = 128;

bool tryAgain() {
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}
}  // namespace

const http_parser_settings DeadlineWebServer::s_callbacks = [] {
  http_parser_settings callbacks{};
  callbacks.on_url = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& server = *static_cast<DeadlineWebServer*>(parser->data);
    if (server.m_target.length() + length > kTargetLimit) {
      server.m_rejectCode = 414;
      return 1;
    }
    return server.appendHeader(server.m_target, bytes, length) ? 0 : 1;
  };
  callbacks.on_header_field = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& server = *static_cast<DeadlineWebServer*>(parser->data);
    if (server.m_readingHeaderValue && !server.finishHeader()) return 1;
    return server.appendHeader(server.m_headerName, bytes, length) ? 0 : 1;
  };
  callbacks.on_header_value = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& server = *static_cast<DeadlineWebServer*>(parser->data);
    server.m_readingHeaderValue = true;
    return server.appendHeader(server.m_headerValue, bytes, length) ? 0 : 1;
  };
  callbacks.on_headers_complete = [](http_parser* parser) -> int {
    auto& server = *static_cast<DeadlineWebServer*>(parser->data);
    // Values 1 and 2 are special to http_parser, so use a distinct error value.
    return server.finishHeaders() ? 0 : -1;
  };
  callbacks.on_body = [](http_parser* parser, const char* bytes, size_t length) -> int {
    auto& server = *static_cast<DeadlineWebServer*>(parser->data);
    return server.receiveBody(bytes, length) ? 0 : 1;
  };
  callbacks.on_message_complete = [](http_parser* parser) -> int {
    auto& server = *static_cast<DeadlineWebServer*>(parser->data);
    server.m_messageComplete = true;
    // The web UI replies with Connection: close. Stop before any pipelined message.
    http_parser_pause(parser, 1);
    return 0;
  };
  return callbacks;
}();

bool DeadlineWebServer::expired() const {
  return millis() - _statusChange >= (m_largeRawRequest ? kLargeUploadTimeoutMs : kRequestTimeoutMs);
}

bool DeadlineWebServer::acceptClient() {
  _currentClient = _server.available();
  if (_currentClient.fd() < 0) return false;

  // lwIP uses SO_SNDTIMEO when retrying a close that could not allocate a FIN.
  // Receive and reply themselves always use MSG_DONTWAIT.
  const timeval closeTimeout = {0, 250000};
  lwip_setsockopt(_currentClient.fd(), SOL_SOCKET, SO_SNDTIMEO, &closeTimeout, sizeof(closeTimeout));

  _statusChange = millis();
  m_lastProgressAt = _statusChange;
  _currentStatus = HC_WAIT_READ;
  _currentHandler = nullptr;
  _clientContentLength = 0;
  _contentLength = CONTENT_LENGTH_NOT_SET;
  _chunked = false;
  _hostHeader = "";
  _responseHeaders = "";
  _currentVersion = 1;
  for (int i = 0; i < _headerKeysCount; ++i) _currentHeaders[i].value = "";

  http_parser_init(&m_parser, HTTP_REQUEST);
  m_parser.data = this;
  m_headerBytes = 0;
  m_rejectCode = 0;
  m_readingHeaderValue = false;
  m_receivedBytes = false;
  m_messageComplete = false;
  m_replyStarted = false;
  m_largeRawRequest = false;
  m_earlyUploadRejection = false;
  m_rawUploadError = nullptr;
  m_replyFailed = false;
  return true;
}

void DeadlineWebServer::finishClient() {
  if (m_rawPending) rawEvent(RAW_ABORTED);
  _currentRaw.reset();
  _currentClient.stop();
  _currentStatus = HC_NONE;
  _currentHandler = nullptr;
  _currentUri = "";
  delete[] _currentArgs;
  _currentArgs = nullptr;
  _currentArgCount = 0;
  m_target = String();
  m_headerName = String();
  m_headerValue = String();
  m_contentType = String();
  m_query = String();
  m_body = String();
  free(m_reply);
  m_reply = nullptr;
  m_replyCapacity = m_replySize = m_replySent = 0;
}

void DeadlineWebServer::yieldIdleClient() {
  const uint32_t idleLimit = m_rawPending ? kRawYieldIdleMs : kClientYieldIdleMs;
  if (millis() - m_lastProgressAt < idleLimit || !_server.hasClient()) return;
  // hasClient() caches an accepted socket. Consume it immediately after releasing the idle slot.
  finishClient();
  acceptClient();
}

void DeadlineWebServer::close() {
  finishClient();
  WebServer::close();
}

bool DeadlineWebServer::appendHeader(String& target, const char* bytes, size_t length) {
  m_headerBytes += length;
  if (m_headerBytes > kHeaderLimit) {
    m_rejectCode = 431;
    return false;
  }
  if (!length || target.concat(bytes, static_cast<unsigned>(length))) return true;
  m_rejectCode = 503;
  return false;
}

bool DeadlineWebServer::finishHeader() {
  if (m_headerName.isEmpty()) return true;
  m_headerValue.trim();
  if (m_headerName.equalsIgnoreCase("Transfer-Encoding")) return false;
  if (m_headerName.equalsIgnoreCase("Content-Type")) m_contentType = m_headerValue;
  if (m_headerName.equalsIgnoreCase("Host")) {
    if (!_hostHeader.isEmpty()) return false;
    _hostHeader = m_headerValue;
  }
  _collectHeader(m_headerName.c_str(), m_headerValue.c_str());
  m_headerName = "";
  m_headerValue = "";
  m_readingHeaderValue = false;
  return true;
}

bool DeadlineWebServer::finishHeaders() {
  if (!finishHeader() || m_parser.http_major != 1 || m_parser.http_minor > 1 ||
      m_parser.upgrade || (m_parser.flags & (F_CHUNKED | F_UPGRADE)) || m_target.isEmpty()) {
    return false;
  }

  const int queryStart = m_target.indexOf('?');
  _currentUri = queryStart < 0 ? m_target : m_target.substring(0, queryStart);
  if (queryStart >= 0) m_query = m_target.substring(queryStart + 1);
  _currentMethod = static_cast<HTTPMethod>(m_parser.method);
  _currentVersion = static_cast<uint8_t>(m_parser.http_minor);
  for (RequestHandler* handler = _firstHandler; handler; handler = handler->next()) {
    if (handler->canHandle(_currentMethod, _currentUri)) {
      _currentHandler = handler;
      break;
    }
  }

  const bool raw = _currentHandler && _currentHandler->canRaw(_currentUri);
  const bool largeUpload = raw && _currentHandler == m_largeRawHandler;
  const int separator = m_contentType.indexOf(';');
  if (separator >= 0) m_contentType.remove(separator);
  m_contentType.trim();
  m_contentType.toLowerCase();
  if (m_contentType.startsWith("multipart/")) {
    m_rejectCode = 415;
    m_earlyUploadRejection = largeUpload;
    return false;
  }

  const size_t bodyLimit = largeUpload ? m_largeRawLimit : raw ? kRawLimit : kFormLimit;
  const uint64_t length = m_parser.flags & F_CONTENTLENGTH ? m_parser.content_length : 0;
  if (length > bodyLimit) {
    m_rejectCode = 413;
    m_earlyUploadRejection = largeUpload;
    return false;
  }
  m_largeRawRequest = largeUpload;
  _clientContentLength = static_cast<int>(length);
  if (raw) {
    if (!parseArguments()) return false;
    _currentRaw.reset(new (std::nothrow) HTTPRaw{});
    if (_currentRaw) {
      rawEvent(RAW_START);
      return !m_rawUploadError;
    }
  } else if (length == 0 || m_body.reserve(_clientContentLength)) {
    return true;
  }
  m_rejectCode = 503;
  return false;
}

bool DeadlineWebServer::receiveBody(const char* bytes, size_t length) {
  if (m_rawPending) {
    while (length) {
      const size_t chunk = std::min(length, sizeof(_currentRaw->buf));
      memcpy(_currentRaw->buf, bytes, chunk);
      _currentRaw->currentSize = chunk;
      _currentRaw->totalSize += chunk;
      rawEvent(RAW_WRITE);
      if (m_rawUploadError) return false;
      bytes += chunk;
      length -= chunk;
    }
    return true;
  }
  if (memchr(bytes, '\0', length)) return false;
  if (m_body.concat(bytes, static_cast<unsigned>(length))) return true;
  m_rejectCode = 503;
  return false;
}

bool DeadlineWebServer::parseArguments() {
  unsigned fieldCount = 1;
  for (unsigned i = 0; i < m_query.length(); ++i) {
    if (m_query[i] == '&' && ++fieldCount > kArgumentLimit) return false;
  }
  _parseArguments(m_query);
  return true;
}

void DeadlineWebServer::rawEvent(HTTPRawStatus status) {
  m_rawPending = status == RAW_START || status == RAW_WRITE;
  _currentRaw->status = status;
  if (status != RAW_WRITE) _currentRaw->currentSize = 0;
  _currentHandler->raw(*this, _currentUri, *_currentRaw);
}

void DeadlineWebServer::dispatch() {
  if (m_rawPending) {
    rawEvent(RAW_END);
  } else {
    const bool encoded = m_contentType == "application/x-www-form-urlencoded";
    if (encoded && !m_body.isEmpty()) {
      if ((!m_query.isEmpty() && !m_query.concat('&')) || !m_query.concat(m_body)) {
        m_rejectCode = 503;
        sendParseError();
        return;
      }
    }
    if (!parseArguments()) {
      sendParseError();
      return;
    }
    if (!encoded && !m_body.isEmpty()) {
      RequestArgument& plain = _currentArgs[_currentArgCount++];
      plain.key = "plain";
      plain.value = std::move(m_body);
    }
  }
  m_replyStarted = true;
  _handleRequest();
}

void DeadlineWebServer::sendParseError() {
  if (m_rawPending) rawEvent(RAW_ABORTED);
  m_replyStarted = true;
  m_earlyUploadRejection |= m_largeRawRequest;
  if (m_rawUploadError) {
    send(m_rejectCode, "text/plain; charset=utf-8", m_rawUploadError);
    return;
  }
  switch (m_rejectCode) {
    case 413: send(413, "text/plain", "Request body too large"); break;
    case 414: send(414, "text/plain", "Request target too long"); break;
    case 415: send(415, "text/plain", "Unsupported request content type"); break;
    case 431: send(431, "text/plain", "Request headers too large"); break;
    case 503: send(503, "text/plain", "Insufficient memory for request"); break;
    default: send(400, "text/plain", "Invalid HTTP request"); break;
  }
}

size_t DeadlineWebServer::_currentClientWrite(const char* bytes, size_t length) {
  if (m_replyFailed || expired() || _currentClient.fd() < 0) return 0;
  size_t sent = 0;
  if (m_replySize == 0 && length) {
    const int result = lwip_send(_currentClient.fd(), bytes, std::min(length, kWriteSlice), MSG_DONTWAIT);
    if (result > 0) {
      sent = static_cast<size_t>(result);
      m_lastProgressAt = millis();
    } else if (result < 0 && !tryAgain()) {
      m_replyFailed = true;
    }
  }
  const size_t remaining = length - sent;
  if (m_replyFailed || remaining == 0) return sent;

  if (remaining > kReplyLimit - m_replySize) {
    m_replyFailed = true;
    return sent;
  }
  const size_t required = m_replySize + remaining;
  if (required > m_replyCapacity) {
    const size_t capacity = std::max(required, std::min(std::max(m_replyCapacity * 2, kWriteSlice), kReplyLimit));
    auto* reply = static_cast<uint8_t*>(heap_caps_realloc(m_reply, capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!reply && capacity <= kWriteSlice) {
      reply = static_cast<uint8_t*>(heap_caps_realloc(m_reply, capacity, MALLOC_CAP_8BIT));
    }
    if (!reply) {
      m_replyFailed = true;
      return sent;
    }
    m_reply = reply;
    m_replyCapacity = capacity;
  }
  memcpy(m_reply + m_replySize, bytes + sent, remaining);
  m_replySize = required;
  return length;
}

size_t DeadlineWebServer::_currentClientWrite_P(PGM_P bytes, size_t length) {
  return _currentClientWrite(bytes, length);
}

void DeadlineWebServer::drainReply() {
  if (m_replyFailed || expired()) {
    finishClient();
    return;
  }
  if (m_replySize != m_replySent) {
    const size_t length = std::min(m_replySize - m_replySent, kWriteSlice);
    const int result = lwip_send(_currentClient.fd(), m_reply + m_replySent, length, MSG_DONTWAIT);
    if (result <= 0) {
      if (result < 0 && !tryAgain()) finishClient();
      else yieldIdleClient();
      return;
    }
    m_lastProgressAt = millis();
    m_replySent += static_cast<size_t>(result);
    if (m_replySent != m_replySize) return;
  }

  // lwIP can reset a fully closed socket while unread upload bytes remain.
  if (m_earlyUploadRejection && lwip_shutdown(_currentClient.fd(), SHUT_WR) == 0) {
    _currentStatus = HC_WAIT_CLOSE;
    _statusChange = millis();
  } else {
    finishClient();
  }
}

void DeadlineWebServer::handleClient() {
  if (_currentStatus == HC_NONE && !acceptClient()) {
    if (_nullDelay) delay(1);
    return;
  }
  if (_currentStatus == HC_WAIT_CLOSE) {
    if (millis() - _statusChange >= kRejectedUploadCloseMs) {
      finishClient();
    } else {
      const int received = lwip_recv(_currentClient.fd(), m_input, sizeof(m_input), MSG_DONTWAIT);
      if (received == 0 || (received < 0 && !tryAgain())) finishClient();
    }
    return;
  }
  if (expired()) {
    finishClient();
    return;
  }
  if (m_replyStarted) {
    drainReply();
    return;
  }

  const int received = lwip_recv(_currentClient.fd(), m_input, kReadSlice, MSG_DONTWAIT);
  if (received <= 0) {
    if (received == 0 || !tryAgain() || (!m_receivedBytes && millis() - _statusChange >= HTTP_MAX_DATA_WAIT)) {
      finishClient();
    } else {
      yieldIdleClient();
    }
    return;
  }
  m_receivedBytes = true;
  m_lastProgressAt = millis();
  // Arduino String::concat reads the byte after each parser fragment.
  m_input[received] = '\0';
  const size_t parsed = http_parser_execute(&m_parser, &s_callbacks, m_input, received);
  if (expired()) {
    finishClient();
  } else if (m_messageComplete && HTTP_PARSER_ERRNO(&m_parser) == HPE_PAUSED) {
    dispatch();
    drainReply();
  } else if (parsed != static_cast<size_t>(received) || HTTP_PARSER_ERRNO(&m_parser) != HPE_OK) {
    sendParseError();
    drainReply();
  }
}
