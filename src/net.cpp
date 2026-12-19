#include "net.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <arpa/inet.h>
#endif

namespace tinyweb::net {
namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
using SockLen = int;

NativeSocket native(SocketHandle handle) {
  return static_cast<NativeSocket>(handle);
}

int last_error() {
  return WSAGetLastError();
}

constexpr int kInterrupted = WSAEINTR;
constexpr int kWouldBlock = WSAEWOULDBLOCK;
constexpr int kTimedOut = WSAETIMEDOUT;
constexpr int kConnectionReset = WSAECONNRESET;
constexpr int kConnectionAborted = WSAECONNABORTED;
constexpr int kAddrInUse = WSAEADDRINUSE;
constexpr int kAcces = WSAEACCES;
constexpr NativeSocket kInvalidNativeSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
using SockLen = socklen_t;

NativeSocket native(SocketHandle handle) {
  return static_cast<NativeSocket>(handle);
}

int last_error() {
  return errno;
}

constexpr int kInterrupted = EINTR;
constexpr int kWouldBlock = EAGAIN;
constexpr int kTimedOut = ETIMEDOUT;
constexpr int kConnectionReset = ECONNRESET;
constexpr int kConnectionAborted = ECONNABORTED;
constexpr int kAddrInUse = EADDRINUSE;
constexpr int kAcces = EACCES;
constexpr NativeSocket kInvalidNativeSocket = -1;
#endif

std::string error_text(int code) {
#ifdef _WIN32
  return "Winsock error " + std::to_string(code);
#else
  return std::strerror(code);
#endif
}

void set_option(SocketHandle socket,
                int level,
                int option,
                const void* value,
                SockLen length) {
  ::setsockopt(native(socket), level, option,
               reinterpret_cast<const char*>(value), length);
}

}  // namespace

bool startup(std::string& error) {
#ifdef _WIN32
  WSADATA data{};
  const int result = WSAStartup(MAKEWORD(2, 2), &data);
  if (result != 0) {
    error = "WSAStartup failed: " + error_text(result);
    return false;
  }
#else
  (void)error;
#endif
  return true;
}

void cleanup() {
#ifdef _WIN32
  WSACleanup();
#endif
}

SocketHandle create_listener(const std::string& bind_address,
                             std::uint16_t port,
                             std::string& error) {
  std::string host = bind_address.empty() ? "0.0.0.0" : bind_address;
  if (host == "*" || host == "localhost") {
    host = (host == "*") ? "0.0.0.0" : "127.0.0.1";
  }

  in_addr address{};
  if (inet_pton(AF_INET, host.c_str(), &address) != 1) {
    error = "invalid IPv4 bind address: " + host;
    return kInvalidSocket;
  }

  NativeSocket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket == kInvalidNativeSocket) {
    error = "socket() failed: " + error_text(last_error());
    return kInvalidSocket;
  }

  const int reuse = 1;
  set_option(static_cast<SocketHandle>(socket), SOL_SOCKET, SO_REUSEADDR,
             &reuse, sizeof(reuse));
#ifdef _WIN32
  const BOOL exclusive = TRUE;
  set_option(static_cast<SocketHandle>(socket), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
             &exclusive, sizeof(exclusive));
#endif

  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(port);
  endpoint.sin_addr = address;
  if (::bind(socket, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) != 0) {
    const int code = last_error();
    if (code == kAddrInUse) {
      error = "address already in use: " + host + ":" + std::to_string(port);
    } else if (code == kAcces) {
      error = "permission denied binding " + host + ":" + std::to_string(port) +
              " (ports below 1024 usually require root or CAP_NET_BIND_SERVICE)";
    } else {
      error = "bind() failed: " + error_text(code);
    }
    close(static_cast<SocketHandle>(socket));
    return kInvalidSocket;
  }

  if (::listen(socket, SOMAXCONN) != 0) {
    error = "listen() failed: " + error_text(last_error());
    close(static_cast<SocketHandle>(socket));
    return kInvalidSocket;
  }
  return static_cast<SocketHandle>(socket);
}

