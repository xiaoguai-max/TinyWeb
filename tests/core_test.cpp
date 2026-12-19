#include "multipart.hpp"
#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using tinyweb::multipart::ErrorKind;
using tinyweb::multipart::Parser;

struct TestFailure : std::runtime_error {
  using std::runtime_error::runtime_error;
};

void require(bool condition, const std::string& message) {
  if (!condition) throw TestFailure(message);
}

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("tinyweb-core-test-" + std::to_string(stamp));
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) throw TestFailure("cannot create temporary directory: " + ec.message());
  }

  ~TempDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

struct Part {
  std::string field;
  std::optional<std::string> filename;
  std::optional<std::string> filename_star;
  std::string data;
};

std::string escape_quoted(std::string text) {
  std::string escaped;
  for (const char ch : text) {
    if (ch == '\\' || ch == '"') escaped.push_back('\\');
    escaped.push_back(ch);
  }
  return escaped;
}

std::string build_body(const std::string& boundary,
                       const std::vector<Part>& parts,
                       const std::string& preamble = {},
                       const std::string& epilogue = {}) {
  std::string body = preamble;
  for (const Part& part : parts) {
    body += "--" + boundary + "\r\n";
    std::string disposition =
        "Content-Disposition: form-data; name=\"" + part.field + "\"";
    if (part.filename.has_value()) {
      disposition += "; filename=\"" + escape_quoted(*part.filename) + "\"";
    }
    if (part.filename_star.has_value()) {
      disposition += "; filename*=UTF-8''" + *part.filename_star;
    }
    body += disposition + "\r\n\r\n";
    body += part.data;
    body += "\r\n";
  }
  body += "--" + boundary + "--\r\n";
  body += epilogue;
  return body;
}

