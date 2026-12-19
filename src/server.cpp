#include "server.hpp"

#include "util.hpp"
#include "web_assets.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace tinyweb {
namespace {

constexpr int kClientTimeoutMs = 15000;
constexpr std::size_t kIoChunkBytes = 64 * 1024;
constexpr std::uint64_t kMultipartOverheadAllowance = 1024 * 1024;
constexpr std::size_t kMaxRequestsPerConnection = 1000;
constexpr const char* kJsonContentType = "application/json; charset=utf-8";
constexpr const char* kFilesPrefix = "/files/";

std::mutex g_log_mutex;

std::string local_timestamp() {
  const std::time_t now = std::time(nullptr);
  const std::tm* local = std::localtime(&now);
  if (local == nullptr) return "1970-01-01 00:00:00";
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", local);
  return std::string(buffer);
}

void write_log(const std::string& text) {
  std::lock_guard<std::mutex> lock(g_log_mutex);
  std::cout << local_timestamp() << "  " << text << std::endl;
}

void write_info(const std::string& text) {
  write_log("[info] " + text);
}

std::string sanitize_for_log(std::string text, std::size_t limit = 300) {
  for (char& ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte < 0x20 || byte == 0x7F) ch = '?';
  }
  if (text.size() > limit) {
    text.resize(limit);
    text += "...";
  }
  return text;
}

std::string json_error_body(const std::string& message) {
  return "{\"error\":\"" + json_escape(message) + "\"}\n";
}

struct AccessRecord {
  AccessRecord(std::string peer_value,
               std::string method_value,
               std::string target_value,
               std::chrono::steady_clock::time_point started_value)
      : peer(std::move(peer_value)),
        method(std::move(method_value)),
        target(std::move(target_value)),
        started(started_value) {}

  ~AccessRecord() {
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    std::string line = peer + "  " + method + " " + sanitize_for_log(target) +
                       "  ->  " + std::to_string(status) + "  " +
                       std::to_string(bytes) + " B  " + std::to_string(elapsed_ms) +
                       " ms";
    write_log(line);
  }

  std::string peer;
  std::string method;
  std::string target;
  std::chrono::steady_clock::time_point started;
  int status = 0;
  std::uint64_t bytes = 0;
};

class ThreadPool {
 public:
  ThreadPool(std::size_t workers, std::size_t max_queue) : max_queue_(max_queue) {
    workers_.reserve(workers);
    for (std::size_t i = 0; i < workers; ++i) {
      workers_.emplace_back([this]() { worker_loop(); });
    }
  }

  ~ThreadPool() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    work_available_.notify_all();
    for (std::thread& worker : workers_) {
      if (worker.joinable()) worker.join();
    }
  }

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  bool submit(std::function<void()> task) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_ || queue_.size() >= max_queue_) return false;
      queue_.push_back(std::move(task));
    }
    work_available_.notify_one();
    return true;
  }

 private:
  void worker_loop() {
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        work_available_.wait(lock,
                             [this]() { return stopping_ || !queue_.empty(); });
        if (stopping_ && queue_.empty()) return;
        task = std::move(queue_.front());
        queue_.pop_front();
      }
      try {
        task();
      } catch (const std::exception& error) {
        write_info(std::string("worker exception: ") + error.what());
      } catch (...) {
        write_info("worker exception: unknown");
      }
    }
  }

  std::mutex mutex_;
  std::condition_variable work_available_;
  std::deque<std::function<void()>> queue_;
  std::vector<std::thread> workers_;
  std::size_t max_queue_;
  bool stopping_ = false;
};

std::int64_t file_time_seconds(std::filesystem::file_time_type time) {
  using namespace std::chrono;
  const auto system_time = time_point_cast<system_clock::duration>(
      time - std::filesystem::file_time_type::clock::now() + system_clock::now());
  return duration_cast<seconds>(system_time.time_since_epoch()).count();
}

