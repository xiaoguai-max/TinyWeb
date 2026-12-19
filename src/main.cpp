#include "server.hpp"
#include "util.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>

namespace {

std::atomic<bool> g_stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free,
              "the signal handler requires a lock-free atomic flag");

void handle_signal(int) {
  g_stop_requested.store(true, std::memory_order_relaxed);
}

void print_usage(const char* program) {
  std::cout
      << "TinyWeb 1.0.0 — a small C++17 file server for the LAN\n\n"
      << "Usage: " << program << " [options]\n\n"
      << "  --bind ADDR          IPv4 address to listen on (default: 0.0.0.0)\n"
      << "  --port PORT          TCP port (default: 8080)\n"
      << "  --root DIR           directory for uploaded files (default: ./uploads)\n"
      << "  --threads N          worker threads, 1-256 (default: auto)\n"
      << "  --max-upload-mb N    per-file limit in MiB, 1-1048576 (default: 512)\n"
      << "  -h, --help           show this help\n"
      << "  --version            show the version\n\n"
      << "Example:\n"
      << "  " << program
      << " --bind 0.0.0.0 --port 8080 --root /srv/tinyweb/uploads --max-upload-mb 1024\n";
}

}  // namespace

int main(int argc, char** argv) {
  tinyweb::ServerOptions options;
  std::uint64_t max_upload_mb = 512;
  std::size_t thread_option = 0;
  bool show_help = false;
  bool show_version = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      show_help = true;
      continue;
    }
    if (arg == "--version") {
      show_version = true;
      continue;
    }

    std::string value;
    auto consume = [&](std::string_view name) -> int {
      if (arg == name) {
        if (i + 1 >= argc) return -1;
        value = argv[++i];
        return 1;
      }
      const std::string prefix = std::string(name) + "=";
      if (arg.size() >= prefix.size() &&
          arg.compare(0, prefix.size(), prefix) == 0) {
        value = std::string(arg.substr(prefix.size()));
        return 1;
      }
      return 0;
    };

    int matched = consume("--bind");
    if (matched < 0) {
      std::cerr << "tinyweb: --bind needs a value\n";
      return 2;
    }
    if (matched > 0) {
      if (value.empty()) {
        std::cerr << "tinyweb: --bind cannot be empty\n";
        return 2;
      }
      options.bind_address = value;
      continue;
    }

    matched = consume("--port");
    if (matched < 0) {
      std::cerr << "tinyweb: --port needs a value\n";
      return 2;
    }
    if (matched > 0) {
      std::uint64_t port = 0;
      if (!tinyweb::parse_u64(value, port) || port == 0 || port > 65535) {
        std::cerr << "tinyweb: --port must be an integer from 1 to 65535\n";
        return 2;
      }
      options.port = static_cast<std::uint16_t>(port);
      continue;
    }

    matched = consume("--root");
    if (matched < 0) {
      std::cerr << "tinyweb: --root needs a value\n";
      return 2;
    }
    if (matched > 0) {
      if (value.empty()) {
        std::cerr << "tinyweb: --root cannot be empty\n";
        return 2;
      }
      options.root = std::filesystem::u8path(value);
      continue;
    }

    matched = consume("--threads");
    if (matched < 0) {
      std::cerr << "tinyweb: --threads needs a value\n";
      return 2;
    }
    if (matched > 0) {
      std::uint64_t threads = 0;
      if (!tinyweb::parse_u64(value, threads) || threads == 0 || threads > 256) {
        std::cerr << "tinyweb: --threads must be an integer from 1 to 256\n";
        return 2;
      }
      thread_option = static_cast<std::size_t>(threads);
      continue;
    }

    matched = consume("--max-upload-mb");
    if (matched < 0) {
      std::cerr << "tinyweb: --max-upload-mb needs a value\n";
      return 2;
    }
    if (matched > 0) {
      std::uint64_t megabytes = 0;
      if (!tinyweb::parse_u64(value, megabytes) || megabytes == 0 ||
          megabytes > 1048576) {
        std::cerr << "tinyweb: --max-upload-mb must be an integer from 1 to 1048576\n";
        return 2;
      }
      max_upload_mb = megabytes;
      continue;
    }

    if (!arg.empty() && arg[0] == '-') {
      std::cerr << "tinyweb: unknown option '" << arg << "'\n";
    } else {
      std::cerr << "tinyweb: unexpected argument '" << arg << "'\n";
    }
    std::cerr << "Try '" << argv[0] << " --help' for usage.\n";
    return 2;
  }

  if (show_help) {
    print_usage(argv[0]);
    return 0;
  }
  if (show_version) {
    std::cout << "TinyWeb 1.0.0\n";
    return 0;
  }

  options.threads = thread_option;
  options.max_upload_bytes = max_upload_mb * 1024ull * 1024ull;

  tinyweb::FileServer server(options);
  std::string error;
  if (!server.initialize(error)) {
    std::cerr << "tinyweb: " << error << "\n";
    return 1;
  }

  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);
#ifndef _WIN32
  std::signal(SIGPIPE, SIG_IGN);
#endif

  std::cout << "TinyWeb 1.0.0\n"
            << "  Upload directory : " << server.root().u8string() << "\n"
            << "  Per-file limit   : " << max_upload_mb << " MiB\n"
            << "  Worker threads   : " << server.client_threads() << "\n"
            << "  Open in browser  : http://localhost:" << options.port
            << "  (or http://<linux-ip>:" << options.port << ")\n"
            << "  Stop             : Ctrl+C\n"
            << "  Note             : no authentication or TLS; use on a trusted LAN\n\n";
  std::cout.flush();

  const int exit_code = server.run(g_stop_requested);
  return exit_code;
}
