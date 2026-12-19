#pragma once

#include "net.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tinyweb::http {

struct Header {
  std::string name;
  std::string value;
};

struct Request {
  std::string method;
  std::string target;
  std::string path;
  std::string query;
  std::string version;
  std::vector<Header> headers;
  std::uint64_t content_length = 0;
  bool has_content_length = false;
  bool keep_alive = true;
  bool has_expect = false;
  bool expect_continue = false;

  // Header names are stored lower-case. The lookup name is case-insensitive.
  std::string header(std::string_view name) const;
  bool has_header(std::string_view name) const;
};

enum class HeadStatus {
  Ok,
  Closed,
  Timeout,
  TooLarge,
  Error,
};

// Buffers bytes read from a connection. Body bytes that arrive together with
// the request headers stay buffered and are returned by read_body().
class ConnectionReader {
 public:
  explicit ConnectionReader(net::SocketHandle socket);

  HeadStatus read_head(std::string& head);
  net::ReadStatus read_body(char* buffer, std::size_t capacity, std::size_t& got);

 private:
  std::size_t buffered() const;
  const char* data() const;
  void consume(std::size_t count);

  net::SocketHandle socket_;
  std::string buffer_;
  std::size_t offset_ = 0;
};

// Returns 0 on success, otherwise the HTTP status code to send back.
int parse_request(std::string_view head, Request& request);

const char* reason_phrase(int status);

std::string make_head(int status,
                      const std::string& content_type,
                      std::uint64_t content_length,
                      bool keep_alive,
                      const std::vector<Header>& extra_headers = {});

net::SendStatus send_response(net::SocketHandle socket,
                              int status,
                              const std::string& content_type,
                              std::string_view body,
                              bool keep_alive,
                              bool send_body,
                              const std::vector<Header>& extra_headers = {});

}  // namespace tinyweb::http
