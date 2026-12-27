#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "datazoo/link/node/proxy.hpp"

namespace datazoo::link::core {}
namespace datazoo::link::node {

using namespace ::datazoo::link::core;

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    int timeout_ms = 10000;
    size_t max_body = 8u << 20;
    std::string connect_ip;      // Optional SSRF-pinned IP; bypasses proxy
    std::string ca_bundle_path;  // Optional custom corporate/test root CA; hostname verify ALWAYS on
};

struct HttpResponse {
    int status = 0;
    std::map<std::string, std::string> headers;  // lower-case header names
    std::vector<std::string> set_cookies;
    std::string body;

    std::string header(std::string_view lower_name) const {
        auto it = headers.find(std::string(lower_name));
        return it == headers.end() ? std::string() : it->second;
    }
};

class IHttpClient {
public:
    virtual ~IHttpClient() = default;
    // Throws HttpTransportError on transport failures. HTTP 4xx/5xx responses are returned.
    virtual HttpResponse send(const HttpRequest& req) = 0;
};

// Concrete adapter backed by cpp-httplib (TLS cert + hostname verify ALWAYS enabled).
std::unique_ptr<IHttpClient> make_httplib_http_client(
    std::shared_ptr<IProxyResolver> resolver = nullptr,
    std::vector<ProxyAuthFactory> proxy_auths = {});

}  // namespace datazoo::link::node
