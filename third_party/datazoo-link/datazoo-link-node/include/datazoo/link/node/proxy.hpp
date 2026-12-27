#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace datazoo::link::core {}
namespace datazoo::link::node {

using namespace ::datazoo::link::core;

enum class ProxyOrigin {
    Configured,  // Explicit admin/user proxy or HTTPS_PROXY -> SSPI/Basic allowed
    Pac,         // Administrator-configured PAC script -> SSPI allowed
    Discovered,  // Auto-discovered WPAD -> NEVER send Windows SSPI/NTLM credentials!
};

// Returns true strictly for Configured and Pac; NEVER for Discovered (WPAD).
constexpr bool proxy_origin_allows_sspi(ProxyOrigin origin) noexcept {
    return origin == ProxyOrigin::Configured || origin == ProxyOrigin::Pac;
}

struct ProxyEndpoint {
    std::string host;
    uint16_t port = 0;
    ProxyOrigin origin = ProxyOrigin::Discovered;  // Fail closed by default

    std::string str() const;
    bool operator==(const ProxyEndpoint& o) const noexcept {
        return host == o.host && port == o.port;  // origin is policy, not identity
    }
};

struct ProxyRoute {
    bool direct = true;
    ProxyEndpoint proxy;

    static ProxyRoute via(ProxyEndpoint ep) { return ProxyRoute{false, std::move(ep)}; }
    bool operator==(const ProxyRoute&) const noexcept = default;
};

class IProxyAuthenticator {
public:
    virtual ~IProxyAuthenticator() = default;
    // Given Proxy-Authenticate challenges from HTTP 407, returns next Proxy-Authorization
    // value or nullopt when no credentials can/should be offered.
    virtual std::optional<std::string> respond(const ProxyEndpoint& proxy,
                                               const std::vector<std::string>& challenges) = 0;
    virtual std::string scheme() const = 0;
    virtual std::string declined_reason() const { return {}; }
};

using ProxyAuthFactory = std::function<std::unique_ptr<IProxyAuthenticator>(const ProxyEndpoint&)>;

class IProxyResolver {
public:
    virtual ~IProxyResolver() = default;
    // Returns ordered routes to attempt for https:// or wss:// URL. Loopback always resolves DIRECT.
    virtual std::vector<ProxyRoute> resolve(std::string_view url) const = 0;
    virtual std::string source_name() const = 0;
};

// Loopback / NO_PROXY check (supports exact hosts, domain suffixes, wildcard *, and IPv4 CIDR).
bool proxy_bypass(std::string_view host, std::string_view no_proxy);

struct EnvProxy {
    std::optional<ProxyEndpoint> proxy;
    std::string user;
    std::string password;
    std::string no_proxy;
    std::string error;  // Safe description without echoing credentials or raw URL
};

// Parses proxy URL ("http://[user:pass@]host[:port][/]" or "host:port").
// Throws Error(ProxyInvalid) WITHOUT echoing the input value.
EnvProxy parse_proxy_url(std::string_view value);
EnvProxy env_proxy();

// Resolves HTTPS_PROXY / NO_PROXY with loopback always DIRECT.
std::unique_ptr<IProxyResolver> make_env_proxy_resolver();

// Basic proxy authenticator (cleanses credentials on destruction).
std::unique_ptr<IProxyAuthenticator> make_basic_proxy_auth(std::string user, std::string password);

// Wraps an SSPI / Negotiate / NTLM authenticator so ProxyOrigin::Discovered (WPAD)
// is unconditionally refused BEFORE the inner authenticator is ever invoked.
std::unique_ptr<IProxyAuthenticator> make_origin_guarded_sspi_auth(
    std::unique_ptr<IProxyAuthenticator> inner,
    std::string scheme_label = "Negotiate/NTLM");

// Injectable stream interface for the HTTP CONNECT 407 handshake state machine.
class IConnectStream {
public:
    virtual ~IConnectStream() = default;
    virtual bool send_all(std::string_view data) = 0;
    // Reads up to max_bytes into buf; returns bytes read (0 on EOF/closed, < 0 on error/timeout).
    virtual int64_t read_some(char* buf, size_t max_bytes, int timeout_ms) = 0;
    virtual bool reconnect(int timeout_ms) = 0;
};

struct ProxyDecision {
    std::vector<ProxyRoute> routes;
    std::string source;
    std::vector<ProxyAuthFactory> authenticators;
};

ProxyDecision decide_proxy(std::string_view url,
                           const IProxyResolver* resolver = nullptr,
                           const std::vector<ProxyAuthFactory>& extra_auths = {});

// Executes the HTTP CONNECT (plus up to 8 rounds of 407 auth) on an IConnectStream.
// Throws Error(ProxyAuthRefused / ProxyWpadDenied / ProxyConnectFailed / ProxyTimeout)
// without ever leaking credentials.
void run_connect_handshake(IConnectStream& stream,
                           const ProxyEndpoint& proxy,
                           std::string_view target_host,
                           uint16_t target_port,
                           std::string_view source,
                           const std::vector<ProxyAuthFactory>& auth_factories,
                           int timeout_ms);

#ifdef _WIN32
using SocketHandle = unsigned long long;
#else
using SocketHandle = int;
#endif

// Opens a direct TCP connection or authenticated HTTP CONNECT tunnel along decision routes.
SocketHandle open_proxy_tunnel(std::string_view host,
                               uint16_t port,
                               const ProxyDecision& decision,
                               int timeout_ms);

}  // namespace datazoo::link::node
