#include "datazoo/link/node/proxy.hpp"

#include <httplib.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <type_traits>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::node {

using namespace ::datazoo::link::core;

static_assert(std::is_same_v<SocketHandle, socket_t>, "SocketHandle must match cpp-httplib socket_t");

std::string ProxyEndpoint::str() const {
    if (host.find(':') != std::string::npos && !host.empty() && host.front() != '[') {
        return "[" + host + "]:" + std::to_string(port);
    }
    return host + ":" + std::to_string(port);
}

namespace {

std::string scheme_of(std::string_view challenge) {
    auto sp = challenge.find_first_of(" \t");
    return trim(challenge.substr(0, sp));
}

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Strict RFC 3986 percent-decoding (preserves literal '+' unlike form decoding).
std::string rfc3986_decode(std::string_view v) {
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '%' && i + 2 < v.size()) {
            int hi = hex_val(v[i + 1]);
            int lo = hex_val(v[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(v[i]);
    }
    return out;
}

// Strictly parses an exact IPv4 address (exactly 4 octets consuming the full string).
bool parse_ipv4(std::string_view s, uint32_t& out) noexcept {
    if (s.empty()) return false;
    uint32_t val = 0;
    int parts = 0;
    size_t i = 0;
    while (parts < 4) {
        size_t dot = s.find('.', i);
        if (parts < 3 && dot == std::string_view::npos) return false;
        if (parts == 3 && dot != std::string_view::npos) return false;
        if (dot == std::string_view::npos) dot = s.size();
        std::string_view seg = s.substr(i, dot - i);
        if (seg.empty() || seg.size() > 3) return false;
        uint32_t octet = 0;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
            octet = octet * 10 + static_cast<uint32_t>(c - '0');
        }
        if (octet > 255) return false;
        val = (val << 8) | octet;
        ++parts;
        i = dot + 1;
    }
    out = val;
    return true;
}

bool match_ipv4_cidr(std::string_view host, std::string_view entry) noexcept {
    auto slash = entry.find('/');
    if (slash == std::string_view::npos) return false;
    uint32_t ip = 0;
    uint32_t net = 0;
    if (!parse_ipv4(host, ip) || !parse_ipv4(entry.substr(0, slash), net)) return false;
    std::string_view prefix_str = entry.substr(slash + 1);
    if (prefix_str.empty() || prefix_str.size() > 2) return false;
    uint32_t prefix = 0;
    for (char c : prefix_str) {
        if (c < '0' || c > '9') return false;
        prefix = prefix * 10 + static_cast<uint32_t>(c - '0');
    }
    if (prefix > 32) return false;
    if (prefix == 0) return true;
    uint32_t mask = (prefix == 32) ? 0xFFFFFFFFu : (~((1u << (32 - prefix)) - 1u));
    return (ip & mask) == (net & mask);
}

std::string bare_host(std::string_view h) {
    if (h.size() > 1 && h.front() == '[' && h.back() == ']') {
        return std::string(h.substr(1, h.size() - 2));
    }
    return std::string(h);
}

bool is_safe_connect_host(std::string_view host) noexcept {
    if (host.empty()) return false;
    for (unsigned char c : host) {
        if (c <= 0x20 || c == 0x7f || c == '\\' || c == '/' || c == '?' || c == '#' || c == '@') {
            return false;
        }
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == ':' || c == '[' || c == ']')) {
            return false;
        }
    }
    if (host.front() == '[') {
        if (host.size() < 3 || host.back() != ']') return false;
    } else if (host.find_first_of("[]") != std::string_view::npos) {
        return false;
    }
    return true;
}

bool is_safe_header_value(std::string_view v) noexcept {
    for (unsigned char c : v) {
        if (c == '\r' || c == '\n' || c == '\0') return false;
    }
    return true;
}

