#include "multipart.hpp"

#include "util.hpp"

#include <algorithm>
#include <system_error>

namespace tinyweb::multipart {
namespace {

constexpr std::size_t kMaxBoundaryBytes = 70;
constexpr std::size_t kMaxPartHeaderBytes = 16 * 1024;
constexpr std::size_t kMaxPreambleBytes = 64 * 1024;
constexpr std::size_t kMaxParts = 128;
constexpr std::size_t kMaxFilenameBytes = 200;

const HeaderParameter* find_parameter(const std::vector<HeaderParameter>& parameters,
                                      std::string_view name) {
  for (const HeaderParameter& parameter : parameters) {
    if (parameter.name == name) return &parameter;
  }
  return nullptr;
}

bool valid_header_name(std::string_view name) {
  if (name.empty()) return false;
  for (const char ch : name) {
    if (!is_http_token_char(ch)) return false;
  }
  return true;
}

bool valid_header_value(std::string_view value) {
  for (const char raw : value) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch == '\t') continue;
    if (ch < 0x20 || ch == 0x7F) return false;
  }
  return true;
}

// Decodes an RFC 5987 extended parameter: charset'language'percent-encoded.
bool decode_extended_value(std::string_view input, std::string& decoded) {
  const std::size_t first_quote = input.find('\'');
  if (first_quote == std::string_view::npos) return false;
  const std::size_t second_quote = input.find('\'', first_quote + 1);
  if (second_quote == std::string_view::npos) return false;

  const std::string charset = to_lower_ascii(input.substr(0, first_quote));
  if (charset != "utf-8" && charset != "us-ascii") return false;
  return percent_decode(input.substr(second_quote + 1), decoded);
}

}  // namespace

BoundaryStatus extract_boundary(std::string_view content_type, std::string& boundary) {
  boundary.clear();
  std::string media_type;
  std::vector<HeaderParameter> parameters;
  if (!parse_parameterized(content_type, media_type, parameters)) {
    return BoundaryStatus::NotMultipart;
  }
  if (!iequals_ascii(media_type, "multipart/form-data")) {
    return BoundaryStatus::NotMultipart;
  }

  const HeaderParameter* parameter = find_parameter(parameters, "boundary");
  if (parameter == nullptr) return BoundaryStatus::MissingBoundary;

  boundary = parameter->value;
  if (boundary.empty() || boundary.size() > kMaxBoundaryBytes) {
    boundary.clear();
    return BoundaryStatus::InvalidBoundary;
  }
  for (const char raw : boundary) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch < 0x20 || ch >= 0x7F) {
      boundary.clear();
      return BoundaryStatus::InvalidBoundary;
    }
  }
  if (boundary.back() == ' ') {
    boundary.clear();
    return BoundaryStatus::InvalidBoundary;
  }
  return BoundaryStatus::Ok;
}

bool sanitize_client_filename(std::string_view raw,
                              std::string& filename,
                              std::string& error) {
  filename.clear();
  error.clear();

  const std::size_t slash = raw.find_last_of("/\\");
  const std::string_view base =
      slash == std::string_view::npos ? raw : raw.substr(slash + 1);
  if (base.empty()) {
    error = "文件名为空";
    return false;
  }
  if (base == "." || base == "..") {
    error = "文件名无效";
    return false;
  }
  if (base.size() > kMaxFilenameBytes) {
    error = "文件名过长（最多 200 字节）";
    return false;
  }
  if (!is_valid_utf8(base)) {
    error = "文件名不是有效的 UTF-8";
    return false;
  }
  for (const char raw_ch : base) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    if (ch < 0x20 || ch == 0x7F) {
      error = "文件名包含控制字符";
      return false;
    }
  }
  if (trim(base).empty()) {
    error = "文件名无效";
    return false;
  }
  filename.assign(base);
  return true;
}

Parser::Parser(std::string boundary,
               std::filesystem::path temp_dir,
               std::string temp_prefix,
               std::size_t max_files,
               std::uint64_t max_file_size)
    : boundary_(std::move(boundary)),
      opening_("--" + boundary_),
      body_delim_("\r\n--" + boundary_),
      temp_dir_(std::move(temp_dir)),
      temp_prefix_(std::move(temp_prefix)),
      max_files_(max_files),
      max_file_size_(max_file_size) {
  if (boundary_.empty()) {
    fail("无效的 multipart boundary");
  }
}

Parser::~Parser() {
  if (sink_.is_open()) sink_.close();
  for (const UploadedFile& file : files_) {
    std::error_code ignored;
    std::filesystem::remove(file.temp_path, ignored);
  }
}

