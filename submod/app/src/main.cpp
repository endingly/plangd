#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <string_view>

#include <lsp/io/standard_io.h>
#include <lsp/server_endpoint.h>
#include <plangd/app/version.hpp>
#include <plangd/lsp_impl/server.hpp>

namespace {

std::optional<plangd::LogLevel> parseLogLevel(std::string_view argument) {
  if (argument == "--log=error") {
    return plangd::LogLevel::Error;
  }
  if (argument == "--log=info") {
    return plangd::LogLevel::Info;
  }
  if (argument == "--log=verbose") {
    return plangd::LogLevel::Verbose;
  }
  return std::nullopt;
}

}  // namespace

/// Starts the stdio server or prints its version when requested.
int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--version") {
    std::cout << "plangd " << plangd::version << '\n';
    return EXIT_SUCCESS;
  }
  const auto level = argc == 1 ? std::optional{plangd::LogLevel::Info}
                               : argc == 2 ? parseLogLevel(argv[1]) : std::nullopt;
  if (!level) {
    std::cerr << "Usage: plangd [--version | --log=<error|info|verbose>]\n";
    return EXIT_FAILURE;
  }

  const plangd::Logger logger(*level);
  logger.write(plangd::LogLevel::Info, "Starting plangd ", plangd::version, " over stdio");
  try {
    bool shutdown_requested = false;
    lsp::ServerEndpoint endpoint(lsp::io::standardIO());
    plangd::registerHandlers(endpoint, plangd::version, shutdown_requested, logger);
    endpoint.runMessageLoop();
    if (!shutdown_requested) {
      logger.write(plangd::LogLevel::Error, "Exited before the shutdown request");
      return EXIT_FAILURE;
    }
    logger.write(plangd::LogLevel::Info, "Stopped plangd");
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    logger.write(plangd::LogLevel::Error, "Server stopped: ", error.what());
    return EXIT_FAILURE;
  }
}