bool is_strict_digits(std::string_view s) noexcept {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

class BasicProxyAuth final : public IProxyAuthenticator {
public:
    BasicProxyAuth(std::string user, std::string pass)
        : user_(std::move(user)), pass_(std::move(pass)) {}

    ~BasicProxyAuth() override {
        cleanse(user_);
        cleanse(pass_);
    }

    std::optional<std::string> respond(const ProxyEndpoint&,
                                       const std::vector<std::string>& challenges) override {
        if (sent_) return std::nullopt;
        for (const auto& c : challenges) {
            if (iequals(scheme_of(c), "Basic")) {
                sent_ = true;
                std::string plain = user_ + ":" + pass_;
                std::string hdr = "Basic " + b64std_encode(plain);
                cleanse(plain);
                return hdr;
            }
        }
        return std::nullopt;
    }

    std::string scheme() const override { return sent_ ? "Basic" : ""; }

private:
    std::string user_;
    std::string pass_;
    bool sent_ = false;
};

class OriginGuardedSspiAuth final : public IProxyAuthenticator {
public:
    OriginGuardedSspiAuth(std::unique_ptr<IProxyAuthenticator> inner, std::string scheme_label)
        : inner_(std::move(inner)), scheme_label_(std::move(scheme_label)) {}

    std::optional<std::string> respond(const ProxyEndpoint& proxy,
                                       const std::vector<std::string>& challenges) override {
        if (!proxy_origin_allows_sspi(proxy.origin)) {
            wpad_denied_ = true;
            declined_ = "proxy was auto-discovered via WPAD; SSPI/Negotiate/NTLM credentials are refused";
            return std::nullopt;
        }
        if (!inner_) {
            declined_ = "no SSPI authenticator available";
            return std::nullopt;
        }
        auto resp = inner_->respond(proxy, challenges);
        if (!resp) {
            declined_ = inner_->declined_reason();
        }
        return resp;
    }

    std::string scheme() const override {
        return inner_ ? inner_->scheme() : scheme_label_;
    }

    std::string declined_reason() const override { return declined_; }
    bool wpad_denied() const noexcept { return wpad_denied_; }

private:
    std::unique_ptr<IProxyAuthenticator> inner_;
    std::string scheme_label_;
    std::string declined_;
    bool wpad_denied_ = false;
};

class EnvProxyResolver final : public IProxyResolver {
public:
    std::vector<ProxyRoute> resolve(std::string_view url) const override {
        Url u = parse_url(url);
        EnvProxy env = env_proxy();
        cleanse(env.user);
        cleanse(env.password);
        if (proxy_bypass(u.host, env.no_proxy) || proxy_bypass(bare_host(u.host), env.no_proxy)) {
            return {ProxyRoute{true, {}}};
        }
        if (!env.error.empty()) {
            throw Error(ErrorCode::ProxyInvalid, env.error);
        }
        if (env.proxy) {
            ProxyEndpoint ep = *env.proxy;
            ep.origin = ProxyOrigin::Configured;
            return {ProxyRoute::via(std::move(ep))};
        }
        return {ProxyRoute{true, {}}};
    }

    std::string source_name() const override { return "environment"; }
};

struct ProxyResponse {
    int status = 0;
    std::string reason;
    std::vector<std::pair<std::string, std::string>> headers;
    bool reusable = false;

    std::vector<std::string> all(std::string_view name) const {
        std::vector<std::string> out;
        for (const auto& [k, v] : headers) {
            if (k == name) out.push_back(v);
        }
        return out;
    }

    std::string get(std::string_view name) const {
        for (const auto& [k, v] : headers) {
            if (k == name) return v;
        }
        return {};
    }
};

using SteadyClock = std::chrono::steady_clock;

int remaining_ms(SteadyClock::time_point deadline) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now()).count();
    return ms > 0 ? static_cast<int>(ms) : 0;
}

