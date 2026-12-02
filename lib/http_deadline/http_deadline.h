#pragma once

#include <WebServer.h>

// Retain the Arduino server's route and response API. Feed its handlers only
// after the incremental request parser has received a complete message.
class DeadlineWebServer final : public WebServer {
public:
  using WebServer::WebServer;

  void handleClient() override;
  void close() override;

protected:
  size_t _currentClientWrite(const char* bytes, size_t length) override;
  size_t _currentClientWrite_P(PGM_P bytes, size_t length) override;

private:
  static const http_parser_settings s_callbacks;
  static constexpr size_t kReadSlice = 2048;

  http_parser m_parser{};
  char m_input[kReadSlice];
  String m_target;
  String m_headerName;
  String m_headerValue;
  String m_contentType;
  String m_query;
  String m_body;
  uint32_t m_lastProgressAt = 0;
  size_t m_headerBytes = 0;
  int m_rejectCode = 0;
  bool m_readingHeaderValue = false;
  bool m_receivedBytes = false;
  bool m_messageComplete = false;
  bool m_replyStarted = false;
  bool m_rawPending = false;

  uint8_t* m_reply = nullptr;
  size_t m_replyCapacity = 0;
  size_t m_replySize = 0;
  size_t m_replySent = 0;
  bool m_replyFailed = false;

  bool expired() const;
  bool acceptClient();
  void finishClient();
  void yieldIdleClient();
  void sendParseError();
  void dispatch();
  void drainReply();

  bool appendHeader(String& target, const char* bytes, size_t length);
  bool finishHeader();
  bool finishHeaders();
  bool receiveBody(const char* bytes, size_t length);
  bool parseArguments();
  void rawEvent(HTTPRawStatus status);
};
