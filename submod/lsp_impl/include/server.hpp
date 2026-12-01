#pragma once

#include <string_view>

#include <plangd/lsp_impl/logging.hpp>

namespace lsp {
class ServerEndpoint;
}

namespace plangd {

/// Registers the LSP handlers before the endpoint starts its loop.
/// `shutdown_requested` starts false and must outlive the endpoint.
void registerHandlers(lsp::ServerEndpoint& endpoint, std::string_view version,
                      bool& shutdown_requested, Logger logger = Logger{});

}  // namespace plangd