bool read_exact(IConnectStream& s, char* buf, size_t n, SteadyClock::time_point deadline) {
    while (n > 0) {
        int left = remaining_ms(deadline);
        if (left <= 0) return false;
        int64_t r = s.read_some(buf, n, left);
        if (r <= 0) return false;
        buf += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

bool read_line(IConnectStream& s, std::string& line, size_t& budget, SteadyClock::time_point deadline) {
    line.clear();
    char c = 0;
    while (budget > 0) {
        if (!read_exact(s, &c, 1, deadline)) return false;
        --budget;
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        line.push_back(c);
    }
    return false;
}

std::optional<ProxyResponse> read_proxy_response(IConnectStream& s, SteadyClock::time_point deadline) {
    ProxyResponse r;
    size_t budget = 64 * 1024;
    std::string line;
    if (!read_line(s, line, budget, deadline)) return std::nullopt;
    auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    if (line.rfind("HTTP/1.", 0) != 0 || line.size() < 12 ||
        (line[7] != '0' && line[7] != '1') || line[8] != ' ' ||
        !is_digit(line[9]) || !is_digit(line[10]) || !is_digit(line[11]) ||
        (line.size() > 12 && line[12] != ' ')) {
        return std::nullopt;
    }
    bool http11 = (line[7] == '1');
    r.status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
    r.reason = line.size() > 13 ? trim(line.substr(13)) : std::string();
    for (;;) {
        if (!read_line(s, line, budget, deadline)) return std::nullopt;
        if (line.empty()) break;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        r.headers.emplace_back(lower(trim(line.substr(0, colon))), trim(line.substr(colon + 1)));
    }
    std::string conn = lower(r.get("connection") + "," + r.get("proxy-connection"));
    bool keep = http11 ? conn.find("close") == std::string::npos : conn.find("keep-alive") != std::string::npos;
    if (r.status / 100 == 2) {
        r.reusable = true;
        return r;
    }
    // Do not mark responses with Transfer-Encoding reusable (forces clean reconnect).
    if (!r.all("transfer-encoding").empty()) {
        r.reusable = false;
        return r;
    }
    auto cls = r.all("content-length");
    bool known = false;
    if (cls.size() == 1 && is_strict_digits(cls[0]) && cls[0].size() <= 7) {
        long long n = std::stoll(cls[0]);
        if (n >= 0 && n <= (1 << 20)) {
            std::string body(static_cast<size_t>(n), '\0');
            known = (n == 0) || read_exact(s, body.data(), body.size(), deadline);
        }
    } else if (cls.empty() && (r.status == 204 || r.status == 304)) {
        known = true;
    }
    r.reusable = keep && known;
    return r;
}

std::string format_offered_schemes(const std::vector<std::string>& challenges) {
    std::string out;
    for (const auto& c : challenges) {
        std::string s = scheme_of(c).substr(0, 32);
        if (s.empty() || out.find(s) != std::string::npos) continue;
        if (!out.empty()) out += ", ";
        out += s;
    }
    return out.empty() ? "no scheme" : out;
}

socket_t tcp_connect(std::string_view host, uint16_t port, int timeout_ms, std::string& why) {
    auto err = httplib::Error::Success;
    time_t sec = timeout_ms / 1000;
    time_t usec = (timeout_ms % 1000) * 1000;
    socket_t s = httplib::detail::create_client_socket(
        bare_host(host), std::string(), static_cast<int>(port), AF_UNSPEC,
        CPPHTTPLIB_TCP_NODELAY, false, nullptr, sec, usec, sec, usec, sec, usec,
        std::string(), err);
    if (s == INVALID_SOCKET) {
        why = httplib::to_string(err == httplib::Error::Success ? httplib::Error::Connection : err);
    }
    return s;
}

class SocketConnectStream final : public IConnectStream {
public:
    SocketConnectStream(std::string host, uint16_t port, socket_t sock)
        : host_(std::move(host)), port_(port), sock_(sock) {}

    ~SocketConnectStream() override {
        if (sock_ != INVALID_SOCKET) {
            httplib::detail::close_socket(sock_);
        }
    }

    socket_t release() noexcept {
        socket_t s = sock_;
        sock_ = INVALID_SOCKET;
        return s;
    }

    bool send_all(std::string_view data) override {
#ifdef MSG_NOSIGNAL
        constexpr int kFlags = MSG_NOSIGNAL;
#else
        constexpr int kFlags = 0;
#endif
        size_t off = 0;
        while (off < data.size()) {
            auto n = httplib::detail::send_socket(sock_, data.data() + off, data.size() - off, kFlags);
            if (n <= 0) return false;
            off += static_cast<size_t>(n);
        }
        return true;
    }

    int64_t read_some(char* buf, size_t max_bytes, int timeout_ms) override {
        if (timeout_ms <= 0) return -1;
        time_t sec = timeout_ms / 1000;
        time_t usec = (timeout_ms % 1000) * 1000;
        if (httplib::detail::select_read(sock_, sec, usec) <= 0) return -1;
        return static_cast<int64_t>(httplib::detail::read_socket(sock_, buf, max_bytes, 0));
    }

    bool reconnect(int timeout_ms) override {
        if (sock_ != INVALID_SOCKET) {
            httplib::detail::close_socket(sock_);
            sock_ = INVALID_SOCKET;
        }
        std::string why;
        sock_ = tcp_connect(host_, port_, timeout_ms, why);
        return sock_ != INVALID_SOCKET;
    }

private:
    std::string host_;
    uint16_t port_;
    socket_t sock_;
};

}  // namespace

namespace {

bool is_short_ipv4_loopback(std::string_view h) noexcept {
    if (h.empty()) return false;
    // Match standard inet_aton component radix rules:
    // 0x/0X prefix -> hex, leading '0' -> octal (rejects 8/9), else decimal.
    uint32_t parts[4] = {};
    int count = 0;
    size_t i = 0;
    while (i <= h.size()) {
        if (count == 4) return false;
        size_t dot = h.find('.', i);
        if (dot == std::string_view::npos) dot = h.size();
        std::string_view seg = h.substr(i, dot - i);
        if (seg.empty()) return false;

        uint32_t base = 10;
        size_t idx = 0;
        if (seg.size() >= 2 && seg[0] == '0' && (seg[1] == 'x' || seg[1] == 'X')) {
            base = 16;
            idx = 2;
            if (idx == seg.size()) return false;
        } else if (seg.size() >= 2 && seg[0] == '0') {
            base = 8;
            idx = 1;
        }

        uint64_t val = 0;
        for (; idx < seg.size(); ++idx) {
            char c = seg[idx];
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
            else if (base == 16 && c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
            else if (base == 16 && c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
            else return false;
            if (d >= base) return false;
            val = val * base + d;
            if (val > 0xFFFFFFFFULL) return false;
        }
        parts[count++] = static_cast<uint32_t>(val);
        if (dot == h.size()) break;
        i = dot + 1;
    }
    if (count == 1) return (parts[0] & 0xFF000000u) == 0x7F000000u;
    if (count == 2) return parts[0] == 127 && parts[1] <= 0xFFFFFFu;
    if (count == 3) return parts[0] == 127 && parts[1] <= 0xFFu && parts[2] <= 0xFFFFu;
    return parts[0] == 127 && parts[1] <= 0xFFu && parts[2] <= 0xFFu && parts[3] <= 0xFFu;
}

bool is_loopback_host(std::string_view host) noexcept {
    std::string h = lower(bare_host(host));
    if (h == "localhost" || h == "localhost.") return true;

    struct in6_addr addr6{};
    if (inet_pton(AF_INET6, h.c_str(), &addr6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&addr6)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&addr6)) {
            const uint8_t* b = reinterpret_cast<const uint8_t*>(&addr6);
            if (b[12] == 127) return true;
        }
        return false;
    }

    struct in_addr addr4{};
    if (inet_pton(AF_INET, h.c_str(), &addr4) == 1) {
        uint32_t ip = ntohl(addr4.s_addr);
        return (ip & 0xFF000000u) == 0x7F000000u;
    }
    return is_short_ipv4_loopback(h);
}

}  // namespace

bool proxy_bypass(std::string_view host, std::string_view no_proxy) {
    if (is_loopback_host(host)) {
        return true;
    }
    std::string h = lower(bare_host(host));
    for (const auto& entry : split_csv(no_proxy)) {
        std::string d = lower(bare_host(entry));
        if (d == "*") return true;
        if (d.find('/') != std::string::npos) {
            if (match_ipv4_cidr(h, d)) return true;
            continue;
        }
        if (d.rfind("*.", 0) == 0) d = d.substr(1);
        if (h == d ||
            (d.size() > 1 && d[0] == '.' && h.size() > d.size() &&
             h.compare(h.size() - d.size(), d.size(), d) == 0) ||
            (!d.empty() && d[0] != '.' && h.size() > d.size() + 1 &&
             h.compare(h.size() - d.size() - 1, d.size() + 1, "." + d) == 0)) {
            return true;
        }
    }
    return false;
}

EnvProxy parse_proxy_url(std::string_view value) {
    EnvProxy e;
    std::string v = trim(value);
    for (unsigned char c : v) {
        if (c <= 0x20 || c == 0x7f || c == '\\') {
            throw Error(ErrorCode::ProxyInvalid, "proxy URL contains invalid character");
        }
    }
    if (auto sch = v.find("://"); sch != std::string::npos) {
        std::string s = lower(v.substr(0, sch));
        if (s != "http") {
            throw Error(ErrorCode::ProxyInvalid, "unsupported proxy scheme (only http:// is supported)");
        }
        v = v.substr(sch + 3);
    }
    if (auto slash = v.find('/'); slash != std::string::npos) {
        if (v.find_first_not_of('/', slash) != std::string::npos) {
            throw Error(ErrorCode::ProxyInvalid, "proxy URL must not contain a path");
        }
        v = v.substr(0, slash);
    }
    if (auto at = v.rfind('@'); at != std::string::npos) {
        std::string ui = v.substr(0, at);
        v = v.substr(at + 1);
        auto colon = ui.find(':');
        e.user = rfc3986_decode(ui.substr(0, colon));
        if (colon != std::string::npos) {
            e.password = rfc3986_decode(ui.substr(colon + 1));
        }
        cleanse(ui);
    }
    ProxyEndpoint ep;
    std::string port;
    if (!v.empty() && v[0] == '[') {
        auto close = v.find(']');
        if (close == std::string::npos) throw Error(ErrorCode::ProxyInvalid, "proxy address: malformed IPv6 host");
        ep.host = v.substr(0, close + 1);
        if (close + 1 < v.size()) {
            if (v[close + 1] != ':') throw Error(ErrorCode::ProxyInvalid, "proxy address: malformed host");
            port = v.substr(close + 2);
        }
    } else {
        if (v.find_first_of("[]") != std::string::npos) {
            throw Error(ErrorCode::ProxyInvalid, "proxy address: invalid brackets in host");
        }
        auto colon = v.find(':');
        ep.host = v.substr(0, colon);
        if (colon != std::string::npos) port = v.substr(colon + 1);
    }
    for (unsigned char c : ep.host) {
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == ':' || c == '[' || c == ']')) {
            throw Error(ErrorCode::ProxyInvalid, "proxy address: invalid host name");
        }
    }
    if (ep.host.empty() || ep.host == "[]") {
        throw Error(ErrorCode::ProxyInvalid, "proxy address: missing host");
    }
    if (port.empty()) {
        ep.port = 80;
    } else {
        if (port.size() > 5 || !is_strict_digits(port)) {
            throw Error(ErrorCode::ProxyInvalid, "proxy address: invalid port");
        }
        int p = std::stoi(port);
        if (p < 1 || p > 65535) throw Error(ErrorCode::ProxyInvalid, "proxy address: port out of range");
        ep.port = static_cast<uint16_t>(p);
    }
    ep.origin = ProxyOrigin::Discovered;  // callers explicitly promote Configured/Pac
    e.proxy = ep;
    return e;
}

