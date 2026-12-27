#include "datazoo/link/node/proxy_winhttp.hpp"

#include <cctype>
#include <string>
#include <vector>

#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

#ifdef _WIN32
#define SECURITY_WIN32
#include <windows.h>
#include <winhttp.h>
#include <sspi.h>
#endif

namespace datazoo::link::node {

using namespace ::datazoo::link::core;

namespace {

std::vector<std::string> split_proxy_tokens(std::string_view list) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < list.size()) {
        while (i < list.size() && (list[i] == ';' || std::isspace(static_cast<unsigned char>(list[i])))) {
            ++i;
        }
        size_t start = i;
        while (i < list.size() && list[i] != ';' && !std::isspace(static_cast<unsigned char>(list[i]))) {
            ++i;
        }
        if (i > start) {
            out.emplace_back(list.substr(start, i - start));
        }
    }
    return out;
}

std::string normalize_scheme(std::string_view s) {
    std::string l = lower(std::string(s));
    if (l == "wss") return "https";
    if (l == "ws") return "http";
    return l;
}

}  // namespace

std::vector<ProxyRoute> parse_winhttp_proxy_list(std::string_view list,
                                                 std::string_view bypass,
                                                 std::string_view target_scheme,
                                                 std::string_view target_host,
                                                 ProxyOrigin origin) {
    if (trim(list).empty()) {
        return {ProxyRoute{true, {}}};
    }

    // Check WinHTTP bypass list (semicolon or whitespace separated; "<local>" matches unqualified hosts).
    std::string host_l = lower(std::string(target_host));
    if (!bypass.empty()) {
        for (const auto& raw_entry : split_proxy_tokens(bypass)) {
            std::string entry = lower(raw_entry);
            if (entry == "<local>" && host_l.find('.') == std::string::npos) {
                return {ProxyRoute{true, {}}};
            }
            if (!entry.empty() && entry != "<local>" && proxy_bypass(host_l, entry)) {
                return {ProxyRoute{true, {}}};
            }
        }
    }

    std::string want = normalize_scheme(target_scheme);
    std::vector<ProxyRoute> exact_scheme_routes;
    std::vector<ProxyRoute> generic_routes;
    bool saw_scheme_specific = false;
    bool saw_unsupported_only = false;

    for (const auto& token : split_proxy_tokens(list)) {
        std::string item = token;
        std::string item_scheme;
        if (auto eq = item.find('='); eq != std::string::npos) {
            saw_scheme_specific = true;
            item_scheme = lower(item.substr(0, eq));
            item = trim(item.substr(eq + 1));
            if (item_scheme.empty() || item.empty()) {
                throw Error(ErrorCode::ProxyInvalid, "malformed WinHTTP proxy entry");
            }
            if (item_scheme != want) {
                if (item_scheme == "socks" || item_scheme == "socks4" || item_scheme == "socks5") {
                    saw_unsupported_only = true;
                }
                continue;  // Ignore unrelated scheme entries such as ftp=ftp://...
            }
        }
        // Fail closed on malformed proxy URLs for our target scheme (never fall back to DIRECT).
        EnvProxy ep = parse_proxy_url(item);
        if (!ep.proxy) {
            throw Error(ErrorCode::ProxyInvalid, "malformed WinHTTP proxy endpoint");
        }
        cleanse(ep.user);
        cleanse(ep.password);
        ep.proxy->origin = origin;
        if (item_scheme.empty()) {
            generic_routes.push_back(ProxyRoute::via(*ep.proxy));
        } else {
            exact_scheme_routes.push_back(ProxyRoute::via(*ep.proxy));
        }
    }

    if (!exact_scheme_routes.empty()) return exact_scheme_routes;
    if (!generic_routes.empty()) return generic_routes;
    if (saw_unsupported_only) {
        throw Error(ErrorCode::ProxyInvalid, "unsupported WinHTTP SOCKS proxy configuration");
    }
    if (saw_scheme_specific) {
        return {ProxyRoute{true, {}}};
    }
    throw Error(ErrorCode::ProxyInvalid, "WinHTTP proxy list yielded no valid entries");
}

