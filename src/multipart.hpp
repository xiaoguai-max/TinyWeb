#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace tinyweb::multipart {

enum class BoundaryStatus {
  Ok,
  NotMultipart,
  MissingBoundary,
  InvalidBoundary,
};

BoundaryStatus extract_boundary(std::string_view content_type, std::string& boundary);

// Reduces an uploaded filename to a safe single path component.
bool sanitize_client_filename(std::string_view raw,
                              std::string& filename,
                              std::string& error);

struct UploadedFile {
  std::string filename;                 // sanitised UTF-8 name from the client
  std::filesystem::path temp_path;      // complete upload, awaiting rename
  std::uint64_t size = 0;
};

enum class ErrorKind {
  Client,     // malformed or disallowed upload data
  Server,     // local I/O failure
  TooLarge,   // a file exceeded the configured per-file limit
};

// Incremental parser for multipart/form-data. File parts are streamed straight
// to temporary files; ordinary form fields are parsed and discarded.
//
// The parser owns its temporary files. Successful uploads are renamed away by
// the server; anything still present when the parser is destroyed is removed.
class Parser {
 public:
  Parser(std::string boundary,
         std::filesystem::path temp_dir,
         std::string temp_prefix,
         std::size_t max_files = 64,
         std::uint64_t max_file_size = std::numeric_limits<std::uint64_t>::max());
  ~Parser();

  Parser(const Parser&) = delete;
  Parser& operator=(const Parser&) = delete;

  // Feed arbitrary-sized chunks. Returns false once an error has occurred.
  bool feed(const char* data, std::size_t size);
  // Call after the final body byte. Returns false if the closing boundary is
  // missing or any other error has occurred.
  bool finish();

  const std::vector<UploadedFile>& files() const { return files_; }
  const std::string& error() const { return error_; }
  ErrorKind error_kind() const { return error_kind_; }

 private:
  enum class State {
    Preamble,
    BoundarySuffix,
    Headers,
    Body,
    Done,
    Failed,
  };

  bool step();
  bool parse_part_headers(std::string_view block);
  bool write_body(const char* data, std::size_t size);
  bool close_sink();
  void fail(std::string message, ErrorKind kind = ErrorKind::Client);

  std::string boundary_;
  std::string opening_;     // "--boundary"
  std::string body_delim_;  // "\r\n--boundary"
  std::filesystem::path temp_dir_;
  std::string temp_prefix_;
  std::size_t max_files_;
  std::uint64_t max_file_size_;

  State state_ = State::Preamble;
  std::string buffer_;
  std::string error_;
  ErrorKind error_kind_ = ErrorKind::Client;
  std::size_t preamble_bytes_ = 0;
  std::size_t part_count_ = 0;
  std::size_t part_index_ = 0;

  std::vector<UploadedFile> files_;
  std::ofstream sink_;
  std::size_t sink_index_ = 0;
};

}  // namespace tinyweb::multipart
