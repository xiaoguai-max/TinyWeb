#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace tinyweb::net {

// A native socket handle: int on POSIX, SOCKET on Windows. Exposed as an
// integer so platform headers do not leak into the rest of the code base.
using SocketHandle = std::intptr_t;
inline constexpr SocketHandle kInvalidSocket = -1;

bool startup(std::string& error);
void cleanup();

SocketHandle create_listener(const std::string& bind_address,
                             std::uint16_t port,
                             std::string& error);

enum class AcceptStatus {
  Accepted,
  Timeout,
  Interrupted,
  Error,
};

AcceptStatus accept(SocketHandle listener,
                    int wait_ms,
                    SocketHandle& client,
                    std::string& peer,
                    std::string& error);

void close(SocketHandle socket);
// Half-closes the connection, briefly drains unread request bytes so the peer
// can receive an error response without a TCP reset, then closes it.
void graceful_close(SocketHandle socket,
                    int max_wait_ms,
                    std::size_t max_drain_bytes);
void configure_client(SocketHandle socket, int timeout_ms);

enum class ReadStatus {
  Data,
  Timeout,
  Closed,
  Error,
};

ReadStatus read(SocketHandle socket,
                char* buffer,
                std::size_t capacity,
                std::size_t& received);

enum class SendStatus {
  Ok,
  Closed,
  Error,
};

SendStatus send_all(SocketHandle socket, const char* data, std::size_t size);

}  // namespace tinyweb::net
