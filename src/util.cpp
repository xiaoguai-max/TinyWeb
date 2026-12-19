#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>

namespace tinyweb {
namespace {

bool is_ows(char ch) {
  return ch == ' ' || ch == '\t';
}

int hex_value(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  return -1;
}

std::size_t utf8_sequence_length(std::string_view value, std::size_t offset) {
  const auto first = static_cast<unsigned char>(value[offset]);
  std::size_t length = 0;
  std::uint32_t codepoint = 0;

  if (first < 0x80) return 1;
  if ((first & 0xE0) == 0xC0) {
    length = 2;
    codepoint = first & 0x1Fu;
  } else if ((first & 0xF0) == 0xE0) {
    length = 3;
    codepoint = first & 0x0Fu;
  } else if ((first & 0xF8) == 0xF0) {
    length = 4;
    codepoint = first & 0x07u;
  } else {
    return 0;
  }

  if (offset + length > value.size()) return 0;
  for (std::size_t i = 1; i < length; ++i) {
    const auto next = static_cast<unsigned char>(value[offset + i]);
    if ((next & 0xC0) != 0x80) return 0;
    codepoint = (codepoint << 6) | (next & 0x3Fu);
  }

  if (length == 2 && codepoint < 0x80) return 0;
  if (length == 3 && codepoint < 0x800) return 0;
  if (length == 4 && codepoint < 0x10000) return 0;
  if (codepoint > 0x10FFFF) return 0;
  if (codepoint >= 0xD800 && codepoint <= 0xDFFF) return 0;
  return length;
}

}  // namespace

std::string trim(std::string_view value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end) {
    const char ch = value[begin];
    if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\f' && ch != '\v') {
      break;
    }
    ++begin;
  }
  while (end > begin) {
    const char ch = value[end - 1];
    if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\f' && ch != '\v') {
      break;
    }
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::string to_lower_ascii(std::string_view value) {
  std::string result(value);
  for (char& ch : result) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return result;
}

