#pragma once
// A small JSON reader for SteamVR's action manifests and binding files
// (src/hl2vr/openvr_api.cpp): objects, arrays, strings, numbers, true, false,
// null. Malformed input reads as null from where it stops.
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace hl2vr::json {

struct Value {
  enum Type { Null, Bool, Number, String, Array, Object } type = Null;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Value> array;
  std::map<std::string, Value> object;

  const Value &operator[](const std::string &key) const {
    static const Value none;
    const auto it = object.find(key);
    return type == Object && it != object.end() ? it->second : none;
  }
  bool has(const std::string &key) const { return type == Object && object.count(key) != 0; }
  // Strings and numbers both read as text (binding parameters are strings).
  std::string text(const std::string &fallback = {}) const {
    if (type == String)
      return string;
    if (type == Number)
      return std::to_string(number);
    if (type == Bool)
      return boolean ? "true" : "false";
    return fallback;
  }
  double numberOr(double fallback) const {
    if (type == Number)
      return number;
    if (type == String && !string.empty()) {
      char *end = nullptr;
      const double v = std::strtod(string.c_str(), &end);
      return end && *end == 0 ? v : fallback;
    }
    return fallback;
  }
};

class Parser {
public:
  explicit Parser(const std::string &text) : m_text(text) {}
  Value parse() {
    Value v = value();
    return v;
  }

private:
  const std::string &m_text;
  size_t m_at = 0;

  void space() {
    while (m_at < m_text.size()) {
      const char c = m_text[m_at];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++m_at;
      } else if (c == '/' && m_at + 1 < m_text.size() && m_text[m_at + 1] == '/') {
        while (m_at < m_text.size() && m_text[m_at] != '\n')
          ++m_at;
      } else {
        break;
      }
    }
  }
  bool take(char c) {
    space();
    if (m_at < m_text.size() && m_text[m_at] == c) {
      ++m_at;
      return true;
    }
    return false;
  }
  std::string str() {
    std::string out;
    if (!take('"'))
      return out;
    while (m_at < m_text.size() && m_text[m_at] != '"') {
      char c = m_text[m_at++];
      if (c == '\\' && m_at < m_text.size()) {
        const char e = m_text[m_at++];
        switch (e) {
        case 'n': c = '\n'; break;
        case 't': c = '\t'; break;
        case 'r': c = '\r'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'u': {
          // Basic Multilingual Plane only, as UTF-8.
          const unsigned code = unsigned(std::strtoul(m_text.substr(m_at, 4).c_str(), nullptr, 16));
          m_at += 4;
          if (code < 0x80) {
            out += char(code);
          } else if (code < 0x800) {
            out += char(0xc0 | (code >> 6));
            out += char(0x80 | (code & 0x3f));
          } else {
            out += char(0xe0 | (code >> 12));
            out += char(0x80 | ((code >> 6) & 0x3f));
            out += char(0x80 | (code & 0x3f));
          }
          continue;
        }
        default: c = e; break;
        }
      }
      out += c;
    }
    ++m_at;
    return out;
  }
  Value value() {
    Value v;
    space();
    if (m_at >= m_text.size())
      return v;
    const char c = m_text[m_at];
    if (c == '{') {
      ++m_at;
      v.type = Value::Object;
      if (take('}'))
        return v;
      do {
        space();
        std::string key = str();
        if (!take(':'))
          return v;
        v.object[key] = value();
      } while (take(','));
      take('}');
    } else if (c == '[') {
      ++m_at;
      v.type = Value::Array;
      if (take(']'))
        return v;
      do
        v.array.push_back(value());
      while (take(','));
      take(']');
    } else if (c == '"') {
      v.type = Value::String;
      v.string = str();
    } else if (m_text.compare(m_at, 4, "true") == 0) {
      v.type = Value::Bool, v.boolean = true, m_at += 4;
    } else if (m_text.compare(m_at, 5, "false") == 0) {
      v.type = Value::Bool, m_at += 5;
    } else if (m_text.compare(m_at, 4, "null") == 0) {
      m_at += 4;
    } else {
      char *end = nullptr;
      v.number = std::strtod(m_text.c_str() + m_at, &end);
      if (end && end != m_text.c_str() + m_at) {
        v.type = Value::Number;
        m_at = size_t(end - m_text.c_str());
      } else {
        m_at = m_text.size();
      }
    }
    return v;
  }
};

inline Value parse(const std::string &text) { return Parser(text).parse(); }

} // namespace hl2vr::json
