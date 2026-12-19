#include "http.hpp"

#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace tinyweb::http {
namespace {

constexpr std::size_t kMaxHeadBytes = 16 * 1024;
constexpr std::size_t kMaxRequestLineBytes = 8 * 1024;
constexpr std::size_t kMaxHeaderCount = 100;
constexpr auto kHeadDeadline = std::chrono::seconds(10);

bool valid_header_value(std::string_view value) {
  for (const char raw : value) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch == '\t') continue;
    if (ch < 0x20 || ch == 0x7F) return false;
  }
  return true;
}

bool valid_request_target(std::string_view target) {
  if (target.empty() || target[0] != '/') return false;
  for (const char raw : target) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch <= 0x20 || ch >= 0x7F) return false;
  }
  return true;
}

}  // namespace

std::string Request::header(std::string_view name) const {
  const std::string lowered = to_lower_ascii(name);
  for (const Header& item : headers) {
    if (item.name == lowered) return item.value;
  }
  return {};
}

bool Request::has_header(std::string_view name) const {
  const std::string lowered = to_lower_ascii(name);
  for (const Header& item : headers) {
    if (item.name == lowered) return true;
  }
  return false;
}

ConnectionReader::ConnectionReader(net::SocketHandle socket) : socket_(socket) {}

std::size_t ConnectionReader::buffered() const {
  return buffer_.size() - offset_;
}

const char* ConnectionReader::data() const {
  return buffer_.data() + offset_;
}

void ConnectionReader::consume(std::size_t count) {
  offset_ += count;
  if (offset_ >= buffer_.size()) {
    buffer_.clear();
    offset_ = 0;
  } else if (offset_ >= 64 * 1024 && offset_ * 2 >= buffer_.size()) {
    buffer_.erase(0, offset_);
    offset_ = 0;
  }
}

HeadStatus ConnectionReader::read_head(std::string& head) {
  const auto deadline = std::chrono::steady_clock::now() + kHeadDeadline;

  for (;;) {
    // RFC 7230 allows a few empty lines before a request-line. Skipping them
    // also avoids confusing clients that append an extra CRLF after a POST.
    while (buffered() >= 2 && data()[0] == '\r' && data()[1] == '\n') {
      consume(2);
    }

    const std::string_view view(data(), buffered());
    const std::size_t end = view.find("\r\n\r\n");
    if (end != std::string_view::npos) {
      if (end > kMaxHeadBytes) return HeadStatus::TooLarge;
      head.assign(view.data(), end);
      consume(end + 4);
      return HeadStatus::Ok;
    }
    if (view.size() > kMaxHeadBytes) return HeadStatus::TooLarge;

    if (std::chrono::steady_clock::now() >= deadline) return HeadStatus::Timeout;

    char scratch[4096];
    std::size_t received = 0;
    const net::ReadStatus status =
        net::read(socket_, scratch, sizeof(scratch), received);
    if (status == net::ReadStatus::Data) {
      buffer_.append(scratch, received);
      continue;
    }
    if (status == net::ReadStatus::Timeout) return HeadStatus::Timeout;
    if (status == net::ReadStatus::Closed) return HeadStatus::Closed;
    return HeadStatus::Error;
  }
}

net::ReadStatus ConnectionReader::read_body(char* buffer,
                                            std::size_t capacity,
                                            std::size_t& got) {
  got = 0;
  if (capacity == 0) return net::ReadStatus::Data;

  if (buffered() > 0) {
    const std::size_t count = std::min(capacity, buffered());
    std::copy_n(data(), count, buffer);
    consume(count);
    got = count;
    return net::ReadStatus::Data;
  }
  return net::read(socket_, buffer, capacity, got);
}