std::string mime_type_for(const std::string& filename) {
  const std::size_t dot = filename.find_last_of('.');
  if (dot == std::string::npos) return "application/octet-stream";
  const std::string extension = to_lower_ascii(filename.substr(dot + 1));
  static const std::unordered_map<std::string, std::string> types = {
      {"html", "text/html"},
      {"htm", "text/html"},
      {"css", "text/css"},
      {"js", "text/javascript"},
      {"mjs", "text/javascript"},
      {"json", "application/json"},
      {"txt", "text/plain"},
      {"md", "text/markdown"},
      {"csv", "text/csv"},
      {"xml", "application/xml"},
      {"pdf", "application/pdf"},
      {"png", "image/png"},
      {"jpg", "image/jpeg"},
      {"jpeg", "image/jpeg"},
      {"gif", "image/gif"},
      {"webp", "image/webp"},
      {"svg", "image/svg+xml"},
      {"ico", "image/x-icon"},
      {"bmp", "image/bmp"},
      {"avif", "image/avif"},
      {"mp3", "audio/mpeg"},
      {"wav", "audio/wav"},
      {"ogg", "audio/ogg"},
      {"flac", "audio/flac"},
      {"mp4", "video/mp4"},
      {"webm", "video/webm"},
      {"mov", "video/quicktime"},
      {"mkv", "video/x-matroska"},
      {"zip", "application/zip"},
      {"gz", "application/gzip"},
      {"tar", "application/x-tar"},
      {"7z", "application/x-7z-compressed"},
      {"rar", "application/vnd.rar"},
      {"doc", "application/msword"},
      {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
      {"xls", "application/vnd.ms-excel"},
      {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
      {"ppt", "application/vnd.ms-powerpoint"},
      {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
      {"wasm", "application/wasm"},
      {"apk", "application/vnd.android.package-archive"},
  };
  const auto found = types.find(extension);
  return found == types.end() ? "application/octet-stream" : found->second;
}

std::string content_disposition_for(const std::string& filename) {
  return "attachment; filename=\"" + ascii_fallback_filename(filename) +
         "\"; filename*=UTF-8''" + percent_encode(filename);
}

bool path_is_occupied(const std::filesystem::path& path,
                      bool& check_failed,
                      std::string& error) {
  check_failed = false;
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::symlink_status(path, ec);
  if (ec) {
    if (ec == std::errc::no_such_file_or_directory) {
      ec.clear();
      return false;
    }
    check_failed = true;
    error = ec.message();
    return true;
  }
  return status.type() != std::filesystem::file_type::not_found;
}

bool choose_unique_name(const std::filesystem::path& root,
                        const std::string& filename,
                        std::string& chosen,
                        std::string& error) {
  bool check_failed = false;
  if (!path_is_occupied(root / std::filesystem::u8path(filename), check_failed, error)) {
    chosen = filename;
    return true;
  }
  if (check_failed) return false;

  const std::size_t dot = filename.find_last_of('.');
  std::string stem = filename;
  std::string extension;
  if (dot != std::string::npos && dot != 0) {
    stem = filename.substr(0, dot);
    extension = filename.substr(dot);
  }

  for (std::uint64_t counter = 1; counter < 1000000000ull; ++counter) {
    const std::string candidate =
        stem + " (" + std::to_string(counter) + ")" + extension;
    if (!path_is_occupied(root / std::filesystem::u8path(candidate), check_failed,
                          error)) {
      chosen = candidate;
      return true;
    }
    if (check_failed) return false;
  }
  error = "no available filename";
  return false;
}

}  // namespace

FileServer::FileServer(ServerOptions options) : options_(std::move(options)) {}

FileServer::~FileServer() {
  if (listener_ != net::kInvalidSocket) {
    net::close(listener_);
    listener_ = net::kInvalidSocket;
  }
  if (net_started_) {
    net::cleanup();
    net_started_ = false;
  }
}

bool FileServer::initialize(std::string& error) {
  if (listener_ != net::kInvalidSocket) {
    error = "server is already initialized";
    return false;
  }

  std::error_code ec;
  const std::filesystem::path absolute =
      std::filesystem::absolute(options_.root, ec);
  if (ec) {
    error = "cannot resolve upload directory: " + ec.message();
    return false;
  }
  root_ = absolute.lexically_normal();

  std::filesystem::create_directories(root_, ec);
  if (ec) {
    error = "cannot create upload directory '" + root_.u8string() + "': " + ec.message();
    return false;
  }
  if (!std::filesystem::is_directory(root_, ec) || ec) {
    error = "upload path is not a directory: " + root_.u8string();
    return false;
  }

  temp_dir_ = root_ / ".tinyweb_tmp";
  std::filesystem::remove_all(temp_dir_, ec);
  if (ec) {
    error = "cannot clean temporary directory: " + ec.message();
    return false;
  }
  std::filesystem::create_directories(temp_dir_, ec);
  if (ec) {
    error = "cannot create temporary directory: " + ec.message();
    return false;
  }
  if (!std::filesystem::is_directory(temp_dir_, ec) || ec) {
    error = "temporary path is not a directory: " + temp_dir_.u8string();
    return false;
  }

#ifndef _WIN32
  std::error_code permissions_ec;
  std::filesystem::permissions(temp_dir_, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace,
                               permissions_ec);
#endif

  if (options_.threads == 0) {
    const unsigned int hardware = std::thread::hardware_concurrency();
    threads_ = std::max<std::size_t>(4, hardware == 0 ? 4 : hardware);
    if (threads_ > 64) threads_ = 64;
  } else {
    threads_ = std::max<std::size_t>(1, std::min<std::size_t>(options_.threads, 256));
  }

  if (!net::startup(error)) return false;
  net_started_ = true;
  listener_ = net::create_listener(options_.bind_address, options_.port, error);
  if (listener_ == net::kInvalidSocket) {
    net::cleanup();
    net_started_ = false;
    return false;
  }
  return true;
}

std::string FileServer::next_temp_prefix() {
  const std::uint64_t sequence =
      temp_counter_.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
  const int pid = _getpid();
#else
  const int pid = static_cast<int>(::getpid());
#endif
  return "u" + std::to_string(pid) + "-" + std::to_string(sequence);
}

bool FileServer::commit_uploads(
    const std::vector<multipart::UploadedFile>& files,
    std::vector<std::pair<std::string, std::uint64_t>>& committed,
    std::string& error) {
  committed.clear();
  error.clear();
  std::vector<std::filesystem::path> created;

  std::lock_guard<std::mutex> lock(commit_mutex_);
  for (const multipart::UploadedFile& file : files) {
    std::string name;
    std::string name_error;
    if (!choose_unique_name(root_, file.filename, name, name_error)) {
      for (const std::filesystem::path& path : created) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
      }
      error = "服务器无法生成目标文件名";
      write_info("could not choose a unique filename for '" +
                 sanitize_for_log(file.filename) + "': " + name_error);
      return false;
    }

    const std::filesystem::path target = root_ / std::filesystem::u8path(name);
    std::error_code ec;
    std::filesystem::rename(file.temp_path, target, ec);
    if (ec) {
      for (const std::filesystem::path& path : created) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
      }
      error = "服务器保存文件失败，请检查磁盘空间和目录权限";
      write_info("rename failed for '" + sanitize_for_log(name) + "': " +
                 ec.message());
      return false;
    }
    created.push_back(target);
    committed.emplace_back(name, file.size);
  }
  return true;
}

