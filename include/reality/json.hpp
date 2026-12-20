#pragma once

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

namespace reality::json {

// Append a double rendered as ECMAScript Number::toString (ECMA-262
// 6.1.6.1.20), which is the form JSON.stringify produces and therefore the
// form the TypeScript runtime already emits.  Shortest round-trip digits;
// integer form when the value is whole and within plain range; exponential
// form only outside 1e21 / 1e-7.
//
// Stack-buffer implementation (RealityEngine_CPP#235): zero heap allocations
// per number, byte-identical to the prior implementation (RealityEngine_CI#91).
inline void format_double_into(double value, std::string& out) {
  if (std::isnan(value) || std::isinf(value)) {
    out.append("null", 4);
    return;
  }
  if (value == 0.0) {
    out.push_back('0');
    return;
  }
  if (value == 1.0) {
    out.push_back('1');
    return;
  }
  if (value == -1.0) {
    out.append("-1", 2);
    return;
  }

  // Exact integers within IEEE-754 safe range (|v| <= 2^53) always format as
  // plain base-10 integers under ECMA-262 (k <= n <= 16 < 21).
  if (value >= -9007199254740992.0 && value <= 9007199254740992.0) {
    const double tr = std::trunc(value);
    if (tr == value) {
      char ibuf[32];
      auto res = std::to_chars(ibuf, ibuf + sizeof(ibuf), static_cast<long long>(tr));
      if (res.ec == std::errc{}) {
        out.append(ibuf, static_cast<std::size_t>(res.ptr - ibuf));
        return;
      }
    }
  }

  const bool negative = value < 0.0;
  const double magnitude = negative ? -value : value;

  char buf[64];
  auto res = std::to_chars(buf, buf + sizeof(buf), magnitude, std::chars_format::scientific);
  if (res.ec != std::errc{}) {
    out.append("null", 4);
    return;
  }

  const char* const end = res.ptr;
  const char* epos = buf;
  while (epos < end && *epos != 'e') ++epos;

  char digits[32];
  int k = 0;
  for (const char* p = buf; p < epos; ++p) {
    if (*p != '.') digits[k++] = *p;
  }

  int expVal = 0;
  if (epos + 1 < end) {
    const char* ep = epos + 1;
    if (*ep == '+') ++ep;
    std::from_chars(ep, end, expVal);
  }
  // ECMA-262 names: s = digits[0..k), k = digit count, n = decimal point position.
  const int n = expVal + 1;

  if (negative) out.push_back('-');

  if (k <= n && n <= 21) {
    out.append(digits, static_cast<std::size_t>(k));
    out.append(static_cast<std::size_t>(n - k), '0');
  } else if (0 < n && n <= 21) {
    out.append(digits, static_cast<std::size_t>(n));
    out.push_back('.');
    out.append(digits + n, static_cast<std::size_t>(k - n));
  } else if (-6 < n && n <= 0) {
    out.append("0.", 2);
    out.append(static_cast<std::size_t>(-n), '0');
    out.append(digits, static_cast<std::size_t>(k));
  } else {
    out.push_back(digits[0]);
    if (k > 1) {
      out.push_back('.');
      out.append(digits + 1, static_cast<std::size_t>(k - 1));
    }
    out.push_back('e');
    const int e = n - 1;
    out.push_back(e >= 0 ? '+' : '-');
    char ebuf[16];
    auto eres = std::to_chars(ebuf, ebuf + sizeof(ebuf), e >= 0 ? e : -e);
    out.append(ebuf, static_cast<std::size_t>(eres.ptr - ebuf));
  }
}

inline std::string format_double(double value) {
  std::string out;
  format_double_into(value, out);
  return out;
}

class Value {
public:
  using Array = std::vector<Value>;
  using Object = std::map<std::string, Value>;
  using Data = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

  Data data;

  Value() : data(nullptr) {}
  Value(std::nullptr_t) : data(nullptr) {}
  Value(bool v) : data(v) {}
  Value(int v) : data(static_cast<double>(v)) {}
  Value(long v) : data(static_cast<double>(v)) {}
  Value(double v) : data(v) {}
  Value(const char* v) : data(std::string(v)) {}
  Value(std::string v) : data(std::move(v)) {}
  Value(Array v) : data(std::move(v)) {}
  Value(Object v) : data(std::move(v)) {}

  bool is_null() const { return std::holds_alternative<std::nullptr_t>(data); }
  bool is_bool() const { return std::holds_alternative<bool>(data); }
  bool is_number() const { return std::holds_alternative<double>(data); }
  bool is_string() const { return std::holds_alternative<std::string>(data); }
  bool is_array() const { return std::holds_alternative<Array>(data); }
  bool is_object() const { return std::holds_alternative<Object>(data); }