bool feed_chunks(Parser& parser, const std::string& body, std::size_t chunk_size) {
  for (std::size_t offset = 0; offset < body.size(); offset += chunk_size) {
    const std::size_t count = std::min(chunk_size, body.size() - offset);
    if (!parser.feed(body.data() + offset, count)) return false;
  }
  return true;
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw TestFailure("cannot open temporary file: " + path.string());
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

bool directory_empty(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::directory_iterator iterator(path, ec);
  if (ec) throw TestFailure("cannot list temporary directory: " + ec.message());
  return iterator == std::filesystem::directory_iterator();
}

const tinyweb::multipart::UploadedFile* find_file(
    const Parser& parser,
    const std::string& name) {
  for (const auto& file : parser.files()) {
    if (file.filename == name) return &file;
  }
  return nullptr;
}

void test_extract_boundary() {
  std::string boundary;
  require(tinyweb::multipart::extract_boundary(
              "multipart/form-data; boundary=abc123", boundary) ==
              tinyweb::multipart::BoundaryStatus::Ok &&
              boundary == "abc123",
          "plain boundary was not parsed");
  require(tinyweb::multipart::extract_boundary(
              "multipart/form-data; charset=utf-8; boundary=\"a b\"", boundary) ==
              tinyweb::multipart::BoundaryStatus::Ok &&
              boundary == "a b",
          "quoted boundary was not parsed");
  require(tinyweb::multipart::extract_boundary("application/json", boundary) ==
              tinyweb::multipart::BoundaryStatus::NotMultipart,
          "non-multipart content type must be rejected");
  require(tinyweb::multipart::extract_boundary(
              "multipart/form-data; charset=utf-8", boundary) ==
              tinyweb::multipart::BoundaryStatus::MissingBoundary,
          "missing boundary must be reported");
  require(tinyweb::multipart::extract_boundary(
              "multipart/form-data; boundary=" + std::string(71, 'x'), boundary) ==
              tinyweb::multipart::BoundaryStatus::InvalidBoundary,
          "overlong boundary must be rejected");
}

void test_filename_sanitising() {
  std::string output;
  std::string error;
  require(tinyweb::multipart::sanitize_client_filename(
              "C:\\fakepath\\report.txt", output, error) &&
              output == "report.txt",
          "Windows-style path prefix was not stripped");
  require(tinyweb::multipart::sanitize_client_filename(
              "../../secret.txt", output, error) &&
              output == "secret.txt",
          "relative path prefix was not stripped");
  require(!tinyweb::multipart::sanitize_client_filename("..", output, error),
          "'..' must be rejected");
  require(!tinyweb::multipart::sanitize_client_filename("..\\", output, error),
          "empty basename must be rejected");
  require(!tinyweb::multipart::sanitize_client_filename(
              std::string(201, 'a'), output, error),
          "overlong filename must be rejected");
  std::string invalid_utf8 = "bad";
  invalid_utf8.push_back(static_cast<char>(0xFF));
  require(!tinyweb::multipart::sanitize_client_filename(invalid_utf8, output, error),
          "invalid UTF-8 filename must be rejected");
  require(!tinyweb::multipart::sanitize_client_filename("a\nb.txt", output, error),
          "control characters in a filename must be rejected");
}

void test_parts_and_chunking() {
  const std::string boundary = "BOUNDARY-123";
  const std::string binary = std::string("\x00\x01\xFF", 3) + "\r\n--BOUNDARY-123X" +
                             "middle\r\n--BOUNDARY-123-tail\r\n" +
                             std::string(20000, 'z');
  const std::vector<Part> parts = {
      Part{"file", "first.bin", std::nullopt, binary},
      Part{"note", std::nullopt, std::nullopt, "a form field, not a file"},
      Part{"file", "empty.txt", std::nullopt, ""},
  };
  const std::string body = build_body(boundary, parts, "preamble\r\n", "epilogue\r\n");

  for (const std::size_t chunk : {std::size_t{1}, std::size_t{2}, std::size_t{7},
                                  std::size_t{64}, std::size_t{65536}}) {
    TempDirectory temporary;
    {
      Parser parser(boundary, temporary.path, "chunk-" + std::to_string(chunk), 8);
      require(feed_chunks(parser, body, chunk) && parser.finish(),
              "valid multipart body failed with chunk size " + std::to_string(chunk));
      require(parser.files().size() == 2,
              "expected two files for chunk size " + std::to_string(chunk));
      const auto* first = find_file(parser, "first.bin");
      require(first != nullptr, "first.bin was not parsed");
      require(read_file(first->temp_path) == binary,
              "boundary-like file data was corrupted with chunk size " +
                  std::to_string(chunk));
      const auto* empty = find_file(parser, "empty.txt");
      require(empty != nullptr && empty->size == 0 && read_file(empty->temp_path).empty(),
              "empty file was not parsed correctly");
    }
    require(directory_empty(temporary.path),
            "temporary files were not removed after a successful parse");
  }
}

void test_parameter_forms() {
  const std::string boundary = "FormsBoundary";
  const std::vector<Part> parts = {
      Part{"file", std::nullopt, "%E6%B5%8B%E8%AF%95.txt", "unicode via filename*"},
      Part{"file", std::nullopt, "%2e%2e%2fevil.txt", "traversal via filename*"},
  };
  TempDirectory temporary;
  {
    Parser parser(boundary, temporary.path, "forms", 8);
    require(feed_chunks(parser, build_body(boundary, parts), 5) && parser.finish(),
            "multipart with extended filenames failed");
    require(parser.files().size() == 2, "expected two files from filename* parts");
    require(find_file(parser, "测试.txt") != nullptr, "filename* was not decoded");
    require(find_file(parser, "evil.txt") != nullptr,
            "path components from filename* were not stripped");
  }
  require(directory_empty(temporary.path), "temporary files remain after filename* test");
}

void test_file_size_limit() {
  const std::string boundary = "LimitBoundary";
  const std::vector<Part> parts = {
      Part{"file", "large.bin", std::nullopt, std::string(4096, 'x')},
  };
  TempDirectory temporary;
  {
    Parser parser(boundary, temporary.path, "limit", 8, 1024);
    const bool ok = feed_chunks(parser, build_body(boundary, parts), 33);
    require(!ok, "a file larger than the configured limit was accepted");
    require(parser.error_kind() == ErrorKind::TooLarge,
            "oversized file was not reported as TooLarge");
  }
  require(directory_empty(temporary.path),
          "oversized upload left temporary files behind");
}

void test_malformed_input() {
  const std::string boundary = "BrokenBoundary";
  const std::string complete = build_body(
      boundary, {Part{"file", "ok.txt", std::nullopt, "data"}});

  {
    TempDirectory temporary;
    Parser parser(boundary, temporary.path, "missing-close", 8);
    std::string truncated = complete;
    const std::size_t closing = truncated.rfind("--" + boundary + "--");
    require(closing != std::string::npos, "test body has no closing boundary");
    truncated.erase(closing);
    require(feed_chunks(parser, truncated, 11), "truncated body should parse until the end");
    require(!parser.finish(), "missing closing boundary was accepted");
    require(parser.error_kind() == ErrorKind::Client, "malformed input was reported as an I/O error");
  }

  {
    TempDirectory temporary;
    const std::string no_disposition =
        "--" + boundary + "\r\nContent-Type: text/plain\r\n\r\nhello\r\n--" +
        boundary + "--\r\n";
    Parser parser(boundary, temporary.path, "no-disposition", 8);
    require(!feed_chunks(parser, no_disposition, 7),
            "part without Content-Disposition was accepted");
  }

  {
    TempDirectory temporary;
    Parser parser(boundary, temporary.path, "too-many-parts", 1);
    const std::string body = build_body(boundary, {
        Part{"file", "one.txt", std::nullopt, "1"},
        Part{"file", "two.txt", std::nullopt, "2"},
    });
    require(!feed_chunks(parser, body, 9), "file count limit was not enforced");
  }
}

void test_headers_only_and_form_fields() {
  const std::string boundary = "FieldOnly";
  TempDirectory temporary;
  {
    Parser parser(boundary, temporary.path, "fields", 8);
    const std::string body = build_body(boundary, {
        Part{"a", std::nullopt, std::nullopt, "value-a"},
        Part{"b", std::nullopt, std::nullopt, "value-b"},
    });
    require(feed_chunks(parser, body, 3) && parser.finish(),
            "a form with only ordinary fields should still parse");
    require(parser.files().empty(), "form fields must not become files");
  }
  require(directory_empty(temporary.path), "temporary files remain after field-only test");
}

template <typename Function>
void run_test(const char* name, Function function) {
  try {
    function();
    std::cout << "[ok] " << name << "\n";
  } catch (const std::exception& error) {
    std::cerr << "[FAIL] " << name << ": " << error.what() << "\n";
    throw;
  }
}

}  // namespace

int main() {
  try {
    run_test("extract_boundary", test_extract_boundary);
    run_test("filename sanitising", test_filename_sanitising);
    run_test("parts, binary data and arbitrary chunk sizes", test_parts_and_chunking);
    run_test("filename* parameters", test_parameter_forms);
    run_test("per-file size limit", test_file_size_limit);
    run_test("malformed input", test_malformed_input);
    run_test("ordinary form fields", test_headers_only_and_form_fields);
  } catch (const std::exception&) {
    return 1;
  }
  std::cout << "All core tests passed.\n";
  return 0;
}