void Parser::fail(std::string message, ErrorKind kind) {
  if (state_ == State::Failed) return;
  if (sink_.is_open()) sink_.close();
  state_ = State::Failed;
  error_ = std::move(message);
  error_kind_ = kind;
}

bool Parser::feed(const char* data, std::size_t size) {
  if (state_ == State::Failed) return false;
  if (size == 0) return true;
  buffer_.append(data, size);
  while (step()) {
  }
  return state_ != State::Failed;
}

bool Parser::finish() {
  if (state_ == State::Failed) return false;
  if (state_ == State::Done) return true;
  fail("multipart 数据不完整");
  return false;
}

bool Parser::step() {
  switch (state_) {
    case State::Preamble: {
      const std::size_t pos = buffer_.find(opening_);
      if (pos == std::string::npos) {
        const std::size_t keep = std::min(buffer_.size(), opening_.size() - 1);
        const std::size_t drop = buffer_.size() - keep;
        if (drop > 0) {
          preamble_bytes_ += drop;
          if (preamble_bytes_ > kMaxPreambleBytes) {
            fail("multipart 前导数据过长");
            return false;
          }
          buffer_.erase(0, drop);
        }
        return false;
      }
      if (preamble_bytes_ + pos > kMaxPreambleBytes) {
        fail("multipart 前导数据过长");
        return false;
      }
      buffer_.erase(0, pos + opening_.size());
      state_ = State::BoundarySuffix;
      return true;
    }

    case State::BoundarySuffix: {
      if (buffer_.empty()) return false;
      if (buffer_[0] == '-') {
        if (buffer_.size() < 2) return false;
        if (buffer_[1] == '-') {
          state_ = State::Done;
          buffer_.clear();
          return false;
        }
        fail("multipart 边界格式错误");
        return false;
      }
      if (buffer_[0] == '\r') {
        if (buffer_.size() < 2) return false;
        if (buffer_[1] == '\n') {
          buffer_.erase(0, 2);
          state_ = State::Headers;
          return true;
        }
        fail("multipart 边界格式错误");
        return false;
      }
      fail("multipart 边界格式错误");
      return false;
    }

    case State::Headers: {
      const std::size_t pos = buffer_.find("\r\n\r\n");
      if (pos == std::string::npos) {
        if (buffer_.size() > kMaxPartHeaderBytes) {
          fail("multipart 分段头过大");
        }
        return false;
      }
      if (pos > kMaxPartHeaderBytes) {
        fail("multipart 分段头过大");
        return false;
      }
      if (!parse_part_headers(std::string_view(buffer_).substr(0, pos))) return false;
      buffer_.erase(0, pos + 4);
      state_ = State::Body;
      return true;
    }

    case State::Body: {
      const std::size_t marker_len = body_delim_.size();
      for (;;) {
        const std::size_t pos = buffer_.find(body_delim_);
        if (pos == std::string::npos) {
          // Keep enough bytes to recognise a marker that straddles two chunks.
          const std::size_t keep = std::min(buffer_.size(), marker_len + 1);
          const std::size_t emit_count = buffer_.size() - keep;
          if (emit_count > 0) {
            if (!write_body(buffer_.data(), emit_count)) return false;
            buffer_.erase(0, emit_count);
          }
          return false;
        }

        const std::size_t after = pos + marker_len;
        const std::size_t available = buffer_.size() - after;
        if (available == 0) {
          if (pos > 0) {
            if (!write_body(buffer_.data(), pos)) return false;
            buffer_.erase(0, pos);
          }
          return false;
        }

        const char first = buffer_[after];
        if (first != '-' && first != '\r') {
          // Not a real delimiter (it must be followed by "--" or CRLF). Treat
          // the leading CRLF as file data and keep scanning.
          if (pos > 0) {
            if (!write_body(buffer_.data(), pos)) return false;
            buffer_.erase(0, pos);
          }
          if (!write_body(buffer_.data(), 2)) return false;
          buffer_.erase(0, 2);
          continue;
        }
        if (available == 1) {
          if (pos > 0) {
            if (!write_body(buffer_.data(), pos)) return false;
            buffer_.erase(0, pos);
          }
          return false;
        }

        const char second = buffer_[after + 1];
        const bool closing = (first == '-' && second == '-');
        const bool next_part = (first == '\r' && second == '\n');
        if (!closing && !next_part) {
          if (pos > 0) {
            if (!write_body(buffer_.data(), pos)) return false;
            buffer_.erase(0, pos);
          }
          if (!write_body(buffer_.data(), 2)) return false;
          buffer_.erase(0, 2);
          continue;
        }

        if (pos > 0) {
          if (!write_body(buffer_.data(), pos)) return false;
          buffer_.erase(0, pos);
        }
        buffer_.erase(0, marker_len);
        if (!close_sink()) return false;
        state_ = State::BoundarySuffix;
        return true;
      }
    }

    case State::Done:
      buffer_.clear();
      return false;

    case State::Failed:
      return false;
  }
  return false;
}

