#pragma once

#include "http.hpp"
#include "multipart.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tinyweb {

struct ServerOptions {
  std::string bind_address = "0.0.0.0";
  std::uint16_t port = 8080;
  std::filesystem::path root = "uploads";
  std::size_t threads = 0;  // 0 selects a value from the CPU count
  std::uint64_t max_upload_bytes = 512ull * 1024ull * 1024ull;
};

class FileServer {
 public:
  explicit FileServer(ServerOptions options);
  ~FileServer();

  FileServer(const FileServer&) = delete;
  FileServer& operator=(const FileServer&) = delete;

  bool initialize(std::string& error);
  // Blocks until stop_requested becomes true. Returns 0 on a normal shutdown,
  // 1 if accepting connections failed.
  int run(const std::atomic<bool>& stop_requested);

  const std::filesystem::path& root() const { return root_; }
  std::size_t client_threads() const { return threads_; }

 private:
  void handle_connection(net::SocketHandle client, std::string peer);
  bool commit_uploads(const std::vector<multipart::UploadedFile>& files,
                      std::vector<std::pair<std::string, std::uint64_t>>& committed,
                      std::string& error);
  std::string next_temp_prefix();

  ServerOptions options_;
  std::filesystem::path root_;
  std::filesystem::path temp_dir_;
  std::size_t threads_ = 4;
  net::SocketHandle listener_ = net::kInvalidSocket;
  bool net_started_ = false;
  const std::atomic<bool>* stop_requested_ = nullptr;
  std::mutex commit_mutex_;
  std::atomic<std::uint64_t> temp_counter_{0};
};

}  // namespace tinyweb