EnvProxy env_proxy() {
    EnvProxy e;
    std::string v = env_or("HTTPS_PROXY", env_or("https_proxy"));
    if (!trim(v).empty()) {
        try {
            e = parse_proxy_url(v);
        } catch (const Error& x) {
            e = EnvProxy{};
            e.error = std::string("HTTPS_PROXY: ") + x.what();
        }
        cleanse(v);
    }
    e.no_proxy = env_or("NO_PROXY", env_or("no_proxy"));
    return e;
}

std::unique_ptr<IProxyResolver> make_env_proxy_resolver() {
    return std::make_unique<EnvProxyResolver>();
}

std::unique_ptr<IProxyAuthenticator> make_basic_proxy_auth(std::string user, std::string password) {
    return std::make_unique<BasicProxyAuth>(std::move(user), std::move(password));
}

std::unique_ptr<IProxyAuthenticator> make_origin_guarded_sspi_auth(
    std::unique_ptr<IProxyAuthenticator> inner,
    std::string scheme_label) {
    return std::make_unique<OriginGuardedSspiAuth>(std::move(inner), std::move(scheme_label));
}

ProxyDecision decide_proxy(std::string_view url,
                           const IProxyResolver* resolver,
                           const std::vector<ProxyAuthFactory>& extra_auths) {
    Url u = parse_url(url);
    ProxyDecision d;
    EnvProxy env = env_proxy();
    if (proxy_bypass(u.host, env.no_proxy) || proxy_bypass(bare_host(u.host), env.no_proxy)) {
        cleanse(env.user);
        cleanse(env.password);
        d.source = "environment (NO_PROXY) or loopback";
        return d;
    }
    if (!env.error.empty()) {
        cleanse(env.user);
        cleanse(env.password);
        throw Error(ErrorCode::ProxyInvalid, env.error);
    }
    if (env.proxy) {
        d.source = "environment (HTTPS_PROXY)";
        ProxyEndpoint ep = *env.proxy;
        ep.origin = ProxyOrigin::Configured;
        d.routes.push_back(ProxyRoute::via(std::move(ep)));
        d.authenticators = extra_auths;
        if (!env.user.empty() || !env.password.empty()) {
            d.authenticators.push_back(
                [user = std::move(env.user), pw = std::move(env.password)](const ProxyEndpoint&) {
                    return make_basic_proxy_auth(user, pw);
                });
        }
        return d;
    }
    cleanse(env.user);
    cleanse(env.password);
    if (resolver) {
        std::string q(url);
        if (u.scheme == "wss") q = "https" + q.substr(3);
        else if (u.scheme == "ws") q = "http" + q.substr(2);
        d.routes = resolver->resolve(q);
        d.source = resolver->source_name();
        d.authenticators = extra_auths;
        return d;
    }
    d.source = "default";
    return d;
}