AcceptStatus accept(SocketHandle listener,
                    int wait_ms,
                    SocketHandle& client,
                    std::string& peer,
                    std::string& error) {
  client = kInvalidSocket;
  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(native(listener), &read_set);

  timeval timeout{};
  timeout.tv_sec = wait_ms / 1000;
  timeout.tv_usec = (wait_ms % 1000) * 1000;

  const int ready = ::select(static_cast<int>(listener) + 1, &read_set, nullptr,
                             nullptr, &timeout);
  if (ready < 0) {
    const int code = last_error();
    if (code == kInterrupted) return AcceptStatus::Interrupted;
    error = "select() failed: " + error_text(code);
    return AcceptStatus::Error;
  }
  if (ready == 0) return AcceptStatus::Timeout;

  sockaddr_in endpoint{};
  SockLen length = static_cast<SockLen>(sizeof(endpoint));
  const NativeSocket accepted =
      ::accept(native(listener), reinterpret_cast<sockaddr*>(&endpoint), &length);
  if (accepted == kInvalidNativeSocket) {
    const int code = last_error();
    if (code == kInterrupted) return AcceptStatus::Interrupted;
    error = "accept() failed: " + error_text(code);
    return AcceptStatus::Error;
  }

  char text[INET_ADDRSTRLEN] = {};
  if (inet_ntop(AF_INET, &endpoint.sin_addr, text, sizeof(text)) == nullptr) {
    std::strcpy(text, "unknown");
  }
  peer = std::string(text) + ":" + std::to_string(ntohs(endpoint.sin_port));
  client = static_cast<SocketHandle>(accepted);
  return AcceptStatus::Accepted;
}

void close(SocketHandle socket) {
  if (socket == kInvalidSocket) return;
#ifdef _WIN32
  ::closesocket(native(socket));
#else
  ::close(native(socket));
#endif
}

void graceful_close(SocketHandle socket,
                    int max_wait_ms,
                    std::size_t max_drain_bytes) {
  if (socket == kInvalidSocket) return;
  const NativeSocket handle = native(socket);
#ifdef _WIN32
  ::shutdown(handle, SD_SEND);
#else
  ::shutdown(handle, SHUT_WR);
#endif

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
  std::size_t drained = 0;
  char scratch[16384];
  while (drained < max_drain_bytes) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    timeval timeout{};
    timeout.tv_sec = static_cast<long>(remaining_ms / 1000);
    timeout.tv_usec = static_cast<long>((remaining_ms % 1000) * 1000);

    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(handle, &read_set);
#ifdef _WIN32
    const int nfds = 0;
#else
    const int nfds = static_cast<int>(handle) + 1;
#endif
    const int ready = ::select(nfds, &read_set, nullptr, nullptr, &timeout);
    if (ready == 0) break;
    if (ready < 0) {
      if (last_error() == kInterrupted) continue;
      break;
    }

    const std::size_t want =
        std::min(sizeof(scratch), max_drain_bytes - drained);
    const auto received = ::recv(handle, scratch, static_cast<int>(want), 0);
    if (received > 0) {
      drained += static_cast<std::size_t>(received);
      continue;
    }
    if (received == 0) break;
    if (last_error() == kInterrupted) continue;
    break;
  }
  close(socket);
}

void configure_client(SocketHandle socket, int timeout_ms) {
  const int no_delay = 1;
  set_option(socket, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));

#ifdef _WIN32
  const DWORD timeout = static_cast<DWORD>(timeout_ms);
  set_option(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  set_option(socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#else
  timeval timeout{};
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = (timeout_ms % 1000) * 1000;
  set_option(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  set_option(socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
}

ReadStatus read(SocketHandle socket,
                char* buffer,
                std::size_t capacity,
                std::size_t& received) {
  received = 0;
  if (capacity == 0) return ReadStatus::Data;

  for (;;) {
    const int length = static_cast<int>(std::min<std::size_t>(capacity, INT_MAX));
    const auto result = ::recv(native(socket), buffer, length, 0);
    if (result > 0) {
      received = static_cast<std::size_t>(result);
      return ReadStatus::Data;
    }
    if (result == 0) return ReadStatus::Closed;

    const int code = last_error();
    if (code == kInterrupted) continue;
    if (code == kWouldBlock || code == kTimedOut) return ReadStatus::Timeout;
    if (code == kConnectionReset || code == kConnectionAborted) {
      return ReadStatus::Closed;
    }
    return ReadStatus::Error;
  }
}

SendStatus send_all(SocketHandle socket, const char* data, std::size_t size) {
  std::size_t sent = 0;
  while (sent < size) {
    const int length =
        static_cast<int>(std::min<std::size_t>(size - sent, static_cast<std::size_t>(INT_MAX)));
#ifdef _WIN32
    const int flags = 0;
#else
    const int flags = MSG_NOSIGNAL;
#endif
    const auto result = ::send(native(socket), data + sent, length, flags);
    if (result > 0) {
      sent += static_cast<std::size_t>(result);
      continue;
    }
    if (result == 0) return SendStatus::Closed;

    const int code = last_error();
    if (code == kInterrupted) continue;
    if (code == kConnectionReset || code == kConnectionAborted) return SendStatus::Closed;
#ifndef _WIN32
    if (code == EPIPE) return SendStatus::Closed;
#endif
    return SendStatus::Error;
  }
  return SendStatus::Ok;
}

}  // namespace tinyweb::net