#ifdef _WIN32
namespace {

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

struct WinHttpHandleGuard {
    HINTERNET h = nullptr;
    ~WinHttpHandleGuard() {
        if (h) WinHttpCloseHandle(h);
    }
};

class WinHttpProxyResolver final : public IProxyResolver {
public:
    std::vector<ProxyRoute> resolve(std::string_view url) const override {
        Url u = parse_url(url);
        if (proxy_bypass(u.host, "")) {
            return {ProxyRoute{true, {}}};
        }
        std::string norm_scheme = normalize_scheme(u.scheme);
        std::string norm_url = norm_scheme + "://" + u.host + ":" + u.port + u.target;

        WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie{};
        if (!WinHttpGetIEProxyConfigForCurrentUser(&ie)) {
            return make_env_proxy_resolver()->resolve(url);
        }
        struct IeGuard {
            WINHTTP_CURRENT_USER_IE_PROXY_CONFIG& cfg;
            ~IeGuard() {
                if (cfg.lpszAutoConfigUrl) GlobalFree(cfg.lpszAutoConfigUrl);
                if (cfg.lpszProxy) GlobalFree(cfg.lpszProxy);
                if (cfg.lpszProxyBypass) GlobalFree(cfg.lpszProxyBypass);
            }
        } guard{ie};

        if (ie.lpszProxy && *ie.lpszProxy) {
            return parse_winhttp_proxy_list(
                wide_to_utf8(ie.lpszProxy),
                ie.lpszProxyBypass ? wide_to_utf8(ie.lpszProxyBypass) : std::string{},
                norm_scheme,
                u.host,
                ProxyOrigin::Configured);
        }

        const bool has_pac = (ie.lpszAutoConfigUrl != nullptr && *ie.lpszAutoConfigUrl != L'\0');
        if (has_pac || ie.fAutoDetect) {
            WinHttpHandleGuard session{WinHttpOpen(L"epl-link/0.1",
                                                   WINHTTP_ACCESS_TYPE_NO_PROXY,
                                                   WINHTTP_NO_PROXY_NAME,
                                                   WINHTTP_NO_PROXY_BYPASS, 0)};
            if (session.h) {
                WINHTTP_AUTOPROXY_OPTIONS opts{};
                ProxyOrigin origin = ProxyOrigin::Discovered;
                if (has_pac) {
                    opts.dwFlags = WINHTTP_AUTOPROXY_CONFIG_URL;
                    opts.lpszAutoConfigUrl = ie.lpszAutoConfigUrl;
                    origin = ProxyOrigin::Pac;
                } else {
                    opts.dwFlags = WINHTTP_AUTOPROXY_AUTO_DETECT;
                    opts.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
                    origin = ProxyOrigin::Discovered;
                }
                opts.fAutoLogonIfChallenged = FALSE;
                WINHTTP_PROXY_INFO info{};
                std::wstring wurl = utf8_to_wide(norm_url);
                if (WinHttpGetProxyForUrl(session.h, wurl.c_str(), &opts, &info)) {
                    struct InfoGuard {
                        WINHTTP_PROXY_INFO& i;
                        ~InfoGuard() {
                            if (i.lpszProxy) GlobalFree(i.lpszProxy);
                            if (i.lpszProxyBypass) GlobalFree(i.lpszProxyBypass);
                        }
                    } ig{info};
                    if (info.dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && info.lpszProxy) {
                        return parse_winhttp_proxy_list(
                            wide_to_utf8(info.lpszProxy),
                            info.lpszProxyBypass ? wide_to_utf8(info.lpszProxyBypass) : std::string{},
                            norm_scheme,
                            u.host,
                            origin);
                    }
                    return {ProxyRoute{true, {}}};
                }
            }
        }
        return {ProxyRoute{true, {}}};
    }

    std::string source_name() const override { return "windows-winhttp"; }
};

class Win32SspiAuthenticator final : public IProxyAuthenticator {
public:
    Win32SspiAuthenticator() {
        SecInvalidateHandle(&cred_);
        SecInvalidateHandle(&ctx_);
    }

    ~Win32SspiAuthenticator() override {
        if (has_ctx_) DeleteSecurityContext(&ctx_);
        if (has_cred_) FreeCredentialsHandle(&cred_);
    }