void run_connect_handshake(IConnectStream& stream,
                           const ProxyEndpoint& proxy,
                           std::string_view target_host,
                           uint16_t target_port,
                           std::string_view source,
                           const std::vector<ProxyAuthFactory>& auth_factories,
                           int timeout_ms) {
    if (!is_safe_connect_host(target_host) || target_port == 0) {
        throw Error(ErrorCode::ProxyInvalid, "invalid CONNECT target host or port");
    }
    std::string target = (target_host.find(':') != std::string_view::npos && target_host.front() != '['
                              ? "[" + std::string(target_host) + "]"
                              : std::string(target_host)) +
                         ":" + std::to_string(target_port);
    std::string via = " (" + proxy.str() + " -> " + target + ", proxy from " + std::string(source) + ")";
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);

    std::vector<std::unique_ptr<IProxyAuthenticator>> auths;
    if (proxy_origin_allows_sspi(proxy.origin)) {
        for (const auto& f : auth_factories) {
            if (f) {
                if (auto a = f(proxy)) auths.push_back(std::move(a));
            }
        }
    }

    IProxyAuthenticator* active = nullptr;
    std::optional<std::string> authz;
    for (int round = 0; round < 8; ++round) {
        if (authz && !is_safe_header_value(*authz)) {
            cleanse(*authz);
            throw Error(ErrorCode::ProxyInvalid, "authenticator returned unsafe header value");
        }
        std::string req = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target +
                          "\r\nUser-Agent: epl-link/0.1\r\nProxy-Connection: Keep-Alive\r\n";
        if (authz) {
            req += "Proxy-Authorization: " + *authz + "\r\n";
        }
        req += "\r\n";
        bool sent = stream.send_all(req);
        cleanse(req);
        if (authz) cleanse(*authz);
        if (!sent) {
            throw Error(ErrorCode::ProxyConnectFailed, "proxy closed the connection" + via);
        }
        auto res = read_proxy_response(stream, deadline);
        if (!res) {
            if (remaining_ms(deadline) <= 0) {
                throw Error(ErrorCode::ProxyTimeout, "proxy CONNECT timed out" + via);
            }
            throw Error(ErrorCode::ProxyConnectFailed, "proxy sent invalid answer to CONNECT" + via);
        }
        if (res->status / 100 == 2) {
            spdlog::debug("proxy: CONNECT tunnel established to {} via {}", target, proxy.str());
            return;
        }
        if (res->status != 407) {
            throw Error(ErrorCode::ProxyConnectFailed,
                        "proxy refused CONNECT " + std::to_string(res->status) + via);
        }
        auto challenges = res->all("proxy-authenticate");
        // Hard boundary guard: NEVER send ANY credentials to a WPAD-discovered proxy.
        if (proxy.origin == ProxyOrigin::Discovered) {
            throw Error(ErrorCode::ProxyWpadDenied,
                        "proxy requires authentication (offers " +
                            format_offered_schemes(challenges) +
                            "), and proxy was auto-discovered via WPAD; credentials refused" + via);
        }
        std::optional<std::string> next;
        if (active) {
            next = active->respond(proxy, challenges);
            if (!next) {
                throw Error(ErrorCode::ProxyAuthRefused,
                            "proxy refused " + active->scheme() + " credentials (offers " +
                                format_offered_schemes(challenges) + ")" + via);
            }
        } else {
            bool any_wpad_denied = false;
            std::string declined;
            for (const auto& a : auths) {
                next = a->respond(proxy, challenges);
                if (next) {
                    active = a.get();
                    break;
                }
                if (auto* guarded = dynamic_cast<OriginGuardedSspiAuth*>(a.get())) {
                    if (guarded->wpad_denied()) any_wpad_denied = true;
                }
                if (!a->declined_reason().empty()) {
                    if (!declined.empty()) declined += "; ";
                    declined += a->declined_reason();
                }
            }
            if (!next) {
                ErrorCode code = any_wpad_denied ? ErrorCode::ProxyWpadDenied : ErrorCode::ProxyAuthRefused;
                std::string msg = "proxy requires authentication (offers " +
                                  format_offered_schemes(challenges) + "), and " +
                                  (declined.empty() ? "no credentials are configured" : declined) + via;
                throw Error(code, std::move(msg));
            }
        }
        if (!res->reusable) {
            if (authz) {
                throw Error(ErrorCode::ProxyAuthRefused,
                            "proxy closed connection during " + active->scheme() + " authentication" + via);
            }
            int left = remaining_ms(deadline);
            if (left <= 0 || !stream.reconnect(left)) {
                throw Error(ErrorCode::ProxyConnectFailed, "cannot reconnect to proxy" + via);
            }
        }
        authz = std::move(next);
    }
    throw Error(ErrorCode::ProxyAuthRefused, "proxy authentication did not complete" + via);
}