int FileServer::run(const std::atomic<bool>& stop_requested) {
  if (listener_ == net::kInvalidSocket) {
    write_info("run() called before initialize()");
    return 1;
  }

  stop_requested_ = &stop_requested;
  const std::size_t queue_capacity = std::max<std::size_t>(16, threads_ * 8);
  auto pool = std::make_unique<ThreadPool>(threads_, queue_capacity);

  write_info("listening on http://" + options_.bind_address + ":" +
             std::to_string(options_.port));
  write_info("upload directory: " + root_.u8string());
  write_info("workers: " + std::to_string(threads_) + ", per-file limit: " +
             std::to_string(options_.max_upload_bytes / (1024 * 1024)) + " MiB");

  int exit_code = 0;
  for (;;) {
    if (stop_requested.load(std::memory_order_relaxed)) break;

    net::SocketHandle client = net::kInvalidSocket;
    std::string peer;
    std::string accept_error;
    const net::AcceptStatus status =
        net::accept(listener_, 500, client, peer, accept_error);
    if (status == net::AcceptStatus::Accepted) {
      net::configure_client(client, kClientTimeoutMs);
      const bool submitted = pool->submit([this, client, peer]() {
        handle_connection(client, peer);
      });
      if (!submitted) {
        const std::string body = json_error_body("服务器繁忙，请稍后重试");
        http::send_response(client, 503, kJsonContentType, body, false, true,
                            {{"Cache-Control", "no-store"}, {"Retry-After", "1"}});
        net::graceful_close(client, 1000, 8 * 1024 * 1024);
        write_info("queue full, rejected connection from " + peer);
      }
      continue;
    }
    if (status == net::AcceptStatus::Timeout ||
        status == net::AcceptStatus::Interrupted) {
      continue;
    }

    write_info("accept failed: " + accept_error);
    exit_code = 1;
    break;
  }

  if (stop_requested.load(std::memory_order_relaxed)) {
    write_info("shutdown requested, waiting for active connections...");
  }
  net::close(listener_);
  listener_ = net::kInvalidSocket;
  pool.reset();
  net::cleanup();
  net_started_ = false;
  stop_requested_ = nullptr;
  return exit_code;
}