  const Array& array() const { return std::get<Array>(data); }
  Array& array() { return std::get<Array>(data); }
  const Object& object() const { return std::get<Object>(data); }
  Object& object() { return std::get<Object>(data); }

  std::string as_string(const std::string& fallback = "") const {
    return is_string() ? std::get<std::string>(data) : fallback;
  }
  double as_number(double fallback = 0.0) const {
    return is_number() ? std::get<double>(data) : fallback;
  }
  bool as_bool(bool fallback = false) const {
    return is_bool() ? std::get<bool>(data) : fallback;
  }

  const Value& at(const std::string& key) const {
    static const Value null_value;
    if (!is_object()) return null_value;
    const auto& obj = object();
    auto it = obj.find(key);
    return it == obj.end() ? null_value : it->second;
  }


};

inline void escape_into(const std::string& s, std::string& out) {
  static constexpr char kHex[] = "0123456789abcdef";
  const char* const data = s.data();
  const std::size_t len = s.size();
  std::size_t runStart = 0;
  for (std::size_t i = 0; i < len; ++i) {
    const unsigned char uc = static_cast<unsigned char>(data[i]);
    if (uc >= 0x20 && uc != '"' && uc != '\\') continue;
    if (i > runStart) out.append(data + runStart, i - runStart);
    switch (uc) {
      case '"':  out.append("\\\"", 2); break;
      case '\\': out.append("\\\\", 2); break;
      case '\b': out.append("\\b", 2); break;
      case '\f': out.append("\\f", 2); break;
      case '\n': out.append("\\n", 2); break;
      case '\r': out.append("\\r", 2); break;
      case '\t': out.append("\\t", 2); break;
      default: {
        char esc[6] = {'\\', 'u', '0', '0', kHex[(uc >> 4) & 0xF], kHex[uc & 0xF]};
        out.append(esc, 6);
        break;
      }
    }
    runStart = i + 1;
  }
  if (runStart < len) out.append(data + runStart, len - runStart);
}

inline std::string escape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  escape_into(s, out);
  return out;
}

inline void stringify_into(const Value& v, std::string& out);

inline void stringify_array_into(const Value::Array& arr, std::string& out) {
  out.push_back('[');
  for (std::size_t i = 0; i < arr.size(); ++i) {
    if (i) out.push_back(',');
    stringify_into(arr[i], out);
  }
  out.push_back(']');
}

inline void stringify_object_into(const Value::Object& obj, std::string& out) {
  out.push_back('{');
  bool first = true;
  for (const auto& [k, v] : obj) {
    if (!first) out.push_back(',');
    first = false;
    out.push_back('"');
    escape_into(k, out);
    out.append("\":", 2);
    stringify_into(v, out);
  }
  out.push_back('}');
}

inline void stringify_into(const Value& v, std::string& out) {
  if (v.is_null()) {
    out.append("null", 4);
    return;
  }
  if (v.is_bool()) {
    if (std::get<bool>(v.data)) out.append("true", 4);
    else out.append("false", 5);
    return;
  }
  if (v.is_number()) {
    format_double_into(std::get<double>(v.data), out);
    return;
  }
  if (v.is_string()) {
    out.push_back('"');
    escape_into(std::get<std::string>(v.data), out);
    out.push_back('"');
    return;
  }
  if (v.is_array()) {
    stringify_array_into(v.array(), out);
    return;
  }
  stringify_object_into(v.object(), out);
}

inline std::string stringify_array(const Value::Array& arr) {
  std::string out;
  out.reserve(arr.size() * 4 + 2);
  stringify_array_into(arr, out);
  return out;
}

inline std::string stringify_object(const Value::Object& obj) {
  std::string out;
  out.reserve(obj.size() * 24 + 2);
  stringify_object_into(obj, out);
  return out;
}

inline std::string stringify(const Value& v) {
  std::string out;
  if (v.is_array()) out.reserve(v.array().size() * 4 + 2);
  else if (v.is_object()) out.reserve(v.object().size() * 24 + 2);
  else if (v.is_string()) out.reserve(std::get<std::string>(v.data).size() + 2);
  stringify_into(v, out);
  return out;
}

class Parser {
public:
  explicit Parser(std::string s) : src(std::move(s)) {}

  Value parse() {
    skip_ws();
    Value v = parse_value();
    skip_ws();
    if (pos != src.size()) throw std::runtime_error("Unexpected trailing JSON");
    return v;
  }

private:
  std::string src;
  size_t pos = 0;