    std::optional<std::string> respond(const ProxyEndpoint& proxy,
                                       const std::vector<std::string>& challenges) override {
        if (!proxy_origin_allows_sspi(proxy.origin)) {
            declined_ = "proxy was auto-discovered via WPAD; SSPI credentials refused";
            return std::nullopt;
        }
        if (completed_) {
            declined_ = "SSPI handshake already completed and was rejected by proxy";
            return std::nullopt;
        }

        std::string challenge_tok;
        if (scheme_.empty()) {
            for (const auto& c : challenges) {
                auto sp = c.find_first_of(" \t");
                std::string s = trim(c.substr(0, sp));
                if (iequals(s, "Negotiate")) {
                    scheme_ = "Negotiate";
                    if (sp != std::string::npos) challenge_tok = trim(c.substr(sp + 1));
                    break;
                }
                if (iequals(s, "NTLM")) {
                    scheme_ = "NTLM";
                    if (sp != std::string::npos) challenge_tok = trim(c.substr(sp + 1));
                }
            }
            if (scheme_.empty()) return std::nullopt;
        } else {
            bool matched = false;
            for (const auto& c : challenges) {
                auto sp = c.find_first_of(" \t");
                std::string s = trim(c.substr(0, sp));
                if (iequals(s, scheme_)) {
                    matched = true;
                    if (sp != std::string::npos) challenge_tok = trim(c.substr(sp + 1));
                    break;
                }
            }
            if (!matched) {
                declined_ = "proxy did not continue active SSPI scheme";
                return std::nullopt;
            }
        }

        if (!has_cred_) {
            std::wstring pkg = utf8_to_wide(scheme_);
            TimeStamp ts{};
            SECURITY_STATUS st = AcquireCredentialsHandleW(
                nullptr, pkg.data(), SECPKG_CRED_OUTBOUND, nullptr, nullptr,
                nullptr, nullptr, &cred_, &ts);
            if (st != SEC_E_OK) {
                declined_ = "AcquireCredentialsHandleW failed";
                return std::nullopt;
            }
            has_cred_ = true;
        }

        std::string decoded_in;
        struct CleanseGuard {
            std::string& s;
            ~CleanseGuard() { cleanse(s); }
        } in_guard{decoded_in};

        SecBuffer in_buf{};
        SecBufferDesc in_desc{SECBUFFER_VERSION, 1, &in_buf};
        SecBufferDesc* p_in = nullptr;
        if (!challenge_tok.empty()) {
            try {
                decoded_in = b64std_decode(challenge_tok);
            } catch (...) {
                declined_ = "invalid SSPI challenge base64";
                return std::nullopt;
            }
            in_buf.BufferType = SECBUFFER_TOKEN;
            in_buf.cbBuffer = static_cast<unsigned long>(decoded_in.size());
            in_buf.pvBuffer = decoded_in.data();
            p_in = &in_desc;
        }

        SecBuffer out_buf{0, SECBUFFER_TOKEN, nullptr};
        SecBufferDesc out_desc{SECBUFFER_VERSION, 1, &out_buf};
        struct OutBufGuard {
            void*& p;
            ~OutBufGuard() {
                if (p) {
                    FreeContextBuffer(p);
                    p = nullptr;
                }
            }
        } out_guard{out_buf.pvBuffer};

        ULONG ctx_attr = 0;
        TimeStamp ts{};
        std::string spn_host = proxy.host;
        if (spn_host.size() > 1 && spn_host.front() == '[' && spn_host.back() == ']') {
            spn_host = spn_host.substr(1, spn_host.size() - 2);
        }
        std::wstring spn = utf8_to_wide("HTTP/" + spn_host);

        SECURITY_STATUS st = InitializeSecurityContextW(
            &cred_, has_ctx_ ? &ctx_ : nullptr, spn.data(),
            ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_CONNECTION,
            0, SECURITY_NATIVE_DREP, p_in, 0,
            &ctx_, &out_desc, &ctx_attr, &ts);
        if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
            has_ctx_ = true;
            if (st == SEC_E_OK) completed_ = true;
            if (!out_buf.pvBuffer || out_buf.cbBuffer == 0) return std::nullopt;
            std::string tok(static_cast<const char*>(out_buf.pvBuffer), out_buf.cbBuffer);
            std::string hdr = scheme_ + " " + b64std_encode(tok);
            cleanse(tok);
            return hdr;
        }
        declined_ = "InitializeSecurityContextW failed";
        return std::nullopt;
    }

    std::string scheme() const override { return scheme_; }
    std::string declined_reason() const override { return declined_; }

private:
    CredHandle cred_{};
    CtxtHandle ctx_{};
    bool has_cred_ = false;
    bool has_ctx_ = false;
    bool completed_ = false;
    std::string scheme_;
    std::string declined_;
};

}  // namespace
#endif

std::unique_ptr<IProxyResolver> make_os_proxy_resolver() {
#ifdef _WIN32
    return std::make_unique<WinHttpProxyResolver>();
#else
    return make_env_proxy_resolver();
#endif
}

#ifdef _WIN32
std::unique_ptr<IProxyAuthenticator> make_win32_sspi_proxy_auth() {
    return make_origin_guarded_sspi_auth(std::make_unique<Win32SspiAuthenticator>(),
                                         "Negotiate/NTLM");
}
#endif

}  // namespace datazoo::link::node