SocketHandle open_proxy_tunnel(std::string_view host,
                               uint16_t port,
                               const ProxyDecision& decision,
                               int timeout_ms) {
    std::vector<ProxyRoute> routes = decision.routes;
    if (routes.empty()) {
        routes.push_back(ProxyRoute{true, {}});
    }
    std::string errors;
    for (const auto& r : routes) {
        if (r.direct) {
            std::string why;
            socket_t s = tcp_connect(host, port, timeout_ms, why);
            if (s != INVALID_SOCKET) return s;
            if (!errors.empty()) errors += "; ";
            errors += "direct: " + why;
            continue;
        }
        std::string why;
        socket_t s = tcp_connect(r.proxy.host, r.proxy.port, timeout_ms, why);
        if (s == INVALID_SOCKET) {
            if (!errors.empty()) errors += "; ";
            errors += "cannot reach proxy " + r.proxy.str() + " (" + why + ")";
            continue;
        }
        SocketConnectStream stream(r.proxy.host, r.proxy.port, s);
        run_connect_handshake(stream, r.proxy, host, port, decision.source,
                              decision.authenticators, timeout_ms);
        return stream.release();
    }
    throw Error(ErrorCode::ProxyConnectFailed, errors.empty() ? "no route to host" : errors);
}

}  // namespace datazoo::link::node
