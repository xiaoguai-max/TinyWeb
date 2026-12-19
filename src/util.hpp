#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tinyweb {

struct HeaderParameter {
  std::string name;
  std::string value;
};

std::string trim(std::string_view value);
std::string to_lower_ascii(std::string_view value);
bool iequals_ascii(std::string_view left, std::string_view right);
bool starts_with(std::string_view value, std::string_view prefix);
bool ends_with(std::string_view value, std::string_view suffix);

// Parses "main-value; key=value; key2=\"quoted value\"".
// Parameter names are lower-cased; quoted values are unescaped.
bool parse_parameterized(std::string_view input,
                         std::string& value,
                         std::vector<HeaderParameter>& parameters);

// RFC 3986 percent-encoding. Only unreserved characters pass through.
std::string percent_encode(std::string_view value);
// Decodes %XX sequences. A '+' is kept as a literal plus.
bool percent_decode(std::string_view value, std::string& decoded);

bool parse_u64(std::string_view value, std::uint64_t& parsed);

bool is_valid_utf8(std::string_view value);
// Escapes a string for use inside JSON double quotes (quotes are not added).
std::string json_escape(std::string_view value);
// Produces a conservative ASCII-only filename for Content-Disposition.
std::string ascii_fallback_filename(std::string_view value);

// Thread-safe IMF-fixdate for the HTTP Date header.
std::string http_date_now();

bool is_http_token_char(char ch);

}  // namespace tinyweb