bool iequals_ascii(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) return false;
  for (std::size_t i = 0; i < left.size(); ++i) {
    char a = left[i];
    char b = right[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

bool starts_with(std::string_view value, std::string_view prefix) {
  return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

bool ends_with(std::string_view value, std::string_view suffix) {
  return value.size() >= suffix.size() &&
         value.substr(value.size() - suffix.size()) == suffix;
}

bool parse_parameterized(std::string_view input,
                         std::string& value,
                         std::vector<HeaderParameter>& parameters) {
  value.clear();
  parameters.clear();

  std::size_t pos = 0;
  const std::size_t size = input.size();
  auto skip_ows = [&]() {
    while (pos < size && is_ows(input[pos])) ++pos;
  };

  skip_ows();
  const std::size_t value_begin = pos;
  while (pos < size && input[pos] != ';') ++pos;
  value = trim(input.substr(value_begin, pos - value_begin));
  if (value.empty()) return false;

  while (pos < size) {
    // Skip whitespace and semicolons between parameters.
    while (pos < size && (is_ows(input[pos]) || input[pos] == ';')) ++pos;
    if (pos >= size) break;

    const std::size_t name_begin = pos;
    while (pos < size && input[pos] != '=' && input[pos] != ';' && !is_ows(input[pos])) ++pos;
    std::string name = to_lower_ascii(trim(input.substr(name_begin, pos - name_begin)));
    if (name.empty()) return false;

    skip_ows();
    if (pos >= size || input[pos] != '=') return false;
    ++pos;
    skip_ows();
    if (pos >= size) return false;

    std::string parameter_value;
    if (input[pos] == '"') {
      ++pos;
      bool closed = false;
      while (pos < size) {
        char ch = input[pos++];
        if (ch == '\\') {
          if (pos >= size) return false;
          parameter_value.push_back(input[pos++]);
        } else if (ch == '"') {
          closed = true;
          break;
        } else {
          parameter_value.push_back(ch);
        }
      }
      if (!closed) return false;
      skip_ows();
      if (pos < size && input[pos] != ';') return false;
    } else {
      const std::size_t parameter_begin = pos;
      while (pos < size && input[pos] != ';') ++pos;
      parameter_value = trim(input.substr(parameter_begin, pos - parameter_begin));
    }
    parameters.push_back(HeaderParameter{std::move(name), std::move(parameter_value)});
  }
  return true;
}

std::string percent_encode(std::string_view value) {
  static const char* kHex = "0123456789ABCDEF";
  std::string result;
  result.reserve(value.size() * 3);
  for (const char raw : value) {
    const auto ch = static_cast<unsigned char>(raw);
    const bool unreserved =
        (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_' || ch == '~';
    if (unreserved) {
      result.push_back(raw);
    } else {
      result.push_back('%');
      result.push_back(kHex[ch >> 4]);
      result.push_back(kHex[ch & 0x0F]);
    }
  }
  return result;
}

bool percent_decode(std::string_view value, std::string& decoded) {
  decoded.clear();
  decoded.reserve(value.size());
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] != '%') {
      decoded.push_back(value[i]);
      continue;
    }
    if (i + 2 >= value.size()) return false;
    const int high = hex_value(value[i + 1]);
    const int low = hex_value(value[i + 2]);
    if (high < 0 || low < 0) return false;
    decoded.push_back(static_cast<char>((high << 4) | low));
    i += 2;
  }
  return true;
}

bool parse_u64(std::string_view value, std::uint64_t& parsed) {
  if (value.empty()) return false;
  std::uint64_t result = 0;
  for (const char ch : value) {
    if (ch < '0' || ch > '9') return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
    if (result > (UINT64_MAX - digit) / 10) return false;
    result = result * 10 + digit;
  }
  parsed = result;
  return true;
}

bool is_valid_utf8(std::string_view value) {
  std::size_t offset = 0;
  while (offset < value.size()) {
    const std::size_t length = utf8_sequence_length(value, offset);
    if (length == 0) return false;
    offset += length;
  }
  return true;
}

std::string json_escape(std::string_view value) {
  static const char* kHex = "0123456789abcdef";
  std::string result;
  result.reserve(value.size() + 8);
  std::size_t offset = 0;
  while (offset < value.size()) {
    const auto ch = static_cast<unsigned char>(value[offset]);
    if (ch < 0x80) {
      switch (ch) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\b': result += "\\b"; break;
        case '\f': result += "\\f"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
          if (ch < 0x20) {
            result += "\\u00";
            result.push_back(kHex[ch >> 4]);
            result.push_back(kHex[ch & 0x0F]);
          } else {
            result.push_back(static_cast<char>(ch));
          }
          break;
      }
      ++offset;
      continue;
    }

    const std::size_t length = utf8_sequence_length(value, offset);
    if (length == 0) {
      result += "\xEF\xBF\xBD";
      ++offset;
    } else {
      result.append(value.substr(offset, length));
      offset += length;
    }
  }
  return result;
}

std::string ascii_fallback_filename(std::string_view value) {
  std::string fallback;
  fallback.reserve(value.size());
  const std::size_t limit = std::min<std::size_t>(value.size(), 150);
  for (std::size_t i = 0; i < limit; ++i) {
    const auto ch = static_cast<unsigned char>(value[i]);
    if (ch >= 0x20 && ch <= 0x7E && ch != '"' && ch != '\\') {
      fallback.push_back(static_cast<char>(ch));
    } else {
      fallback.push_back('_');
    }
  }
  if (fallback.empty()) fallback = "download";
  return fallback;
}

std::string http_date_now() {
  static std::mutex clock_mutex;
  std::lock_guard<std::mutex> lock(clock_mutex);
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
  const std::tm* utc = std::gmtime(&now);
  if (utc == nullptr) return "Thu, 01 Jan 1970 00:00:00 GMT";
  tm = *utc;
  char buffer[64];
  std::strftime(buffer, sizeof(buffer), "%a, %d %b %Y %H:%M:%S GMT", &tm);
  return std::string(buffer);
}

bool is_http_token_char(char ch) {
  const auto byte = static_cast<unsigned char>(ch);
  if (byte <= 0x20 || byte >= 0x7F) return false;
  switch (ch) {
    case '(': case ')': case '<': case '>': case '@': case ',':
    case ';': case ':': case '\\': case '"': case '/': case '[':
    case ']': case '?': case '=': case '{': case '}':
      return false;
    default:
      return true;
  }
}

}  // namespace tinyweb
