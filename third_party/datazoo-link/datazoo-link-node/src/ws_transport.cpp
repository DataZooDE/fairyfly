#include "datazoo/link/node/ws_transport.hpp"

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <chrono>

#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::node {

using namespace ::datazoo::link::core;

namespace {

class CppHttplibWsSession final : public IWsSession {
public:
    explicit CppHttplibWsSession(std::unique_ptr<httplib::ws::WebSocketClient> ws)
        : ws_(std::move(ws)) {}

    ~CppHttplibWsSession() override {
        try {
            close(1000, "");
        } catch (...) {
        }
    }

    bool send_text(std::string_view payload) override {
        if (aborted_ || !ws_->is_open()) return false;
        if (!ws_->send(std::string(payload))) {
            abort();  // Tear down immediately so a subsequent send cannot corrupt framing.
            return false;
        }
        return true;
    }

    std::optional<std::string> read_text(size_t max_bytes) override {
        std::string msg;
        for (;;) {
            if (aborted_) return std::nullopt;
            auto r = ws_->read(msg);
            if (r == httplib::ws::Timeout) continue;
            if (r == httplib::ws::Fail) return std::nullopt;
            if (r != httplib::ws::Text) {
                abort();
                return std::nullopt;
            }
            if (msg.size() > max_bytes) {
                abort();
                return std::nullopt;
            }
            return msg;
        }
    }

    void close(uint16_t code, std::string_view reason) override {
        if (aborted_.load()) return;
        if (!closed_.exchange(true)) {
            aborted_.store(true);
            ws_->close(static_cast<httplib::ws::CloseStatus>(code), std::string(reason));
        }
    }

    void abort() override {
        aborted_.store(true);
        closed_.store(true);
        ws_->abort_socket();
    }

private:
    std::unique_ptr<httplib::ws::WebSocketClient> ws_;
    std::atomic<bool> aborted_{false};
    std::atomic<bool> closed_{false};
};

class CppHttplibWsTransport final : public IWsTransport {
public:
    CppHttplibWsTransport(std::shared_ptr<IProxyResolver> resolver,
                          std::vector<ProxyAuthFactory> proxy_auths)
        : resolver_(std::move(resolver)), proxy_auths_(std::move(proxy_auths)) {}

    std::unique_ptr<IWsSession> connect(const WsConnectOptions& opts) override {
        Url u = parse_url(opts.url);
        if (u.scheme != "ws" && u.scheme != "wss") {
            throw Error(ErrorCode::WsConnectFailed, "link url must be ws:// or wss://");
        }
        httplib::Headers headers{{"User-Agent", "epl-link/0.1"}};
        if (!opts.subprotocol.empty()) {
            headers.emplace("Sec-WebSocket-Protocol", opts.subprotocol);
        }
        auto ws = std::make_unique<httplib::ws::WebSocketClient>(opts.url, headers);
        if (!ws->is_valid()) {
            throw Error(ErrorCode::WsConnectFailed,
                        "invalid websocket url " + safe_url_for_error(opts.url));
        }
        ws->set_connection_timeout(std::chrono::milliseconds(opts.connect_timeout_ms));
        ws->set_read_timeout(std::chrono::milliseconds(opts.connect_timeout_ms));
        ws->set_write_timeout(std::chrono::seconds(20));
        if (u.tls()) {
            ws->enable_server_certificate_verification(true);
            ws->enable_server_hostname_verification(true);
            if (!opts.ca_bundle_path.empty()) {
                ws->set_ca_cert_path(opts.ca_bundle_path);
            }
        }

        auto tunnel_error = std::make_shared<std::string>();
        ProxyDecision d = decide_proxy(opts.url, resolver_.get(), proxy_auths_);
        bool all_direct = std::all_of(d.routes.begin(), d.routes.end(),
                                      [](const ProxyRoute& r) { return r.direct; });
        if (!all_direct) {
            ws->set_socket_factory(
                [d, host = u.host, port = static_cast<uint16_t>(std::stoi(u.port)),
                 t = opts.connect_timeout_ms, tunnel_error](httplib::Error& e) -> socket_t {
                    try {
                        return open_proxy_tunnel(host, port, d, t);
                    } catch (const std::exception& x) {
                        *tunnel_error = x.what();
                        e = httplib::Error::ProxyConnection;
                        return INVALID_SOCKET;
                    }
                });
        }

        auto res = ws->connect();
        if (!res) {
            std::string why = tunnel_error->empty() ? httplib::to_string(res.error()) : *tunnel_error;
            if (res.status() != -1) why += " (HTTP " + std::to_string(res.status()) + ")";
            throw Error(ErrorCode::WsConnectFailed,
                        "websocket connect " + safe_url_for_error(opts.url) + ": " + why);
        }
        if (!opts.subprotocol.empty() && ws->subprotocol() != opts.subprotocol) {
            ws->abort_socket();
            throw Error(ErrorCode::WsConnectFailed,
                        "websocket server did not negotiate required subprotocol");
        }
        ws->set_read_timeout(std::chrono::seconds(30));
        return std::make_unique<CppHttplibWsSession>(std::move(ws));
    }

private:
    std::shared_ptr<IProxyResolver> resolver_;
    std::vector<ProxyAuthFactory> proxy_auths_;
};

}  // namespace

std::unique_ptr<IWsTransport> make_httplib_ws_transport(
    std::shared_ptr<IProxyResolver> resolver,
    std::vector<ProxyAuthFactory> proxy_auths) {
    return std::make_unique<CppHttplibWsTransport>(std::move(resolver), std::move(proxy_auths));
}

}  // namespace datazoo::link::node
