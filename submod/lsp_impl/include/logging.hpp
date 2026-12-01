#pragma once

#include <array>
#include <cstddef>
#include <iostream>
#include <string_view>
#include <syncstream>

namespace plangd {

enum class LogLevel { Error, Info, Verbose };

/// Writes complete log lines to stderr, independently of LSP output.
class Logger {
 public:
  explicit constexpr Logger(LogLevel level = LogLevel::Info) : level_(level) {}

  [[nodiscard]] constexpr bool enabled(LogLevel level) const noexcept {
    return level <= level_;
  }

  template <typename... Parts>
  void write(LogLevel level, const Parts&... parts) const noexcept {
    if (!enabled(level)) {
      return;
    }
    try {
      constexpr std::array<std::string_view, 3> names{"error", "info", "verbose"};
      std::osyncstream line(std::clog);
      line << "plangd [" << names[static_cast<std::size_t>(level)] << "] ";
      (line << ... << parts) << std::endl;
    } catch (...) {
      // A failed log write must not interrupt the server.
    }
  }

 private:
  LogLevel level_;
};

}  // namespace plangd
