#pragma once

#include <stdint.h>
#include <string.h>

namespace SoapRequest {
enum class Tag { Open, Close, Empty, Comment, Cdata, Instruction };

struct Element {
  unsigned start = 0;
  unsigned end = 0;
  unsigned nameStart = 0;
  unsigned localStart = 0;
  unsigned nameEnd = 0;
  Tag tag = Tag::Open;
};

inline bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

inline bool nameChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == ':' || c == '-' || c == '.';
}

// Read markup without interpreting attribute values or loading entity declarations.
inline bool nextElement(const String& xml, unsigned from, Element& element) {
  const int found = xml.indexOf('<', from);
  if (found < 0 || static_cast<unsigned>(found + 1) >= xml.length()) return false;
  element = {};
  const unsigned start = element.start = found;
  const char* tail = xml.c_str() + start;
  if (tail[1] == '?' || tail[1] == '!') {
    const char* terminator;
    unsigned content;
    if (strncmp(tail, "<!--", 4) == 0) {
      element.tag = Tag::Comment; terminator = "-->"; content = start + 4;
    } else if (strncmp(tail, "<![CDATA[", 9) == 0) {
      element.tag = Tag::Cdata; terminator = "]]>"; content = start + 9;
    } else if (tail[1] == '?') {
      element.tag = Tag::Instruction; terminator = "?>"; content = start + 2;
    } else {
      return false;
    }
    const int close = xml.indexOf(terminator, content);
    if (close < 0) return false;
    element.end = static_cast<unsigned>(close) + strlen(terminator);
    return true;
  }

  const bool closing = xml[start + 1] == '/';
  unsigned pos = start + (closing ? 2 : 1);
  element.nameStart = element.localStart = pos;
  while (pos < xml.length() && nameChar(xml[pos])) {
    if (xml[pos++] == ':') element.localStart = pos;
  }
  if (pos == element.localStart) return false;
  element.nameEnd = pos;
  if (pos < xml.length() && !space(xml[pos]) && xml[pos] != '/' && xml[pos] != '>') return false;
  char quote = 0;
  for (; pos < xml.length(); ++pos) {
    const char c = xml[pos];
    if (quote) {
      if (c == quote) quote = 0;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '>') {
      element.tag = closing ? Tag::Close : (xml[pos - 1] == '/' ? Tag::Empty : Tag::Open);
      element.end = pos + 1;
      return true;
    } else if (c == '<') {
      return false;
    }
  }
  return false;
}

inline bool localNameIs(const String& xml, const Element& node, const char* name) {
  const size_t length = node.nameEnd - node.localStart;
  return length == strlen(name) && memcmp(xml.c_str() + node.localStart, name, length) == 0;
}

inline bool child(const String& xml, unsigned from, const char* name, Element& node) {
  unsigned depth = 0;
  while (nextElement(xml, from, node)) {
    from = node.end;
    if (node.tag == Tag::Close) {
      if (depth == 0) return false;
      --depth;
    } else if (node.tag == Tag::Open || node.tag == Tag::Empty) {
      if (depth == 0 && (!name || localNameIs(xml, node, name))) return true;
      if (node.tag == Tag::Open) ++depth;
    }
  }
  return false;
}

inline bool action(const String& xml, Element& node) {
  Element envelope, body;
  return child(xml, 0, nullptr, envelope) && envelope.tag == Tag::Open &&
         localNameIs(xml, envelope, "Envelope") &&
         child(xml, envelope.end, "Body", body) && body.tag == Tag::Open &&
         child(xml, body.end, nullptr, node);
}

inline bool appendEntity(String& value, const String& xml, unsigned from, unsigned end) {
  if (from == end) return false;
  if (xml[from] != '#') {
    if (end - from > 4) return false;
    const String name = xml.substring(from, end);
    if (name == "amp") return value.concat('&');
    if (name == "lt") return value.concat('<');
    if (name == "gt") return value.concat('>');
    if (name == "quot") return value.concat('"');
    if (name == "apos") return value.concat('\'');
    return false;
  }
  ++from;
  const unsigned base = from < end && xml[from] == 'x' ? 16 : 10;
  if (base == 16) ++from;
  if (from == end) return false;
  uint32_t code = 0;
  for (; from < end; ++from) {
    const char c = xml[from];
    const unsigned digit = c >= '0' && c <= '9' ? c - '0' :
                           c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                           c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
    if (digit >= base || code > (0x10ffff - digit) / base) return false;
    code = code * base + digit;
  }
  if ((code < 0x20 && code != '\t' && code != '\n' && code != '\r') ||
      (code >= 0xd800 && code <= 0xdfff) || code == 0xfffe || code == 0xffff) return false;
  if (code < 0x80) return value.concat(static_cast<char>(code));
  // Arduino String's length-based concat also reads the terminator.
  char utf8[5] = {};
  const unsigned count = code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
  for (unsigned i = count - 1; i > 0; --i) {
    utf8[i] = static_cast<char>(0x80 | (code & 0x3f));
    code >>= 6;
  }
  utf8[0] = static_cast<char>((count == 2 ? 0xc0 : count == 3 ? 0xe0 : 0xf0) | code);
  return value.concat(utf8, count);
}

inline bool appendText(String& value, const String& xml, unsigned from, unsigned end) {
  while (from < end) {
    const int match = xml.indexOf('&', from);
    if (match < 0 || static_cast<unsigned>(match) >= end) {
      return value.concat(xml.c_str() + from, end - from);
    }
    const unsigned amp = match;
    if (amp > from && !value.concat(xml.c_str() + from, amp - from)) return false;
    const int semicolon = xml.indexOf(';', amp + 1);
    if (semicolon < 0 || static_cast<unsigned>(semicolon) >= end ||
        !appendEntity(value, xml, amp + 1, semicolon)) return false;
    from = semicolon + 1;
  }
  return true;
}

inline bool argument(const String& xml, const Element& action, const char* name, String& value) {
  if (action.nameEnd == 0 || action.tag != Tag::Open) return false;
  Element arg;
  if (!child(xml, action.end, name, arg)) return false;
  value = "";
  if (arg.tag == Tag::Empty) return true;
  Element token;
  for (unsigned from = arg.end; nextElement(xml, from, token); from = token.end) {
    if (!appendText(value, xml, from, token.start)) return false;
    if (token.tag == Tag::Close) {
      const size_t length = arg.nameEnd - arg.nameStart;
      return token.nameEnd - token.nameStart == length &&
             memcmp(xml.c_str() + token.nameStart, xml.c_str() + arg.nameStart, length) == 0;
    }
    if (token.tag == Tag::Cdata) {
      constexpr size_t prefix = sizeof("<![CDATA[") - 1;
      constexpr size_t suffix = sizeof("]]>") - 1;
      const size_t content = token.start + prefix;
      const size_t length = token.end - content - suffix;
      if (length && !value.concat(xml.c_str() + content, length)) return false;
    } else if (token.tag != Tag::Comment && token.tag != Tag::Instruction) {
      return false;
    }
  }
  return false;
}
}  // namespace SoapRequest
