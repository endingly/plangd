#pragma once

#include <chrono>
#include <exception>
#include <optional>
#include <string_view>
#include <utility>

#include <lsp/error.h>
#include <plangd/lsp_impl/logging.hpp>

namespace plangd {

/// Times handler execution only when verbose logging is enabled.
class RequestTiming {
 public:
  RequestTiming(const Logger& logger, std::string_view method)
      : logger_(logger), method_(method) {
    if (logger_.enabled(LogLevel::Verbose)) {
      start_ = Clock::now();
    }
  }

  ~RequestTiming() {
    if (start_) {
      const auto duration =
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - *start_);
      logger_.write(LogLevel::Verbose, method_, " took ", duration.count(), " us");
    }
  }

 private:
  using Clock = std::chrono::steady_clock;
  const Logger& logger_;
  std::string_view method_;
  std::optional<Clock::time_point> start_;
};

/// Logs internal failures while letting the endpoint deliver the original error.
template <typename Message, typename Callback>
auto withRequestLogging(Logger logger, Callback callback) {
  return [logger, callback = std::move(callback)](auto&&... params) mutable
             -> decltype(auto) {
    const RequestTiming timing(logger, Message::Method);
    try {
      return callback(std::forward<decltype(params)>(params)...);
    } catch (const lsp::RequestError& error) {
      if (error.code() == lsp::MessageError::InternalError) {
        logger.write(LogLevel::Error, Message::Method, " failed: ", error.what());
      }
      throw;
    } catch (const std::exception& error) {
      logger.write(LogLevel::Error, Message::Method, " failed: ", error.what());
      throw;
    }
  };
}

}  // namespace plangd
