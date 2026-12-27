#include "datazoo/link/node/http_client.hpp"

#include <httplib.h>

#include <algorithm>
#include <chrono>

#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::node {

using namespace ::datazoo::link::core;

namespace {

void apply_plain_http_proxy(httplib::Client& cli, const Url& u) {
    std::string p = env_or("HTTP_PROXY", env_or("http_proxy"));
    if (p.empty() || proxy_bypass(u.host, env_or("NO_PROXY", env_or("no_proxy")))) return;
    EnvProxy e = parse_proxy_url(p);
    if (e.proxy) {
        cli.set_proxy(e.proxy->host, static_cast<int>(e.proxy->port));
        if (!e.user.empty()) {
            cli.set_proxy_basic_auth(e.user, e.password);
        }
    }
}

class CppHttplibClient final : public IHttpClient {
public:
    CppHttplibClient(std::shared_ptr<IProxyResolver> resolver,
                     std::vector<ProxyAuthFactory> proxy_auths)
        : resolver_(std::move(resolver)), proxy_auths_(std::move(proxy_auths)) {}

    HttpResponse send(const HttpRequest& rq) override {
        Url u = parse_url(rq.url);
        if (u.scheme != "http" && u.scheme != "https") {
            throw Error(ErrorCode::InvalidArgument, "unsupported HTTP scheme");
        }
        httplib::Client cli(u.scheme + "://" + u.host + ":" + u.port);
        const auto timeout = std::chrono::milliseconds(rq.timeout_ms);
        cli.set_connection_timeout(timeout);
        cli.set_read_timeout(timeout);
        cli.set_write_timeout(timeout);
        cli.set_payload_max_length(rq.max_body);
        cli.set_follow_location(false);
        cli.set_keep_alive(false);
        cli.set_path_encode(false);
        if (u.tls()) {
            cli.enable_server_certificate_verification(true);
            cli.enable_server_hostname_verification(true);
            if (!rq.ca_bundle_path.empty()) {
                cli.set_ca_cert_path(rq.ca_bundle_path);
            }
        }

        std::string tunnel_error;
        if (!rq.connect_ip.empty()) {
            cli.set_hostname_addr_map({{u.host, rq.connect_ip}});
        } else if (!u.tls()) {
            apply_plain_http_proxy(cli, u);
        } else {
            ProxyDecision d = decide_proxy(rq.url, resolver_.get(), proxy_auths_);
            bool all_direct = std::all_of(d.routes.begin(), d.routes.end(),
                                          [](const ProxyRoute& r) { return r.direct; });
            if (!all_direct) {
                cli.set_socket_factory(
                    [d, host = u.host, port = static_cast<uint16_t>(std::stoi(u.port)),
                     t = rq.timeout_ms, &tunnel_error](httplib::Error& e) -> socket_t {
                        try {
                            return open_proxy_tunnel(host, port, d, t);
                        } catch (const std::exception& x) {
                            tunnel_error = x.what();
                            e = httplib::Error::ProxyConnection;
                            return INVALID_SOCKET;
                        }
                    });
            }
        }

        httplib::Headers headers{{"User-Agent", "epl-gateway/0.1"}};
        std::string ctype;
        for (const auto& [k, v] : rq.headers) {
            if (iequals(k, "Content-Type")) ctype = v;
            else headers.emplace(k, v);
        }
        if (ctype.empty()) ctype = "application/octet-stream";

        httplib::Result res;
        if (rq.method == "GET") res = cli.Get(u.target, headers);
        else if (rq.method == "HEAD") res = cli.Head(u.target, headers);
        else if (rq.method == "POST") res = cli.Post(u.target, headers, rq.body, ctype);
        else if (rq.method == "PATCH") res = cli.Patch(u.target, headers, rq.body, ctype);
        else if (rq.method == "PUT") res = cli.Put(u.target, headers, rq.body, ctype);
        else if (rq.method == "DELETE") res = cli.Delete(u.target, headers, rq.body, ctype);
        else throw Error(ErrorCode::InvalidArgument, "unsupported HTTP method");

        if (!res) {
            throw HttpTransportError("http " + rq.method + " " + safe_url_for_error(rq.url) + ": " +
                                     (tunnel_error.empty() ? httplib::to_string(res.error()) : tunnel_error));
        }

        HttpResponse out;
        out.status = res->status;
        for (const auto& [k, v] : res->headers) {
            out.headers[lower(k)] = v;
            if (iequals(k, "Set-Cookie")) out.set_cookies.push_back(v);
        }
        out.body = std::move(res->body);
        return out;
    }

private:
    std::shared_ptr<IProxyResolver> resolver_;
    std::vector<ProxyAuthFactory> proxy_auths_;
};

}  // namespace

std::unique_ptr<IHttpClient> make_httplib_http_client(
    std::shared_ptr<IProxyResolver> resolver,
    std::vector<ProxyAuthFactory> proxy_auths) {
    return std::make_unique<CppHttplibClient>(std::move(resolver), std::move(proxy_auths));
}

}  // namespace datazoo::link::node
