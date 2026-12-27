#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "datazoo/link/node/proxy.hpp"

namespace datazoo::link::core {}
namespace datazoo::link::node {

using namespace ::datazoo::link::core;

class IWsSession {
public:
    virtual ~IWsSession() = default;
    virtual bool send_text(std::string_view payload) = 0;  // Thread-safe serialized write
    virtual std::optional<std::string> read_text(size_t max_bytes) = 0;
    virtual void close(uint16_t code, std::string_view reason) = 0;
    virtual void abort() = 0;
};

struct WsConnectOptions {
    std::string url;
    std::string subprotocol = "datazoo-link.v1";
    int connect_timeout_ms = 15000;
    std::string ca_bundle_path;  // Optional corporate/test root CA; hostname verify ALWAYS on
};

class IWsTransport {
public:
    virtual ~IWsTransport() = default;
    virtual std::unique_ptr<IWsSession> connect(const WsConnectOptions& opts) = 0;
};

// Concrete adapter backed by cpp-httplib WebSocketClient.
std::unique_ptr<IWsTransport> make_httplib_ws_transport(
    std::shared_ptr<IProxyResolver> resolver = nullptr,
    std::vector<ProxyAuthFactory> proxy_auths = {});

}  // namespace datazoo::link::node