void FileServer::handle_connection(net::SocketHandle client, std::string peer) {
  http::ConnectionReader reader(client);
  std::uint64_t request_number = 0;

  for (;;) {
    if (stop_requested_ != nullptr &&
        stop_requested_->load(std::memory_order_relaxed)) {
      break;
    }

    const auto started = std::chrono::steady_clock::now();
    std::string head;
    const http::HeadStatus head_status = reader.read_head(head);
    if (head_status != http::HeadStatus::Ok) {
      if (head_status == http::HeadStatus::TooLarge) {
        AccessRecord record(peer, "-", "-", started);
        const std::string body = json_error_body("请求头过大");
        record.status = 431;
        record.bytes = body.size();
        http::send_response(client, 431, kJsonContentType, body, false, true,
                            {{"Cache-Control", "no-store"}});
      }
      break;
    }

    http::Request request;
    const int parse_status = http::parse_request(head, request);
    if (parse_status != 0) {
      AccessRecord record(peer, request.method.empty() ? "-" : request.method,
                          request.target.empty() ? "-" : request.target, started);
      std::string message = "请求格式无效";
      if (parse_status == 431) message = "请求头字段过多";
      if (parse_status == 501) {
        message = "不支持 Transfer-Encoding，请使用 Content-Length";
      }
      if (parse_status == 505) message = "仅支持 HTTP/1.0 和 HTTP/1.1";
      const std::string body = json_error_body(message);
      record.status = parse_status;
      record.bytes = body.size();
      const bool head_only = request.method == "HEAD";
      http::send_response(client, parse_status, kJsonContentType, body, false, !head_only,
                          {{"Cache-Control", "no-store"}});
      break;
    }

    AccessRecord record(peer, request.method, request.target, started);
    ++request_number;
    const bool stopping = stop_requested_ != nullptr && stop_requested_->load(
                                                             std::memory_order_relaxed);
    const bool keep =
        request.keep_alive && !stopping && request_number < kMaxRequestsPerConnection;

    auto send_json = [&](int status, const std::string& body, bool keep_alive,
                         bool send_body = true,
                         std::vector<http::Header> extra = {}) -> bool {
      record.status = status;
      record.bytes = body.size();
      extra.push_back(http::Header{"Cache-Control", "no-store"});
      const bool actual_send_body = send_body && request.method != "HEAD";
      return http::send_response(client, status, kJsonContentType, body, keep_alive,
                                 actual_send_body, extra) == net::SendStatus::Ok;
    };
    auto send_error = [&](int status, const std::string& message,
                          bool keep_alive) -> bool {
      return send_json(status, json_error_body(message), keep_alive);
    };
    auto send_static = [&](const std::string& content_type, std::string_view body,
                           bool send_body, std::vector<http::Header> extra) -> bool {
      record.status = 200;
      record.bytes = body.size();
      extra.push_back(http::Header{"Cache-Control", "no-cache"});
      return http::send_response(client, 200, content_type, body, keep, send_body,
                                 extra) == net::SendStatus::Ok;
    };

    auto respond_files_api = [&]() -> bool {
      struct Entry {
        std::string name;
        std::uint64_t size = 0;
        std::int64_t modified = 0;
      };
      std::vector<Entry> entries;
      std::uint64_t total_size = 0;
      std::error_code ec;
      std::filesystem::directory_iterator iterator(
          root_, std::filesystem::directory_options::skip_permission_denied, ec);
      const std::filesystem::directory_iterator end;
      while (!ec && iterator != end) {
        std::error_code item_ec;
        const std::filesystem::file_status status = iterator->symlink_status(item_ec);
        if (!item_ec && std::filesystem::is_regular_file(status)) {
          const std::string name = iterator->path().filename().u8string();
          if (is_valid_utf8(name)) {
            const std::uint64_t size = iterator->file_size(item_ec);
            if (!item_ec) {
              const std::filesystem::file_time_type modified =
                  iterator->last_write_time(item_ec);
              if (!item_ec) {
                entries.push_back(Entry{name, size, file_time_seconds(modified)});
                total_size += size;
              }
            }
          }
        }
        iterator.increment(ec);
      }
      if (ec) {
        write_info("file listing failed: " + ec.message());
        return send_error(500, "无法读取文件列表", keep);
      }

      std::sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        if (left.modified != right.modified) return left.modified > right.modified;
        return left.name < right.name;
      });

      std::string body;
      body.reserve(128 + entries.size() * 96);
      body += "{\"files\":[";
      for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i != 0) body += ',';
        body += "{\"name\":\"";
        body += json_escape(entries[i].name);
        body += "\",\"size\":";
        body += std::to_string(entries[i].size);
        body += ",\"modified\":";
        body += std::to_string(entries[i].modified);
        body += '}';
      }
      body += "],\"totalSize\":";
      body += std::to_string(total_size);
      body += ",\"maxUploadBytes\":";
      body += std::to_string(options_.max_upload_bytes);
      body += "}\n";
      return send_json(200, body, keep, request.method != "HEAD");
    };

    auto respond_download = [&]() -> bool {
      const std::string encoded = request.path.substr(std::strlen(kFilesPrefix));
      std::string decoded;
      if (!percent_decode(encoded, decoded)) {
        return send_error(400, "文件名编码无效", keep);
      }
      std::string filename;
      std::string name_error;
      if (!multipart::sanitize_client_filename(decoded, filename, name_error) ||
          filename != decoded) {
        return send_error(404, "文件不存在", keep);
      }

      const std::filesystem::path path = root_ / std::filesystem::u8path(filename);
      std::error_code ec;
      const std::filesystem::file_status status = std::filesystem::symlink_status(path, ec);
      if (ec || !std::filesystem::is_regular_file(status)) {
        return send_error(404, "文件不存在", keep);
      }
      const std::uint64_t size = std::filesystem::file_size(path, ec);
      if (ec) return send_error(404, "文件不存在", keep);

      std::ifstream file(path, std::ios::binary);
      if (!file.is_open()) {
        write_info("cannot open download '" + sanitize_for_log(filename) + "'");
        return send_error(404, "文件不存在或无法读取", keep);
      }

      const std::vector<http::Header> extra = {
          {"Content-Disposition", content_disposition_for(filename)},
          {"Cache-Control", "no-store"},
          {"Content-Security-Policy", "sandbox"},
      };
      const std::string response_head =
          http::make_head(200, mime_type_for(filename), size, keep, extra);
      record.status = 200;
      record.bytes = size;
      if (net::send_all(client, response_head.data(), response_head.size()) !=
          net::SendStatus::Ok) {
        return false;
      }
      if (request.method == "HEAD") return keep;

      std::vector<char> buffer(kIoChunkBytes);
      std::uint64_t remaining = size;
      while (remaining > 0) {
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, buffer.size()));
        file.read(buffer.data(), static_cast<std::streamsize>(want));
        const std::streamsize got = file.gcount();
        if (got <= 0) return false;
        if (net::send_all(client, buffer.data(), static_cast<std::size_t>(got)) !=
            net::SendStatus::Ok) {
          return false;
        }
        remaining -= static_cast<std::uint64_t>(got);
      }
      return keep;
    };

    auto respond_upload = [&]() -> bool {
      std::string boundary;
      const multipart::BoundaryStatus boundary_status =
          multipart::extract_boundary(request.header("content-type"), boundary);
      if (boundary_status == multipart::BoundaryStatus::NotMultipart) {
        return send_error(415, "上传需要 Content-Type: multipart/form-data", false);
      }
      if (boundary_status != multipart::BoundaryStatus::Ok) {
        return send_error(400, "multipart boundary 缺失或无效", false);
      }
      if (request.has_expect && !request.expect_continue) {
        return send_error(417, "不支持的 Expect 头", false);
      }
      if (!request.has_content_length) {
        return send_error(411, "请求缺少 Content-Length", false);
      }
      if (request.content_length == 0) {
        return send_error(400, "请求体为空", false);
      }

      const std::uint64_t max_body =
          options_.max_upload_bytes >
                  std::numeric_limits<std::uint64_t>::max() - kMultipartOverheadAllowance
              ? std::numeric_limits<std::uint64_t>::max()
              : options_.max_upload_bytes + kMultipartOverheadAllowance;
      if (request.content_length > max_body) {
        return send_error(413, "文件超过服务器允许的最大大小", false);
      }

      if (request.expect_continue) {
        constexpr char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (net::send_all(client, kContinue, sizeof(kContinue) - 1) !=
            net::SendStatus::Ok) {
          return false;
        }
      }

      multipart::Parser parser(boundary, temp_dir_, next_temp_prefix(), 64,
                               options_.max_upload_bytes);
      auto fail_parser = [&]() -> bool {
        int status = 400;
        std::string message = parser.error();
        if (parser.error_kind() == multipart::ErrorKind::Server) {
          status = 500;
          message = "服务器保存文件失败，请检查磁盘空间和目录权限";
        } else if (parser.error_kind() == multipart::ErrorKind::TooLarge) {
          status = 413;
        }
        write_info("upload rejected from " + peer + ": " + parser.error());
        return send_error(status, message, false);
      };

      std::vector<char> buffer(kIoChunkBytes);
      std::uint64_t remaining = request.content_length;
      while (remaining > 0) {
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, buffer.size()));
        std::size_t got = 0;
        const net::ReadStatus read_status = reader.read_body(buffer.data(), want, got);
        if (read_status != net::ReadStatus::Data) {
          if (read_status == net::ReadStatus::Timeout) {
            send_error(408, "读取上传数据超时", false);
          } else {
            record.status = 0;
            record.bytes = 0;
          }
          return false;
        }
        remaining -= got;
        if (!parser.feed(buffer.data(), got)) return fail_parser();
      }
      if (!parser.finish()) return fail_parser();
      if (parser.files().empty()) {
        return send_error(400, "没有收到文件，请选择至少一个文件", false);
      }

      std::vector<std::pair<std::string, std::uint64_t>> committed;
      std::string commit_error;
      if (!commit_uploads(parser.files(), committed, commit_error)) {
        return send_error(500, commit_error, false);
      }

      std::string body = "{\"uploaded\":[";
      for (std::size_t i = 0; i < committed.size(); ++i) {
        if (i != 0) body += ',';
        body += "{\"name\":\"";
        body += json_escape(committed[i].first);
        body += "\",\"size\":";
        body += std::to_string(committed[i].second);
        body += '}';
      }
      body += "],\"count\":";
      body += std::to_string(committed.size());
      body += "}\n";

      for (const auto& item : committed) {
        write_info("uploaded '" + sanitize_for_log(item.first) + "' (" +
                   std::to_string(item.second) + " bytes) from " + peer);
      }
      return send_json(201, body, keep);
    };

    if (request.method == "GET" || request.method == "HEAD") {
      if (request.content_length > 0) {
        send_error(400, "GET/HEAD 请求不能携带请求体", false);
        break;
      }
      if (request.has_expect) {
        send_error(417, "不支持的 Expect 头", false);
        break;
      }
      const bool is_head = (request.method == "HEAD");

      if (request.path == "/" || request.path == "/index.html") {
        const std::vector<http::Header> extra = {
            {"Content-Security-Policy",
             "default-src 'self'; img-src 'self' data: blob:; style-src 'self'; "
             "script-src 'self'; connect-src 'self'; base-uri 'none'; "
             "form-action 'self'; frame-ancestors 'none'"},
            {"Referrer-Policy", "no-referrer"},
            {"X-Frame-Options", "DENY"},
        };
        if (!send_static("text/html; charset=utf-8", web_assets::kIndexHtml, !is_head,
                         extra)) {
          break;
        }
      } else if (request.path == "/style.css") {
        if (!send_static("text/css; charset=utf-8", web_assets::kStyleCss, !is_head,
                         {})) {
          break;
        }
      } else if (request.path == "/app.js") {
        if (!send_static("text/javascript; charset=utf-8", web_assets::kAppJs, !is_head,
                         {})) {
          break;
        }
      } else if (request.path == "/favicon.svg") {
        if (!send_static("image/svg+xml", web_assets::kFaviconSvg, !is_head, {})) {
          break;
        }
      } else if (request.path == "/api/files") {
        if (!respond_files_api()) break;
      } else if (request.path == "/api/upload") {
        if (!send_json(405, json_error_body("请使用 POST 上传文件"), keep, true,
                       {{"Allow", "POST"}})) {
          break;
        }
      } else if (starts_with(request.path, kFilesPrefix)) {
        if (!respond_download()) break;
      } else if (request.path == "/api" || starts_with(request.path, "/api/")) {
        if (!send_error(404, "接口不存在", keep)) break;
      } else {
        if (!send_error(404, "页面不存在", keep)) break;
      }

      if (!keep) break;
      continue;
    }

    if (request.method == "POST") {
      if (request.path == "/api/upload") {
        if (!respond_upload()) break;
        if (!keep) break;
        continue;
      }

      const bool must_close = request.content_length > 0 || request.has_expect;
      const bool allowed_keep = keep && !must_close;
      bool sent = false;
      if (request.path == "/api/files") {
        sent = send_json(405, json_error_body("该接口只支持 GET/HEAD 请求"), allowed_keep,
                         true, {{"Allow", "GET, HEAD"}});
      } else {
        sent = send_error(404, "接口不存在", allowed_keep);
      }
      if (!sent || must_close || !keep) break;
      continue;
    }

    const bool must_close = request.content_length > 0 || request.has_expect;
    const bool allowed_keep = keep && !must_close;
    const bool sent = send_json(405, json_error_body("不支持的请求方法"), allowed_keep,
                                true, {{"Allow", "GET, HEAD, POST"}});
    if (!sent || must_close || !keep) break;
  }

  net::graceful_close(client, 1000, 8 * 1024 * 1024);
}

}  // namespace tinyweb