bool Parser::parse_part_headers(std::string_view block) {
  if (!close_sink()) return false;
  if (++part_count_ > kMaxParts) {
    fail("multipart 分段数量过多");
    return false;
  }

  std::string disposition;
  bool has_disposition = false;
  std::size_t pos = 0;
  while (pos < block.size()) {
    const std::size_t end = block.find("\r\n", pos);
    const std::string_view line =
        end == std::string_view::npos ? block.substr(pos) : block.substr(pos, end - pos);
    if (line.empty()) {
      fail("multipart 分段头格式错误");
      return false;
    }
    if (line[0] == ' ' || line[0] == '\t') {
      fail("multipart 分段头格式错误");
      return false;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      fail("multipart 分段头格式错误");
      return false;
    }
    const std::string_view name = line.substr(0, colon);
    const std::string value = trim(line.substr(colon + 1));
    if (!valid_header_name(name) || !valid_header_value(value)) {
      fail("multipart 分段头格式错误");
      return false;
    }
    if (iequals_ascii(name, "content-disposition")) {
      disposition.assign(value);
      has_disposition = true;
    }
    if (end == std::string_view::npos) break;
    pos = end + 2;
  }

  if (!has_disposition) {
    fail("multipart 分段缺少 Content-Disposition");
    return false;
  }

  std::string disposition_type;
  std::vector<HeaderParameter> parameters;
  if (!parse_parameterized(disposition, disposition_type, parameters)) {
    fail("Content-Disposition 格式错误");
    return false;
  }
  if (!iequals_ascii(disposition_type, "form-data")) {
    fail("不支持的 Content-Disposition 类型");
    return false;
  }

  const HeaderParameter* plain_name = find_parameter(parameters, "filename");
  const HeaderParameter* extended_name = find_parameter(parameters, "filename*");
  std::string raw_name;
  bool has_filename = false;
  if (extended_name != nullptr && decode_extended_value(extended_name->value, raw_name)) {
    has_filename = true;
  } else if (plain_name != nullptr) {
    raw_name = plain_name->value;
    has_filename = true;
  }

  // Ordinary form field, or an empty file input. Consume its data silently.
  if (!has_filename || raw_name.empty()) return true;

  std::string filename;
  std::string name_error;
  if (!sanitize_client_filename(raw_name, filename, name_error)) {
    fail(name_error);
    return false;
  }
  if (files_.size() >= max_files_) {
    fail("一次上传的文件数量过多");
    return false;
  }

  const std::filesystem::path temp_path =
      temp_dir_ / (temp_prefix_ + "-" + std::to_string(part_index_++) + ".part");
  sink_.clear();
  sink_.open(temp_path, std::ios::binary | std::ios::trunc);
  if (!sink_.is_open()) {
    fail("服务器无法创建临时文件", ErrorKind::Server);
    return false;
  }

  files_.push_back(UploadedFile{std::move(filename), temp_path, 0});
  sink_index_ = files_.size() - 1;
  return true;
}

bool Parser::write_body(const char* data, std::size_t size) {
  if (!sink_.is_open()) return true;
  if (size > max_file_size_ || files_[sink_index_].size > max_file_size_ - size) {
    fail("文件超过服务器允许的最大大小", ErrorKind::TooLarge);
    return false;
  }
  sink_.write(data, static_cast<std::streamsize>(size));
  if (!sink_) {
    fail("写入临时文件失败（请检查磁盘空间）", ErrorKind::Server);
    return false;
  }
  files_[sink_index_].size += size;
  return true;
}

bool Parser::close_sink() {
  if (!sink_.is_open()) return true;
  sink_.flush();
  const bool flushed = static_cast<bool>(sink_);
  sink_.close();
  if (!flushed || sink_.fail()) {
    fail("写入临时文件失败（请检查磁盘空间）", ErrorKind::Server);
    return false;
  }
  sink_.clear();
  return true;
}

}  // namespace tinyweb::multipart