  void skip_ws() {
    while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
  }
  char peek() const { return pos < src.size() ? src[pos] : '\0'; }
  char get() {
    if (pos >= src.size()) throw std::runtime_error("Unexpected end of JSON");
    return src[pos++];
  }
  void expect(char c) {
    if (get() != c) throw std::runtime_error(std::string("Expected ") + c);
  }
  int hex_digit(char c) const {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    throw std::runtime_error("Invalid JSON unicode escape");
  }
  unsigned parse_hex4() {
    if (pos + 4 > src.size()) throw std::runtime_error("Truncated JSON unicode escape");
    unsigned code = 0;
    for (int i = 0; i < 4; ++i) code = (code << 4) | static_cast<unsigned>(hex_digit(src[pos++]));
    return code;
  }
  void append_utf8(std::string& out, unsigned code) const {
    if (code <= 0x7F) {
      out.push_back(static_cast<char>(code));
    } else if (code <= 0x7FF) {
      out.push_back(static_cast<char>(0xC0 | ((code >> 6) & 0x1F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code <= 0xFFFF) {
      out.push_back(static_cast<char>(0xE0 | ((code >> 12) & 0x0F)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code <= 0x10FFFF) {
      out.push_back(static_cast<char>(0xF0 | ((code >> 18) & 0x07)));
      out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      throw std::runtime_error("Invalid JSON unicode code point");
    }
  }
  bool consume(const std::string& s) {
    if (src.compare(pos, s.size(), s) == 0) {
      pos += s.size();
      return true;
    }
    return false;
  }
  Value parse_value() {
    skip_ws();
    char c = peek();
    if (c == '"') return parse_string();
    if (c == '{') return parse_object();
    if (c == '[') return parse_array();
    if (c == 't' && consume("true")) return Value(true);
    if (c == 'f' && consume("false")) return Value(false);
    if (c == 'n' && consume("null")) return Value(nullptr);
    return parse_number();
  }
  Value parse_string() {
    expect('"');
    std::string out;
    while (true) {
      char c = get();
      if (c == '"') break;
      if (c == '\\') {
        char e = get();
        switch (e) {
          case '"': out += '"'; break;
          case '\\': out += '\\'; break;
          case '/': out += '/'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'n': out += '\n'; break;
          case 'r': out += '\r'; break;
          case 't': out += '\t'; break;
          case 'u':
            append_utf8(out, parse_hex4());
            break;
          default: throw std::runtime_error("Invalid JSON escape");
        }
      } else {
        out += c;
      }
    }
    return out;
  }
  Value parse_number() {
    const char* start = src.c_str() + pos;
    char* end = nullptr;
    double n = std::strtod(start, &end);
    if (end == start) throw std::runtime_error("Expected JSON value");
    pos += static_cast<size_t>(end - start);
    return n;
  }
  Value parse_array() {
    expect('[');
    Value::Array arr;
    skip_ws();
    if (peek() == ']') { get(); return arr; }
    while (true) {
      arr.push_back(parse_value());
      skip_ws();
      char c = get();
      if (c == ']') break;
      if (c != ',') throw std::runtime_error("Expected comma in array");
    }
    return arr;
  }
  Value parse_object() {
    expect('{');
    Value::Object obj;
    skip_ws();
    if (peek() == '}') { get(); return obj; }
    while (true) {
      skip_ws();
      std::string key = parse_string().as_string();
      skip_ws();
      expect(':');
      obj[key] = parse_value();
      skip_ws();
      char c = get();
      if (c == '}') break;
      if (c != ',') throw std::runtime_error("Expected comma in object");
    }
    return obj;
  }
};

inline Value parse(const std::string& s) {
  return Parser(s).parse();
}

inline Value::Array numbers(const std::vector<double>& xs) {
  Value::Array arr;
  arr.reserve(xs.size());
  for (double x : xs) arr.emplace_back(x);
  return arr;
}

inline std::vector<double> to_numbers(const Value& v) {
  std::vector<double> out;
  if (!v.is_array()) return out;
  out.reserve(v.array().size());
  for (const auto& item : v.array()) out.push_back(item.as_number());
  return out;
}

// The string counterparts of the two above. Added when mergeBatch entries
// started carrying a set of contributing sequence ids instead of one, which put
// the same hand-rolled push_back loop in the RE serialiser, the PE dispatch
// ledger and the PE trigger envelope.
inline Value::Array strings(const std::vector<std::string>& xs) {
  Value::Array arr;
  arr.reserve(xs.size());
  for (const auto& x : xs) arr.emplace_back(x);
  return arr;
}

inline std::vector<std::string> to_strings(const Value& v) {
  std::vector<std::string> out;
  if (!v.is_array()) return out;
  out.reserve(v.array().size());
  for (const auto& item : v.array()) if (item.is_string()) out.push_back(item.as_string());
  return out;
}

} // namespace reality::json