int parse_request(std::string_view head, Request& request) {
  request = Request{};

  const std::size_t request_line_end = head.find("\r\n");
  const std::string_view request_line =
      request_line_end == std::string_view::npos ? head : head.substr(0, request_line_end);
  if (request_line.empty() || request_line.size() > kMaxRequestLineBytes) return 400;

  const std::size_t first_space = request_line.find(' ');
  if (first_space == std::string_view::npos) return 400;
  const std::size_t second_space = request_line.find(' ', first_space + 1);
  if (second_space == std::string_view::npos) return 400;
  if (request_line.find(' ', second_space + 1) != std::string_view::npos) return 400;

  const std::string_view method = request_line.substr(0, first_space);
  const std::string_view target =
      request_line.substr(first_space + 1, second_space - first_space - 1);
  const std::string_view version = request_line.substr(second_space + 1);
  if (method.empty() || target.empty() || version.empty()) return 400;
  for (const char ch : method) {
    if (!is_http_token_char(ch)) return 400;
  }
  if (!valid_request_target(target)) return 400;
  if (version != "HTTP/1.1" && version != "HTTP/1.0") {
    if (starts_with(version, "HTTP/")) return 505;
    return 400;
  }

  request.method.assign(method);
  request.target.assign(target);
  request.version.assign(version);
  const std::size_t query_pos = target.find('?');
  if (query_pos == std::string_view::npos) {
    request.path.assign(target);
  } else {
    request.path.assign(target.substr(0, query_pos));
    request.query.assign(target.substr(query_pos + 1));
  }
  request.keep_alive = (version == "HTTP/1.1");

  std::size_t pos = request_line_end == std::string_view::npos ? head.size() : request_line_end + 2;
  while (pos < head.size()) {
    const std::size_t line_end = head.find("\r\n", pos);
    const std::string_view line = line_end == std::string_view::npos
                                      ? head.substr(pos)
                                      : head.substr(pos, line_end - pos);
    if (line.empty()) return 400;
    if (line[0] == ' ' || line[0] == '\t') return 400;  // obsolete line folding

    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) return 400;
    const std::string_view name = line.substr(0, colon);
    for (const char ch : name) {
      if (!is_http_token_char(ch)) return 400;
    }
    const std::string value = trim(line.substr(colon + 1));
    if (!valid_header_value(value)) return 400;

    request.headers.push_back(Header{to_lower_ascii(name), value});
    if (request.headers.size() > kMaxHeaderCount) return 431;
    if (line_end == std::string_view::npos) break;
    pos = line_end + 2;
  }

  bool has_transfer_encoding = false;
  bool has_close = false;
  bool has_keep_alive = false;
  bool expect_ok = true;
  for (const Header& item : request.headers) {
    if (item.name == "content-length") {
      std::uint64_t length = 0;
      if (!parse_u64(item.value, length)) return 400;
      if (request.has_content_length && request.content_length != length) return 400;
      request.content_length = length;
      request.has_content_length = true;
    } else if (item.name == "transfer-encoding") {
      has_transfer_encoding = true;
    } else if (item.name == "expect") {
      request.has_expect = true;
      if (!iequals_ascii(item.value, "100-continue")) expect_ok = false;
    } else if (item.name == "connection") {
      std::size_t token_begin = 0;
      while (token_begin <= item.value.size()) {
        const std::size_t comma = item.value.find(',', token_begin);
        const std::string token = to_lower_ascii(trim(std::string_view(item.value).substr(
            token_begin, comma == std::string::npos ? std::string::npos : comma - token_begin)));
        if (token == "close") has_close = true;
        if (token == "keep-alive") has_keep_alive = true;
        if (comma == std::string::npos) break;
        token_begin = comma + 1;
      }
    }
  }

  if (has_transfer_encoding && request.has_content_length) return 400;
  if (has_transfer_encoding) return 501;
  request.expect_continue = request.has_expect && expect_ok;

  if (has_close) {
    request.keep_alive = false;
  } else if (version == "HTTP/1.0") {
    request.keep_alive = has_keep_alive;
  }
  return 0;
}

const char* reason_phrase(int status) {
  switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 417: return "Expectation Failed";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "OK";
  }
}

std::string make_head(int status,
                      const std::string& content_type,
                      std::uint64_t content_length,
                      bool keep_alive,
                      const std::vector<Header>& extra_headers) {
  std::string head;
  head.reserve(256 + extra_headers.size() * 64);
  head += "HTTP/1.1 ";
  head += std::to_string(status);
  head += ' ';
  head += reason_phrase(status);
  head += "\r\nDate: ";
  head += http_date_now();
  head += "\r\nServer: TinyWeb/1.0\r\nX-Content-Type-Options: nosniff\r\n";
  if (!content_type.empty()) {
    head += "Content-Type: ";
    head += content_type;
    head += "\r\n";
  }
  head += "Content-Length: ";
  head += std::to_string(content_length);
  head += "\r\nConnection: ";
  head += keep_alive ? "keep-alive" : "close";
  head += "\r\n";
  for (const Header& extra : extra_headers) {
    head += extra.name;
    head += ": ";
    head += extra.value;
    head += "\r\n";
  }
  head += "\r\n";
  return head;
}

net::SendStatus send_response(net::SocketHandle socket,
                              int status,
                              const std::string& content_type,
                              std::string_view body,
                              bool keep_alive,
                              bool send_body,
                              const std::vector<Header>& extra_headers) {
  const std::string head =
      make_head(status, content_type, body.size(), keep_alive, extra_headers);
  net::SendStatus result = net::send_all(socket, head.data(), head.size());
  if (result != net::SendStatus::Ok) return result;
  if (!send_body || body.empty()) return net::SendStatus::Ok;
  return net::send_all(socket, body.data(), body.size());
}

}  // namespace tinyweb::http
